#include "ps2_audio.h"
#include "ps2_disc.h"
#include "utf8_path.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <mutex>
#include <set>
#include <sstream>
#include <system_error>
#include <thread>

namespace Ps2Audio {

const uint8_t SILENT_ADPCM_BLOCK[ADPCM_BLOCK_BYTES] = {
    0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

const std::array<uint16_t, 6> SCANNER_BANK_SOUND_COUNTS = {164, 15, 5, 9, 14, 58};

bool Ps2AudioConfig::operator==(const Ps2AudioConfig &other) const
{
    return flags == other.flags && scriptNullBank == other.scriptNullBank && scannerBankBase == other.scannerBankBase &&
           removedCtxIds == other.removedCtxIds && scriptBanksLookup == other.scriptBanksLookup &&
           genSpeechLookup == other.genSpeechLookup && plyRows == other.plyRows &&
           plySpeechLookup == other.plySpeechLookup && gfdRows == other.gfdRows &&
           gfdSpeechLookup == other.gfdSpeechLookup && ctxRows == other.ctxRows &&
           speechContextLookup == other.speechContextLookup;
}

namespace {

constexpr uint8_t P2AD_MAGIC[4] = {'P', '2', 'A', 'D'};
constexpr uint8_t PS2A_MAGIC[4] = {'P', 'S', '2', 'A'};
constexpr size_t COPY_CHUNK_BYTES = 1u << 20;
constexpr size_t WRITE_BUFFER_BYTES = 1u << 20;
constexpr uint32_t STREAM_BATCH_FRAMES = 8;
constexpr size_t SCRIPT_NULL_SLOTS[5] = {3, 5, 8, 15, 16};
constexpr uint16_t MIN_STREAM_SAMPLE_RATE = 8000;
constexpr uint16_t BANK_MAX_SLOTS = 60;
constexpr uint32_t PS2A_VALID_FLAGS = 0x03u;
constexpr int32_t PS2A_MAX_BANK_ID = 32767;
constexpr int32_t PS2A_SCANNER_BANK_SPAN = 5;
constexpr size_t MAX_AUDIO_PACKS = 256;
constexpr uint64_t FAT32_MAX_FILE_BYTES = 0xFFFFFFFFULL;
constexpr int16_t CONTEXT_GLOBAL_PAIN_START = 339;
constexpr int16_t CONTEXT_GLOBAL_PAIN_END = 359;
constexpr int16_t CONTEXT_GLOBAL_END = 360;
constexpr int16_t EMG_SPEECH_ROWS = 34;
constexpr int16_t GNG_SPEECH_ROWS = 112;
constexpr int16_t PAIN_SPEECH_ROWS = 22;

// Standard Sony SPU2/PSX 5-tap ADPCM prediction filter coefficients scaled by 64.
constexpr int32_t SPU_ADPCM_FILTERS[5][2] = {
    {0, 0},
    {60, 0},
    {115, -52},
    {98, -55},
    {122, -60},
};

struct GenrlReindexSpec {
    uint32_t bankId;
    int expectedPs2Sounds;
    uint32_t pcSlotIdx;
    std::vector<int> indexMap;
};

const std::vector<GenrlReindexSpec> &GetGenrlReindexSpecs()
{
    static const std::vector<GenrlReindexSpec> specs = []() {
        std::vector<GenrlReindexSpec> list;

        // Bank 59 (FRONTEND_GAME): 26 PS2 sounds remapped to 31 PC slots.
        list.push_back({59,
                        26,
                        0,
                        {0,  1,  2,  4,  5,  6,  7,  8,  -1, 9,  10, 11, 12, 13, 14, 15,
                         16, 17, 18, 19, -1, -1, -1, 20, 21, 22, 23, 24, 25, 3,  3}});

        // Bank 74: 12 PS2 sounds padded with two silent PC slots.
        list.push_back({74, 12, 17, {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, -1, -1}});

        // Bank 143 (WEAPON_GEN): 85 PS2 sounds remapped to 89 PC slots.
        std::vector<int> map143;
        map143.reserve(89);
        for (int i = 0; i < 54; ++i)
            map143.push_back(i);
        map143.push_back(-1);
        for (int i = 54; i < 77; ++i)
            map143.push_back(i);
        map143.push_back(-1);
        map143.push_back(-1);
        map143.push_back(-1);
        for (int i = 77; i < 85; ++i)
            map143.push_back(i);
        list.push_back({143, 85, 5, std::move(map143)});

        return list;
    }();
    return specs;
}

const GenrlReindexSpec *FindGenrlReindexSpec(uint32_t bankId)
{
    for (const auto &spec : GetGenrlReindexSpecs()) {
        if (spec.bankId == bankId)
            return &spec;
    }
    return nullptr;
}

// Built-in PC gSpeechContextLookup rows (359 active rows from engine sources).
const int16_t kDefaultPcSpeechContextRows[][CTX_COLUMNS] = {
    {0, -1, -1, -1, -1, -1, 7000, 0},     {1, -1, -1, -1, 51, -1, 7000, 0},     {2, -1, -1, -1, 49, -1, 7000, 0},
    {3, -1, -1, -1, 50, -1, 7000, 0},     {4, -1, -1, -1, 48, -1, 7000, 0},     {5, -1, -1, -1, -1, -1, 7000, 0},
    {6, -1, -1, -1, -1, -1, 7000, 0},     {7, -1, -1, -1, -1, -1, 7000, 0},     {8, -1, -1, -1, -1, -1, 7000, 0},
    {9, -1, -1, 29, -1, -1, 7000, 0},     {10, -1, -1, 30, -1, -1, 7000, 0},    {11, -1, -1, 0, -1, -1, 7000, 0},
    {12, -1, -1, 1, -1, -1, 7000, 0},     {13, -1, 22, -1, -1, -1, 7000, 0},    {14, -1, 23, -1, -1, -1, 7000, 0},
    {15, 91, -1, 2, 0, -1, 7000, 0},      {16, -1, -1, -1, 52, -1, 5000, 0},    {17, -1, -1, -1, 53, -1, 7000, 0},
    {18, -1, -1, -1, 99, -1, 7000, 0},    {19, -1, -1, -1, 100, -1, 7000, 0},   {20, -1, -1, -1, 68, -1, 7000, 0},
    {21, 21, -1, -1, 2, -1, 20000, 0},    {22, 3, 24, -1, 3, 93, 7000, 0},      {23, -1, -1, -1, 4, -1, 7000, 0},
    {24, -1, -1, -1, 5, -1, 7000, 0},     {25, 87, -1, -1, -1, -1, 7000, 0},    {26, 88, -1, -1, -1, -1, 7000, 0},
    {27, 89, -1, -1, -1, -1, 7000, 0},    {28, 4, 25, -1, 6, 0, 7000, 0},       {29, -1, -1, -1, 54, 1, 7000, 0},
    {30, -1, -1, -1, 87, -1, 7000, 0},    {31, -1, -1, -1, 88, -1, 7000, 0},    {32, -1, -1, -1, 55, 2, 7000, 0},
    {33, -1, -1, -1, 56, 3, 7000, 0},     {34, -1, -1, -1, 57, 4, 7000, 0},     {35, -1, -1, -1, 89, -1, 7000, 0},
    {36, -1, -1, -1, 58, 5, 7000, 0},     {37, -1, -1, -1, 59, 6, 7000, 0},     {38, -1, -1, -1, 60, 7, 15000, 0},
    {39, -1, -1, -1, 64, 8, 7000, 0},     {40, -1, -1, -1, 61, -1, 7000, 0},    {41, -1, -1, -1, -1, -1, 7000, 0},
    {42, -1, -1, -1, -1, -1, 20000, 0},   {43, -1, 26, -1, 8, -1, 7000, 0},     {44, -1, -1, 3, -1, -1, 7000, 0},
    {45, 22, 3, -1, 9, 94, 15000, 0},     {46, -1, -1, 41, -1, -1, 7000, 0},    {47, -1, -1, 42, -1, -1, 7000, 0},
    {48, 73, -1, -1, 69, -1, 7000, 0},    {49, 23, -1, -1, 70, -1, 7000, 0},    {50, 70, -1, -1, 101, -1, 7000, 0},
    {51, 24, -1, -1, 106, 95, 7000, 0},   {52, 25, -1, -1, 71, -1, 7000, 0},    {53, 58, -1, -1, -1, -1, 7000, 0},
    {54, 59, -1, -1, 102, -1, 7000, 0},   {55, 60, -1, -1, -1, -1, 7000, 0},    {56, 5, -1, -1, 10, -1, 7000, 0},
    {57, 74, -1, -1, 72, -1, 7000, 0},    {58, 26, -1, -1, 73, -1, 7000, 0},    {59, 71, -1, -1, 103, -1, 7000, 0},
    {60, 27, -1, -1, 107, 96, 7000, 0},   {61, 28, -1, -1, 74, -1, 7000, 0},    {62, 61, -1, -1, -1, -1, 7000, 0},
    {63, 62, -1, -1, 104, -1, 7000, 0},   {64, 63, -1, -1, -1, -1, 7000, 0},    {65, -1, 4, -1, 11, -1, 7000, 0},
    {66, 64, 31, -1, 12, 97, 7000, 0},    {67, 6, 14, 4, 13, 98, 7000, 0},      {68, 7, 15, 5, 14, 99, 7000, 0},
    {69, 75, -1, -1, 15, -1, 7000, 0},    {70, -1, -1, -1, -1, -1, 7000, 0},    {71, -1, -1, -1, -1, -1, 7000, 0},
    {72, -1, -1, -1, -1, -1, 7000, 0},    {73, -1, -1, -1, -1, -1, 7000, 0},    {74, 9, 6, -1, 16, 10, 7000, 0},
    {75, 81, -1, -1, -1, -1, 7000, 0},    {76, 82, -1, -1, -1, -1, 7000, 0},    {77, -1, -1, 6, -1, -1, 7000, 0},
    {78, -1, -1, 69, -1, -1, 7000, 0},    {79, 83, -1, -1, -1, -1, 7000, 0},    {80, 84, -1, -1, -1, -1, 7000, 0},
    {81, -1, -1, -1, 90, -1, 20000, 0},   {82, -1, -1, -1, 91, -1, 7000, 0},    {83, 65, -1, -1, 45, -1, 7000, 0},
    {84, 85, -1, -1, -1, -1, 7000, 0},    {85, -1, 7, -1, 18, -1, 7000, 0},     {86, 72, -1, -1, 20, -1, 7000, 0},
    {87, -1, -1, -1, 21, -1, 7000, 0},    {88, 29, -1, -1, 108, -1, 7000, 0},   {89, 10, 8, 7, 22, 11, 7000, 0},
    {90, -1, -1, -1, 92, -1, 15000, 0},   {91, -1, -1, -1, 93, -1, 7000, 0},    {92, -1, -1, -1, 94, -1, 7000, 0},
    {93, 30, -1, 35, -1, -1, 7000, 0},    {94, 31, -1, -1, -1, -1, 7000, 0},    {95, 32, -1, 37, -1, -1, 7000, 0},
    {96, 33, -1, -1, -1, -1, 7000, 0},    {97, 32, -1, 37, -1, -1, 7000, 0},    {98, -1, -1, 34, -1, -1, 7000, 0},
    {99, -1, -1, 36, -1, -1, 7000, 0},    {100, -1, -1, 39, -1, -1, 7000, 0},   {101, -1, -1, 38, -1, -1, 7000, 0},
    {102, 34, -1, -1, -1, -1, 7000, 0},   {103, 35, -1, -1, -1, -1, 20000, 0},  {104, 36, -1, -1, -1, -1, 7000, 0},
    {105, -1, -1, -1, 95, -1, 7000, 0},   {106, -1, -1, 24, -1, -1, 7000, 0},   {107, -1, -1, 25, -1, -1, 7000, 0},
    {108, -1, -1, 45, -1, -1, 7000, 0},   {109, -1, -1, 44, -1, -1, 7000, 0},   {110, -1, -1, 47, -1, -1, 7000, 0},
    {111, -1, -1, 46, -1, -1, 7000, 0},   {112, 76, -1, -1, -1, -1, 7000, 0},   {113, -1, 27, -1, -1, -1, 7000, 0},
    {114, 11, 28, -1, 24, -1, 7000, 0},   {115, 37, 16, -1, 46, -1, 7000, 0},   {116, 77, -1, 85, -1, -1, 2500, 0},
    {117, -1, -1, 86, -1, -1, 2500, 0},   {119, -1, -1, 9, -1, -1, 7000, 0},    {118, 12, -1, 8, 25, 65, 1000, 0},
    {120, 13, -1, -1, 26, 66, 1000, 0},   {121, 14, 9, 10, 28, 100, 1000, 0},   {122, 86, 9, 26, 27, 100, 1000, 0},
    {123, 86, 9, 12, 27, 100, 1000, 0},   {124, 14, 9, 13, 28, 100, 1000, 0},   {125, -1, -1, -1, 96, -1, 1500, 0},
    {126, -1, -1, -1, 97, -1, 1500, 0},   {127, -1, -1, 14, -1, -1, 1000, 0},   {128, -1, -1, 15, -1, -1, 3000, 0},
    {129, -1, -1, 49, -1, -1, 7000, 0},   {130, -1, -1, 50, -1, -1, 7000, 0},   {131, -1, -1, 51, -1, -1, 7000, 0},
    {132, -1, -1, 52, -1, -1, 7000, 0},   {133, 15, -1, -1, 75, -1, 7000, 0},   {134, -1, -1, 53, -1, -1, 7000, 0},
    {135, -1, -1, 54, -1, -1, 7000, 0},   {136, -1, -1, 55, -1, -1, 7000, 0},   {137, -1, -1, 56, -1, -1, 7000, 0},
    {138, -1, -1, 57, -1, -1, 7000, 0},   {139, -1, -1, 58, -1, -1, 7000, 0},   {140, -1, -1, 59, -1, -1, 7000, 0},
    {141, -1, -1, 87, -1, -1, 7000, 0},   {142, -1, -1, 60, -1, -1, 7000, 0},   {143, -1, -1, 61, -1, -1, 7000, 0},
    {144, -1, 10, -1, 29, -1, 7000, 0},   {145, 16, -1, -1, 30, -1, 7000, 0},   {146, 92, -1, -1, 31, -1, 7000, 0},
    {147, -1, -1, 16, -1, -1, 7000, 0},   {148, -1, -1, 17, -1, -1, 7000, 0},   {149, -1, -1, 70, -1, -1, 7000, 0},
    {150, -1, -1, 71, -1, -1, 7000, 0},   {151, -1, -1, 72, -1, -1, 7000, 0},   {152, -1, -1, 73, -1, -1, 7000, 0},
    {153, -1, -1, 74, -1, -1, 7000, 0},   {154, -1, -1, 75, -1, -1, 7000, 0},   {155, -1, -1, 76, -1, -1, 7000, 0},
    {156, -1, -1, 77, -1, -1, 7000, 0},   {157, -1, -1, 78, -1, -1, 7000, 0},   {158, -1, -1, 79, -1, -1, 7000, 0},
    {159, -1, -1, 80, -1, -1, 7000, 0},   {160, -1, -1, 81, -1, -1, 7000, 0},   {161, 38, -1, -1, 76, -1, 7000, 0},
    {162, 39, -1, -1, 77, -1, 7000, 0},   {163, 40, -1, -1, 78, -1, 7000, 0},   {164, 41, -1, -1, 79, -1, 7000, 0},
    {165, 42, -1, -1, 80, -1, 7000, 0},   {166, 43, -1, -1, 81, -1, 3000, 0},   {167, 44, -1, -1, 82, -1, 7000, 0},
    {168, 45, -1, -1, 62, -1, 7000, 0},   {169, 46, -1, -1, 83, -1, 7000, 0},   {170, 47, -1, -1, 84, -1, 7000, 0},
    {171, 48, -1, -1, 85, -1, 7000, 0},   {172, -1, -1, 18, -1, -1, 7000, 0},   {173, -1, -1, -1, -1, 112, 10000, 0},
    {174, -1, -1, -1, -1, 113, 10000, 0}, {175, -1, -1, -1, -1, 114, 10000, 0}, {176, -1, -1, 19, -1, -1, 20000, 0},
    {177, -1, 33, -1, -1, -1, 7000, 0},   {178, 49, -1, -1, 86, -1, 7000, 0},   {179, 18, -1, -1, 33, -1, 7000, 0},
    {180, -1, 21, -1, 34, -1, 7000, 0},   {181, 19, 12, -1, 35, -1, 7000, 0},   {182, -1, -1, 20, -1, -1, 7000, 0},
    {183, -1, -1, -1, 63, -1, 7000, 0},   {184, -1, 13, -1, 37, -1, 7000, 0},   {185, -1, -1, -1, 65, -1, 7000, 0},
    {186, -1, -1, -1, 98, -1, 7000, 0},   {187, -1, -1, -1, 36, -1, 7000, 0},   {188, 50, -1, -1, -1, -1, 7000, 0},
    {189, 51, -1, -1, -1, -1, 7000, 0},   {190, -1, -1, -1, -1, 84, 7000, 0},   {191, -1, -1, -1, -1, 90, 7000, 0},
    {192, 78, -1, -1, -1, -1, 7000, 0},   {193, -1, -1, 64, -1, -1, 7000, 0},   {194, -1, -1, 65, -1, -1, 7000, 0},
    {195, -1, -1, 27, -1, -1, 7000, 0},   {196, -1, -1, 23, -1, -1, 7000, 0},   {197, 79, -1, -1, -1, -1, 7000, 0},
    {198, 80, -1, -1, -1, -1, 7000, 0},   {199, -1, 29, -1, -1, -1, 7000, 0},   {200, -1, -1, -1, 38, -1, 7000, 0},
    {201, -1, -1, -1, 39, -1, 7000, 0},   {202, 2, 2, -1, -1, -1, 7000, 0},     {203, 1, 1, -1, -1, -1, 7000, 0},
    {204, 0, 0, -1, -1, -1, 7000, 0},     {205, 8, -1, -1, -1, -1, 7000, 0},    {206, -1, 11, -1, -1, -1, 7000, 0},
    {207, -1, 19, -1, -1, -1, 7000, 0},   {220, -1, 20, -1, -1, -1, 7000, 0},   {208, -1, -1, -1, -1, -1, 3000, 0},
    {209, -1, -1, -1, -1, -1, 3000, 0},   {210, -1, -1, -1, -1, -1, 3000, 0},   {211, -1, -1, -1, -1, -1, 3000, 0},
    {212, -1, -1, -1, -1, -1, 3000, 0},   {213, -1, -1, -1, -1, -1, 3000, 0},   {214, -1, -1, -1, -1, -1, 3000, 0},
    {215, -1, -1, -1, -1, -1, 3000, 0},   {216, -1, -1, -1, -1, -1, 3000, 0},   {217, -1, -1, -1, -1, -1, 3000, 0},
    {218, -1, -1, -1, -1, -1, 3000, 0},   {219, -1, -1, -1, -1, -1, 3000, 0},   {221, 52, -1, -1, -1, -1, 7000, 0},
    {222, 53, -1, -1, 40, -1, 7000, 0},   {223, 54, -1, -1, -1, -1, 7000, 0},   {224, 55, -1, -1, -1, -1, 7000, 0},
    {225, 56, -1, -1, -1, -1, 7000, 0},   {226, 57, -1, -1, -1, -1, 7000, 0},   {227, 20, -1, -1, 42, -1, 3500, 0},
    {228, 67, -1, -1, -1, -1, 7000, 0},   {229, 68, -1, -1, -1, -1, 7000, 0},   {230, 69, -1, -1, -1, -1, 7000, 0},
    {231, -1, 17, -1, -1, -1, 7000, 0},   {232, -1, 18, -1, -1, -1, 7000, 0},   {233, -1, -1, 67, -1, -1, 7000, 0},
    {234, -1, -1, 68, -1, -1, 7000, 0},   {235, -1, -1, 108, -1, -1, 7000, 0},  {236, -1, -1, 28, -1, -1, 7000, 0},
    {237, -1, -1, 91, -1, -1, 7000, 0},   {238, -1, -1, 92, -1, -1, 7000, 0},   {239, -1, -1, 93, -1, -1, 7000, 0},
    {240, -1, -1, 48, -1, -1, 7000, 0},   {241, -1, -1, 63, -1, -1, 7000, 0},   {242, -1, -1, 66, -1, -1, 7000, 0},
    {243, -1, -1, 40, -1, -1, 7000, 0},   {244, -1, -1, 32, -1, -1, 7000, 0},   {245, -1, -1, 33, -1, -1, 7000, 0},
    {246, -1, -1, 62, -1, -1, 7000, 0},   {247, -1, -1, 31, -1, -1, 7000, 0},   {248, -1, -1, 43, -1, -1, 7000, 0},
    {249, -1, -1, 84, -1, -1, 7000, 0},   {250, -1, -1, 83, -1, -1, 7000, 0},   {251, -1, -1, -1, 43, -1, 7000, 0},
    {252, -1, -1, -1, 23, -1, 7000, 0},   {253, -1, -1, -1, 44, -1, 7000, 0},   {254, -1, -1, -1, 17, -1, 7000, 0},
    {255, -1, -1, -1, 1, -1, 7000, 0},    {256, -1, -1, -1, 41, -1, 7000, 0},   {257, -1, -1, -1, 7, -1, 7000, 0},
    {258, -1, -1, -1, 19, -1, 7000, 0},   {259, -1, -1, -1, 32, -1, 7000, 0},   {260, -1, -1, -1, -1, -1, 7000, 0},
    {261, -1, -1, -1, -1, 50, 7000, 0},   {262, -1, -1, -1, -1, 51, 7000, 0},   {263, -1, -1, -1, -1, 54, 7000, 0},
    {264, -1, -1, -1, -1, 55, 7000, 0},   {265, -1, -1, -1, -1, 52, 7000, 0},   {266, -1, -1, -1, -1, 53, 7000, 0},
    {267, -1, -1, -1, -1, 48, 7000, 0},   {268, -1, -1, -1, -1, 49, 7000, 0},   {269, -1, -1, -1, -1, 56, 7000, 0},
    {270, -1, -1, -1, -1, 57, 7000, 0},   {271, -1, -1, -1, -1, 12, 7000, 0},   {272, -1, -1, -1, -1, 13, 7000, 0},
    {273, -1, -1, -1, -1, 61, 7000, 0},   {274, -1, -1, -1, -1, 38, 7000, 0},   {275, -1, -1, -1, -1, 36, 7000, 0},
    {276, -1, -1, -1, -1, 43, 7000, 0},   {277, -1, -1, -1, -1, 24, 7000, 0},   {278, -1, -1, -1, -1, 23, 7000, 0},
    {279, -1, -1, -1, -1, 22, 7000, 0},   {280, -1, -1, -1, -1, 63, 7000, 0},   {281, -1, -1, -1, -1, 62, 7000, 0},
    {282, -1, -1, -1, -1, 19, 7000, 0},   {283, -1, -1, -1, -1, 40, 7000, 0},   {284, -1, -1, -1, -1, 41, 7000, 0},
    {285, -1, -1, -1, -1, 29, 7000, 0},   {286, -1, -1, -1, -1, 16, 7000, 0},   {287, -1, -1, -1, -1, 17, 7000, 0},
    {288, -1, -1, -1, -1, 18, 7000, 0},   {289, -1, -1, -1, -1, 59, 7000, 0},   {290, -1, -1, -1, -1, 60, 7000, 0},
    {291, -1, -1, -1, -1, 58, 7000, 0},   {292, -1, -1, -1, -1, 39, 7000, 0},   {293, -1, -1, -1, -1, 33, 7000, 0},
    {294, -1, -1, -1, -1, 34, 7000, 0},   {295, -1, -1, -1, -1, 28, 7000, 0},   {296, -1, -1, -1, -1, 27, 7000, 0},
    {297, -1, -1, -1, -1, 35, 7000, 0},   {298, -1, -1, -1, -1, 30, 7000, 0},   {299, -1, -1, -1, -1, 26, 7000, 0},
    {300, -1, -1, -1, -1, -1, 7000, 0},   {301, -1, -1, -1, -1, 45, 7000, 0},   {302, -1, -1, -1, -1, 44, 7000, 0},
    {303, -1, -1, -1, -1, 25, 7000, 0},   {304, -1, -1, -1, -1, 15, 7000, 0},   {305, -1, -1, -1, -1, 14, 7000, 0},
    {306, -1, -1, -1, -1, 101, 7000, 0},  {307, -1, -1, -1, -1, 102, 7000, 0},  {308, -1, -1, -1, -1, 47, 7000, 0},
    {309, -1, -1, -1, -1, 109, 7000, 0},  {310, -1, -1, -1, -1, 108, 7000, 0},  {311, -1, -1, -1, -1, 20, 7000, 0},
    {312, -1, -1, -1, -1, 37, 7000, 0},   {313, -1, -1, -1, -1, 31, 7000, 0},   {314, -1, -1, -1, -1, 21, 7000, 0},
    {315, -1, -1, -1, -1, -1, 7000, 0},   {316, -1, -1, -1, -1, 81, 7000, 0},   {317, -1, -1, -1, -1, 79, 7000, 0},
    {318, -1, -1, -1, -1, 32, 7000, 0},   {319, -1, -1, -1, -1, 42, 7000, 0},   {320, -1, -1, -1, -1, 46, 7000, 0},
    {321, 90, -1, -1, -1, -1, 3000, 0},   {322, -1, -1, -1, -1, 115, 2000, 0},  {323, -1, -1, -1, -1, 84, 2000, 0},
    {324, -1, -1, -1, -1, 85, 2000, 0},   {325, -1, -1, -1, -1, 116, 7000, 0},  {326, -1, -1, -1, -1, 92, 3000, 0},
    {327, -1, -1, -1, -1, 117, 7000, 0},  {328, -1, -1, -1, -1, 118, 3000, 0},  {329, -1, -1, -1, -1, 87, 15000, 0},
    {330, -1, -1, -1, -1, 89, 7000, 0},   {331, -1, -1, -1, -1, 90, 7000, 0},   {332, -1, -1, -1, -1, 119, 7000, 0},
    {333, -1, -1, -1, -1, 91, 2000, 0},   {334, -1, -1, 88, -1, -1, 4000, 0},   {335, -1, -1, 89, -1, -1, 4000, 0},
    {336, -1, -1, 90, -1, -1, 30000, 0},  {337, -1, -1, 95, -1, -1, 5000, 0},   {338, -1, -1, 82, -1, -1, 4000, 0},
    {340, 15, 15, 1, 15, 15, 3000, 0},    {341, -1, -1, -1, -1, -1, 7000, 0},   {342, 16, 16, 2, 16, 16, 2000, 0},
    {343, 17, 17, 2, 17, 17, 2000, 0},    {344, 18, 18, 7, 18, 18, 2000, 0},    {345, 18, 18, 8, 18, 18, 2000, 0},
    {346, 19, 19, 6, 19, 19, 100, 0},     {347, 20, 20, -1, 20, 20, 8000, 0},   {348, 21, 21, -1, 21, 21, 2000, 0},
    {349, -1, -1, 0, -1, -1, 3000, 0},    {350, -1, -1, 4, -1, -1, 7000, 0},    {353, -1, -1, 11, -1, -1, 3000, 0},
    {351, -1, -1, 9, -1, -1, 1000, 0},    {352, -1, -1, 10, -1, -1, 1000, 0},   {354, -1, -1, 12, -1, -1, 3000, 0},
    {355, -1, -1, 13, -1, -1, 3000, 0},   {356, -1, -1, 14, -1, -1, 10000, 0},  {357, -1, -1, 3, -1, -1, 2000, 0},
    {358, -1, -1, 5, -1, -1, 3000, 0},    {360, -1, -1, -1, -1, -1, 7000, 0},
};

const int16_t kDefaultPcMuffledContextIds[] = {117, 239, 284, 287, 290};

// Built-in PC cutscene lowercase name to AudioTracks ID map (151 entries).
const std::pair<const char *, uint32_t> kDefaultPcCutsceneEntries[] = {
    {"bcesa4w", 628}, {"bcesa5w", 630}, {"bcesar2", 626}, {"bcesar4", 627}, {"bcesar5", 629}, {"bcras1", 631},
    {"bcras2", 632},  {"bhill1", 633},  {"bhill2", 634},  {"bhill3a", 635}, {"bhill3b", 636}, {"bhill3c", 637},
    {"bhill5a", 638}, {"bhill5b", 639}, {"cas6b_1", 650}, {"cas6b_2", 651}, {"cas_11a", 641}, {"cas_1a", 640},
    {"cas_1b", 642},  {"cas_2", 643},   {"cas_3", 644},   {"cas_4a", 645},  {"cas_4b", 646},  {"cas_4c", 647},
    {"cas_5a", 648},  {"cas_6a", 649},  {"cas_7b", 652},  {"cas_9a1", 653}, {"cas_9a2", 654}, {"cat_1", 655},
    {"cat_2", 656},   {"cat_3", 657},   {"cat_4", 658},   {"cesar1a", 659}, {"cesar2a", 660}, {"crash1a", 661},
    {"crash2a", 662}, {"crash3a", 663}, {"crashv1", 664}, {"crasv2a", 665}, {"crasv2b", 666}, {"d10_alt", 667},
    {"d8_alt", 668},  {"date1a", 670},  {"date1b", 669},  {"date2a", 670},  {"date2b", 669},  {"date3a", 670},
    {"date3b", 669},  {"date4a", 670},  {"date4b", 669},  {"date5a", 670},  {"date5b", 669},  {"date6a", 670},
    {"date6b", 669},  {"des_10a", 678}, {"des_10b", 679}, {"desert1", 671}, {"desert2", 672}, {"desert3", 673},
    {"desert4", 674}, {"desert6", 675}, {"desert8", 676}, {"desert9", 677}, {"doc_2", 680},   {"epilog", 681},
    {"farl_2a", 682}, {"farl_3a", 683}, {"farl_3b", 684}, {"farl_4a", 685}, {"farl_5a", 686}, {"final1a", 687},
    {"final2a", 688}, {"final2b", 689}, {"garag1b", 690}, {"garag1c", 691}, {"garag3a", 692}, {"grove1a", 693},
    {"grove1b", 694}, {"grove1c", 695}, {"grove2", 696},  {"heist1a", 697}, {"heist2a", 698}, {"heist4a", 699},
    {"heist5a", 700}, {"heist6a", 701}, {"heist8a", 702}, {"intro1a", 703}, {"intro1b", 704}, {"intro2a", 705},
    {"prolog1", 706}, {"prolog2", 707}, {"prolog3", 708}, {"riot4e1", 716}, {"riot4e2", 717}, {"riot_1a", 709},
    {"riot_1b", 710}, {"riot_2", 711},  {"riot_4a", 712}, {"riot_4b", 713}, {"riot_4c", 714}, {"riot_4d", 715},
    {"ryder1a", 718}, {"ryder2a", 719}, {"ryder3a", 720}, {"scrash1", 721}, {"scrash2", 722}, {"smoke1a", 723},
    {"smoke1b", 724}, {"smoke2a", 725}, {"smoke2b", 726}, {"smoke3a", 727}, {"smoke4a", 728}, {"steal_1", 729},
    {"steal_2", 730}, {"steal_4", 731}, {"steal_5", 732}, {"strap1a", 733}, {"strap2a", 734}, {"strap3a", 735},
    {"strap4a", 736}, {"strp4b1", 737}, {"strp4b2", 738}, {"sweet1a", 739}, {"sweet1b", 740}, {"sweet1c", 741},
    {"sweet2a", 742}, {"sweet2b", 743}, {"sweet3a", 744}, {"sweet3b", 745}, {"sweet4a", 746}, {"sweet5a", 747},
    {"sweet6a", 748}, {"sweet6b", 749}, {"sweet7a", 750}, {"synd_2a", 751}, {"synd_2b", 752}, {"synd_3a", 753},
    {"synd_4a", 754}, {"synd_4b", 755}, {"synd_7", 756},  {"truth_1", 758}, {"truth_2", 757}, {"w2_alt", 759},
    {"woozi1a", 761}, {"woozi1b", 762}, {"woozie2", 760}, {"woozie4", 763}, {"zero_1", 764},  {"zero_2", 765},
    {"zero_4", 766},
};

void SetError(std::string *error, const std::string &message)
{
    if (error)
        *error = message;
}

inline uint16_t ReadU16(const uint8_t *p)
{
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

inline int16_t ReadI16(const uint8_t *p)
{
    return static_cast<int16_t>(ReadU16(p));
}

inline uint32_t ReadU32(const uint8_t *p)
{
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

inline int32_t ReadI32(const uint8_t *p)
{
    return static_cast<int32_t>(ReadU32(p));
}

inline void WriteU16(uint8_t *p, uint16_t v)
{
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
}

inline void WriteI16(uint8_t *p, int16_t v)
{
    WriteU16(p, static_cast<uint16_t>(v));
}

inline void WriteU32(uint8_t *p, uint32_t v)
{
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

inline void WriteI32(uint8_t *p, int32_t v)
{
    WriteU32(p, static_cast<uint32_t>(v));
}

inline void AppendU16(std::vector<uint8_t> &out, uint16_t v)
{
    uint8_t buf[2];
    WriteU16(buf, v);
    out.insert(out.end(), buf, buf + 2);
}

inline void AppendI16(std::vector<uint8_t> &out, int16_t v)
{
    AppendU16(out, static_cast<uint16_t>(v));
}

inline void AppendU32(std::vector<uint8_t> &out, uint32_t v)
{
    uint8_t buf[4];
    WriteU32(buf, v);
    out.insert(out.end(), buf, buf + 4);
}

inline void AppendI32(std::vector<uint8_t> &out, int32_t v)
{
    AppendU32(out, static_cast<uint32_t>(v));
}

// Arithmetic floor division by 64 matching signed right shift by 6 without UB.
inline int32_t FloorDiv64(int32_t x)
{
    return (x >= 0) ? (x / 64) : -((-x + 63) / 64);
}

std::string ToUpperAscii(std::string text)
{
    for (char &ch : text) {
        if (ch >= 'a' && ch <= 'z')
            ch = static_cast<char>(ch - ('a' - 'A'));
    }
    return text;
}

std::string ToLowerAscii(std::string text)
{
    for (char &ch : text) {
        if (ch >= 'A' && ch <= 'Z')
            ch = static_cast<char>(ch + ('a' - 'A'));
    }
    return text;
}

bool IsAsciiSpace(unsigned char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f';
}

std::string TrimAscii(const std::string &text)
{
    size_t start = 0;
    while (start < text.size() && IsAsciiSpace(static_cast<unsigned char>(text[start])))
        ++start;
    size_t end = text.size();
    while (end > start && IsAsciiSpace(static_cast<unsigned char>(text[end - 1])))
        --end;
    return text.substr(start, end - start);
}

bool EndsWith(const std::string &text, const char *suffix)
{
    size_t suffixLen = std::strlen(suffix);
    return text.size() >= suffixLen && text.compare(text.size() - suffixLen, suffixLen, suffix) == 0;
}

bool FindUniquePattern(const uint8_t *data, size_t dataSize, const uint8_t *pattern, size_t patSize, const char *label,
                       size_t *outPos, std::string *error)
{
    if (patSize == 0 || dataSize < patSize) {
        SetError(error, std::string("signature for ") + label + " was not found");
        return false;
    }
    const uint8_t *end = data + dataSize;
    const uint8_t *first = std::search(data, end, pattern, pattern + patSize);
    if (first == end) {
        SetError(error, std::string("signature for ") + label + " was not found");
        return false;
    }
    const uint8_t *second = std::search(first + 1, end, pattern, pattern + patSize);
    if (second != end) {
        std::ostringstream oss;
        oss << "signature for " << label << " matched multiple locations (0x" << std::hex
            << static_cast<size_t>(first - data) << ", 0x" << static_cast<size_t>(second - data) << ")";
        SetError(error, oss.str());
        return false;
    }
    *outPos = static_cast<size_t>(first - data);
    return true;
}

bool FindAligned16TableOffset(const uint8_t *elfData, size_t elfSize, const uint8_t *v2bPattern, size_t v2bSize,
                              const char *label, size_t *outOffset, std::string *error)
{
    size_t pos = 0;
    if (!FindUniquePattern(elfData, elfSize, v2bPattern, v2bSize, label, &pos, error))
        return false;
    size_t end = pos + v2bSize;
    size_t aligned = (end + 15u) & ~static_cast<size_t>(15u);
    if (aligned > elfSize) {
        SetError(error, std::string(label) + " alignment extends past end of ELF");
        return false;
    }
    for (size_t i = end; i < aligned; ++i) {
        if (elfData[i] != 0) {
            SetError(error, std::string("non-zero alignment padding after ") + label);
            return false;
        }
    }
    *outOffset = aligned;
    return true;
}

// Buffered binary file writer keeps syscall overhead and RAM usage bounded.
class BufferedFileWriter {
public:
    BufferedFileWriter() = default;
    ~BufferedFileWriter() { Abort(); }

    BufferedFileWriter(const BufferedFileWriter &) = delete;
    BufferedFileWriter &operator=(const BufferedFileWriter &) = delete;

    bool Open(const std::string &path, std::string *error)
    {
        Abort();
        path_ = path;
        errno = 0;
        file_ = Ps2::OpenFileWrite(path);
        if (!file_) {
            const int err = errno;
            path_.clear();
            SetError(error, "failed to open output file " + path +
                                (err != 0 ? (": " + std::generic_category().message(err)) : ""));
            return false;
        }
        buf_.resize(WRITE_BUFFER_BYTES);
        used_ = 0;
        totalWritten_ = 0;
        closedCleanly_ = false;
        return true;
    }

    bool Write(const uint8_t *data, size_t size, std::string *error)
    {
        if (size == 0)
            return true;
        if (!file_) {
            SetError(error, "output file is not open: " + path_);
            return false;
        }
        if (size <= buf_.size() - used_) {
            std::memcpy(buf_.data() + used_, data, size);
            used_ += size;
            totalWritten_ += size;
            return true;
        }
        if (used_ > 0 && !Flush(error))
            return false;
        if (size >= buf_.size()) {
            errno = 0;
            if (std::fwrite(data, 1, size, file_) != size) {
                const int err = errno;
                SetError(error, "failed writing output file " + path_ +
                                    (err != 0 ? (": " + std::generic_category().message(err)) : ""));
                return false;
            }
            totalWritten_ += size;
            return true;
        }
        std::memcpy(buf_.data(), data, size);
        used_ = size;
        totalWritten_ += size;
        return true;
    }

    bool Close(std::string *error)
    {
        if (!file_)
            return true;
        bool ok = Flush(error);
        if (ok && std::ferror(file_)) {
            SetError(error, "I/O error writing output file " + path_);
            ok = false;
        }
        FILE *f = file_;
        file_ = nullptr;
        errno = 0;
        if (std::fclose(f) != 0 && ok) {
            const int err = errno;
            SetError(error, "failed closing output file " + path_ +
                                (err != 0 ? (": " + std::generic_category().message(err)) : ""));
            ok = false;
        }
        if (ok) {
            closedCleanly_ = true;
        } else if (!path_.empty()) {
            PathUtil::RemoveFileUtf8(path_);
            path_.clear();
        }
        return ok;
    }

    uint64_t TotalWritten() const { return totalWritten_; }

private:
    bool Flush(std::string *error)
    {
        if (used_ == 0)
            return true;
        errno = 0;
        if (std::fwrite(buf_.data(), 1, used_, file_) != used_) {
            const int err = errno;
            SetError(error, "failed flushing output file " + path_ +
                                (err != 0 ? (": " + std::generic_category().message(err)) : ""));
            return false;
        }
        used_ = 0;
        return true;
    }

    void Abort()
    {
        if (file_) {
            std::fclose(file_);
            file_ = nullptr;
        }
        if (!closedCleanly_ && !path_.empty())
            PathUtil::RemoveFileUtf8(path_);
        path_.clear();
        used_ = 0;
        closedCleanly_ = false;
    }

    FILE *file_ = nullptr;
    std::vector<uint8_t> buf_;
    size_t used_ = 0;
    uint64_t totalWritten_ = 0;
    std::string path_;
    bool closedCleanly_ = false;
};

bool WriteWholeFile(const std::string &path, const uint8_t *data, size_t size, std::string *error)
{
    BufferedFileWriter writer;
    if (!writer.Open(path, error))
        return false;
    if (size > 0 && !writer.Write(data, size, error))
        return false;
    return writer.Close(error);
}

bool ReadRangeWithOptionalLock(const DiscReader &disc, std::mutex *readMutex, const std::string &path, uint64_t offset,
                               size_t length, uint8_t *dst, std::string *error)
{
    if (readMutex) {
        std::lock_guard<std::mutex> lock(*readMutex);
        return disc.ReadRange(path, offset, length, dst, error);
    }
    return disc.ReadRange(path, offset, length, dst, error);
}

void InterleaveStereoAdpcmFast(const uint8_t *left, const uint8_t *right, size_t numBytes, uint8_t *dst)
{
    for (size_t off = 0; off < numBytes; off += ADPCM_BLOCK_BYTES) {
        std::memcpy(dst, left + off, ADPCM_BLOCK_BYTES);
        std::memcpy(dst + ADPCM_BLOCK_BYTES, right + off, ADPCM_BLOCK_BYTES);
        dst += ADPCM_BLOCK_BYTES * 2;
    }
}

struct StreamScratch {
    std::vector<uint8_t> readBuf;
    std::vector<uint8_t> interleaveBuf;
};

struct ParsedStreamSpec {
    uint32_t chBytes = 0;
    uint32_t offL = 0;
    uint32_t offR = 0;
    uint16_t sampleRate = 0;
    uint16_t channels = 0;
    uint32_t totalFrames = 0;
};

bool ResolveTrackStreamSpec(const uint8_t *header, size_t headerSize, ParsedStreamSpec *spec, std::string *error)
{
    int16_t numStreams = 0;
    std::array<TrackStreamEntry, TRACK_STREAMS_COUNT> streams{};
    if (!ParseTrackHeaderStreams(header, headerSize, &numStreams, &streams, error))
        return false;

    uint32_t lenL = 0;
    uint32_t lenR = 0;
    uint16_t freqL = 0;
    uint16_t freqR = 0;
    if (numStreams == 4) {
        lenL = streams[2].numBytes;
        freqL = streams[2].freq;
        lenR = streams[3].numBytes;
        freqR = streams[3].freq;
        spec->offL = DISC_EQ_SKIP;
        spec->offR = DISC_EQ_SKIP + DISC_CHANNEL_CHUNK;
        spec->channels = 2;
    } else if (numStreams == 2) {
        lenL = streams[0].numBytes;
        freqL = streams[0].freq;
        lenR = streams[1].numBytes;
        freqR = streams[1].freq;
        spec->offL = 0;
        spec->offR = DISC_CHANNEL_CHUNK;
        spec->channels = 2;
    } else if (numStreams == 1) {
        lenL = streams[0].numBytes;
        freqL = streams[0].freq;
        lenR = lenL;
        freqR = freqL;
        spec->offL = 0;
        spec->offR = 0;
        spec->channels = 1;
    } else {
        SetError(error, "unsupported track NumStreams " + std::to_string(numStreams));
        return false;
    }

    if (freqL < MIN_STREAM_SAMPLE_RATE || freqL > MAX_STREAM_SAMPLE_RATE ||
        (spec->channels == 2 && freqL != freqR)) {
        SetError(error, "invalid stream sample rates (" + std::to_string(freqL) + ", " + std::to_string(freqR) +
                            ") for NumStreams=" + std::to_string(numStreams));
        return false;
    }

    uint32_t minLen = (spec->channels == 1) ? lenL : std::min(lenL, lenR);
    spec->chBytes = (minLen / static_cast<uint32_t>(ADPCM_BLOCK_BYTES)) * static_cast<uint32_t>(ADPCM_BLOCK_BYTES);
    const uint64_t numBlocks = static_cast<uint64_t>(spec->chBytes) / ADPCM_BLOCK_BYTES;
    const uint64_t totalFrames64 = numBlocks * ADPCM_BLOCK_SAMPLES;
    if (totalFrames64 == 0) {
        SetError(error, "stream track contains zero audio frames");
        return false;
    }
    if (totalFrames64 > std::numeric_limits<uint32_t>::max()) {
        SetError(error, "stream track frame count overflows uint32");
        return false;
    }
    const uint64_t adpcmOutBytes64 =
        static_cast<uint64_t>(spec->chBytes) * static_cast<uint64_t>(spec->channels);
    const uint64_t payloadBytes64 = static_cast<uint64_t>(P2AD_HEADER_BYTES) + adpcmOutBytes64;
    if (payloadBytes64 > static_cast<uint64_t>(std::numeric_limits<int32_t>::max())) {
        SetError(error, "stream track payload size exceeds signed 32-bit offset range");
        return false;
    }
    spec->sampleRate = freqL;
    spec->totalFrames = static_cast<uint32_t>(totalFrames64);
    return true;
}

uint64_t RequiredDiscPayloadBytes(const ParsedStreamSpec &spec)
{
    if (spec.chBytes == 0)
        return 0;
    if (spec.channels == 1)
        return static_cast<uint64_t>(spec.chBytes);
    const uint64_t fullFrames = (static_cast<uint64_t>(spec.chBytes) - 1u) / DISC_CHANNEL_CHUNK;
    const uint64_t lastTake = static_cast<uint64_t>(spec.chBytes) - fullFrames * DISC_CHANNEL_CHUNK;
    return fullFrames * DISC_FRAME_STRIDE + static_cast<uint64_t>(spec.offR) + lastTake;
}

bool IsSafePackNameChar(unsigned char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
}

void PackP2adHeader(uint8_t out[P2AD_HEADER_BYTES], const ParsedStreamSpec &spec)
{
    std::memcpy(out, P2AD_MAGIC, 4);
    WriteU16(out + 4, spec.sampleRate);
    WriteU16(out + 6, spec.channels);
    WriteU32(out + 8, spec.totalFrames);
    WriteU32(out + 12, P2AD_CHUNK_BYTES);
}

bool ConvertStreamTrackStreamingInternal(const DiscReader &disc, std::mutex *readMutex, const std::string &packDiscPath,
                                         uint64_t trackOffset, uint32_t discPayloadLen, const ByteWriter &writer,
                                         StreamScratch *scratch, const std::atomic<bool> *cancel,
                                         uint32_t *outPayloadBytes, bool *cancelledOut, std::string *error)
{
    if (cancelledOut)
        *cancelledOut = false;
    if (trackOffset > std::numeric_limits<uint64_t>::max() - TRACK_HEADER_BYTES ||
        static_cast<uint64_t>(discPayloadLen) >
            std::numeric_limits<uint64_t>::max() - (trackOffset + TRACK_HEADER_BYTES)) {
        SetError(error, "stream track offset overflows 64-bit range");
        return false;
    }
    uint8_t headerBytes[TRACK_HEADER_BYTES];
    if (!ReadRangeWithOptionalLock(disc, readMutex, packDiscPath, trackOffset, TRACK_HEADER_BYTES, headerBytes, error))
        return false;

    ParsedStreamSpec spec;
    if (!ResolveTrackStreamSpec(headerBytes, TRACK_HEADER_BYTES, &spec, error))
        return false;

    const uint64_t requiredDiscBytes = RequiredDiscPayloadBytes(spec);
    if (requiredDiscBytes > static_cast<uint64_t>(discPayloadLen)) {
        SetError(error, "stream track payload truncated (" + std::to_string(discPayloadLen) + " < " +
                            std::to_string(requiredDiscBytes) + ")");
        return false;
    }

    uint8_t p2adHeader[P2AD_HEADER_BYTES];
    PackP2adHeader(p2adHeader, spec);

    if (!writer(headerBytes, TRACK_HEADER_BYTES, error))
        return false;
    if (!writer(p2adHeader, P2AD_HEADER_BYTES, error))
        return false;

    if (spec.channels == 1) {
        if (spec.chBytes > discPayloadLen) {
            SetError(error, "mono track truncated (" + std::to_string(discPayloadLen) + " < " +
                                std::to_string(spec.chBytes) + ")");
            return false;
        }
        uint32_t remaining = spec.chBytes;
        uint64_t srcPos = trackOffset + TRACK_HEADER_BYTES;
        if (remaining > 0 && scratch->readBuf.size() < std::min<size_t>(COPY_CHUNK_BYTES, remaining))
            scratch->readBuf.resize(std::min<size_t>(COPY_CHUNK_BYTES, remaining));
        while (remaining > 0) {
            if (cancel && cancel->load(std::memory_order_relaxed)) {
                if (cancelledOut)
                    *cancelledOut = true;
                SetError(error, "cancelled");
                return false;
            }
            size_t chunk = std::min<size_t>(COPY_CHUNK_BYTES, remaining);
            if (scratch->readBuf.size() < chunk)
                scratch->readBuf.resize(chunk);
            if (!ReadRangeWithOptionalLock(disc, readMutex, packDiscPath, srcPos, chunk, scratch->readBuf.data(),
                                           error)) {
                return false;
            }
            if (!writer(scratch->readBuf.data(), chunk, error))
                return false;
            srcPos += chunk;
            remaining -= static_cast<uint32_t>(chunk);
        }
        *outPayloadBytes = static_cast<uint32_t>(static_cast<uint64_t>(P2AD_HEADER_BYTES) + spec.chBytes);
        return true;
    }

    uint64_t remaining = spec.chBytes;
    uint64_t framePos = 0;
    while (remaining > 0) {
        if (cancel && cancel->load(std::memory_order_relaxed)) {
            if (cancelledOut)
                *cancelledOut = true;
            SetError(error, "cancelled");
            return false;
        }
        const uint64_t framesLeft = (remaining + DISC_CHANNEL_CHUNK - 1u) / DISC_CHANNEL_CHUNK;
        const uint64_t batchFrames = std::min<uint64_t>(framesLeft, STREAM_BATCH_FRAMES);
        if (batchFrames == 0) {
            SetError(error, "stereo track frame batch calculation failed");
            return false;
        }

        if (framePos > discPayloadLen) {
            SetError(error, "stereo track truncated past declared payload size");
            return false;
        }
        const uint64_t availPayload = static_cast<uint64_t>(discPayloadLen) - framePos;
        const uint64_t desiredRead = batchFrames * DISC_FRAME_STRIDE;
        const size_t batchReadBytes = static_cast<size_t>(std::min<uint64_t>(desiredRead, availPayload));

        const uint64_t lastFrameRel = (batchFrames - 1u) * DISC_FRAME_STRIDE;
        const uint64_t remBeforeLast = remaining - (batchFrames - 1u) * DISC_CHANNEL_CHUNK;
        const uint64_t lastTake = std::min<uint64_t>(DISC_CHANNEL_CHUNK, remBeforeLast);
        if (lastFrameRel + spec.offR + lastTake > batchReadBytes) {
            SetError(error, "stereo track truncated at frame offset");
            return false;
        }

        if (scratch->readBuf.size() < batchReadBytes)
            scratch->readBuf.resize(batchReadBytes);
        if (!ReadRangeWithOptionalLock(disc, readMutex, packDiscPath, trackOffset + TRACK_HEADER_BYTES + framePos,
                                       batchReadBytes, scratch->readBuf.data(), error)) {
            return false;
        }

        const uint64_t batchChBytes = std::min<uint64_t>(remaining, batchFrames * DISC_CHANNEL_CHUNK);
        const size_t batchOutBytes = static_cast<size_t>(batchChBytes * 2u);
        if (scratch->interleaveBuf.size() < batchOutBytes)
            scratch->interleaveBuf.resize(batchOutBytes);

        uint8_t *outPtr = scratch->interleaveBuf.data();
        for (uint64_t f = 0; f < batchFrames; ++f) {
            const uint32_t take = static_cast<uint32_t>(std::min<uint64_t>(DISC_CHANNEL_CHUNK, remaining));
            const uint8_t *framePtr = scratch->readBuf.data() + static_cast<size_t>(f) * DISC_FRAME_STRIDE;
            InterleaveStereoAdpcmFast(framePtr + spec.offL, framePtr + spec.offR, take, outPtr);
            outPtr += static_cast<size_t>(take) * 2;
            remaining -= take;
        }

        if (!writer(scratch->interleaveBuf.data(), batchOutBytes, error))
            return false;

        framePos += batchFrames * DISC_FRAME_STRIDE;
    }

    *outPayloadBytes =
        static_cast<uint32_t>(static_cast<uint64_t>(P2AD_HEADER_BYTES) + static_cast<uint64_t>(spec.chBytes) * 2u);
    return true;
}

bool RebuildGenrlPackInternal(const DiscReader &disc, std::mutex *readMutex, const std::string &genrlDiscPath,
                              const std::vector<LookupEntry> &bankEntries, uint8_t genrlPackIdx,
                              const ByteWriter *writer, const std::atomic<bool> *cancel,
                              std::vector<LookupEntry> *updatedEntries, std::map<uint32_t, uint32_t> *newSizes,
                              bool *cancelledOut, std::string *error)
{
    if (cancelledOut)
        *cancelledOut = false;
    struct BankRef {
        uint32_t bankId;
        uint32_t offset;
        uint32_t size;
    };
    std::vector<BankRef> genrlBanks;
    for (uint32_t bid = 0; bid < bankEntries.size(); ++bid) {
        if (bankEntries[bid].packFile == genrlPackIdx)
            genrlBanks.push_back({bid, bankEntries[bid].fileOffset, bankEntries[bid].numBytes});
    }
    std::stable_sort(genrlBanks.begin(), genrlBanks.end(),
                     [](const BankRef &a, const BankRef &b) { return a.offset < b.offset; });

    for (const auto &req : GetGenrlReindexSpecs()) {
        bool found = false;
        for (const auto &ref : genrlBanks) {
            if (ref.bankId == req.bankId) {
                found = true;
                break;
            }
        }
        if (!found) {
            SetError(error, "GENRL is missing required bank " + std::to_string(req.bankId));
            return false;
        }
    }

    uint64_t genrlPackSize = 0;
    {
        std::unique_lock<std::mutex> lock;
        if (readMutex)
            lock = std::unique_lock<std::mutex>(*readMutex);
        if (!disc.FileSize(genrlDiscPath, &genrlPackSize, error))
            return false;
    }

    *updatedEntries = bankEntries;
    newSizes->clear();

    std::vector<uint8_t> headerBuf(BANK_HEADER_BYTES);
    std::vector<uint8_t> payloadBuf;
    std::vector<uint8_t> reindexedHeader;
    std::vector<uint8_t> reindexedPayload;

    uint64_t prevEnd = 0;
    bool hasPrev = false;
    uint64_t outOffset = 0;
    for (const auto &ref : genrlBanks) {
        if (cancel && cancel->load(std::memory_order_relaxed)) {
            if (cancelledOut)
                *cancelledOut = true;
            SetError(error, "cancelled");
            return false;
        }
        if (hasPrev && static_cast<uint64_t>(ref.offset) < prevEnd) {
            SetError(error, "GENRL bank " + std::to_string(ref.bankId) + " overlaps previous bank");
            return false;
        }
        if (ref.offset > genrlPackSize || BANK_HEADER_BYTES > genrlPackSize - ref.offset ||
            ref.size > genrlPackSize - ref.offset - BANK_HEADER_BYTES) {
            SetError(error, "GENRL bank " + std::to_string(ref.bankId) + " exceeds pack file size");
            return false;
        }
        prevEnd = static_cast<uint64_t>(ref.offset) + BANK_HEADER_BYTES + ref.size;
        hasPrev = true;
        const GenrlReindexSpec *spec = FindGenrlReindexSpec(ref.bankId);
        if (!writer && !spec) {
            // Skipping output writes only requires re-indexing banks whose size changes.
            if (outOffset > std::numeric_limits<uint32_t>::max()) {
                SetError(error, "rebuilt GENRL pack offset overflows uint32");
                return false;
            }
            (*updatedEntries)[ref.bankId] = {genrlPackIdx, static_cast<uint32_t>(outOffset), ref.size};
            outOffset += static_cast<uint64_t>(BANK_HEADER_BYTES) + ref.size;
            if (outOffset > FAT32_MAX_FILE_BYTES) {
                SetError(error, "rebuilt GENRL pack exceeds 4 GiB FAT32 file limit");
                return false;
            }
            continue;
        }

        if (!ReadRangeWithOptionalLock(disc, readMutex, genrlDiscPath, ref.offset, BANK_HEADER_BYTES, headerBuf.data(),
                                       error)) {
            return false;
        }
        payloadBuf.resize(ref.size);
        if (ref.size > 0 &&
            !ReadRangeWithOptionalLock(disc, readMutex, genrlDiscPath,
                                       static_cast<uint64_t>(ref.offset) + BANK_HEADER_BYTES, ref.size,
                                       payloadBuf.data(), error)) {
            return false;
        }

        const uint8_t *writeHeaderPtr = headerBuf.data();
        const uint8_t *writePayloadPtr = payloadBuf.data();
        uint32_t outSize = ref.size;

        if (spec) {
            if (!ReindexSfxBank(headerBuf.data(), BANK_HEADER_BYTES, payloadBuf.data(), payloadBuf.size(),
                                spec->indexMap, spec->expectedPs2Sounds, &reindexedHeader, &reindexedPayload, error)) {
                return false;
            }
            writeHeaderPtr = reindexedHeader.data();
            writePayloadPtr = reindexedPayload.data();
            outSize = static_cast<uint32_t>(reindexedPayload.size());
            (*newSizes)[ref.bankId] = outSize;
        }

        if (outOffset > std::numeric_limits<uint32_t>::max()) {
            SetError(error, "rebuilt GENRL pack offset overflows uint32");
            return false;
        }

        const uint64_t nextOutOffset = outOffset + static_cast<uint64_t>(BANK_HEADER_BYTES) + outSize;
        if (nextOutOffset > FAT32_MAX_FILE_BYTES) {
            SetError(error, "rebuilt GENRL pack exceeds 4 GiB FAT32 file limit");
            return false;
        }

        if (writer) {
            if (!(*writer)(writeHeaderPtr, BANK_HEADER_BYTES, error))
                return false;
            if (outSize > 0 && !(*writer)(writePayloadPtr, outSize, error))
                return false;
        }

        (*updatedEntries)[ref.bankId] = {genrlPackIdx, static_cast<uint32_t>(outOffset), outSize};
        outOffset = nextOutOffset;
    }

    return true;
}

bool CopyDiscFileStreaming(const DiscReader &disc, std::mutex *readMutex, const std::string &discPath,
                           const std::string &dstPath, const std::atomic<bool> *cancel, uint64_t *writtenBytes,
                           bool *cancelledOut, std::string *error)
{
    if (cancelledOut)
        *cancelledOut = false;
    uint64_t totalSize = 0;
    {
        std::unique_lock<std::mutex> lock;
        if (readMutex)
            lock = std::unique_lock<std::mutex>(*readMutex);
        if (!disc.FileSize(discPath, &totalSize, error))
            return false;
    }
    if (totalSize > FAT32_MAX_FILE_BYTES) {
        SetError(error, discPath + " exceeds 4 GiB FAT32 file limit");
        return false;
    }

    BufferedFileWriter writer;
    if (!writer.Open(dstPath, error))
        return false;

    std::vector<uint8_t> buf(std::min<uint64_t>(COPY_CHUNK_BYTES, totalSize ? totalSize : 1));
    uint64_t offset = 0;
    while (offset < totalSize) {
        if (cancel && cancel->load(std::memory_order_relaxed)) {
            if (cancelledOut)
                *cancelledOut = true;
            SetError(error, "cancelled");
            return false;
        }
        size_t chunk = static_cast<size_t>(std::min<uint64_t>(COPY_CHUNK_BYTES, totalSize - offset));
        if (!ReadRangeWithOptionalLock(disc, readMutex, discPath, offset, chunk, buf.data(), error))
            return false;
        if (!writer.Write(buf.data(), chunk, error))
            return false;
        offset += chunk;
    }

    if (!writer.Close(error))
        return false;
    if (writtenBytes)
        *writtenBytes = writer.TotalWritten();
    return true;
}

bool ReadAllBankSoundCounts(const DiscReader &disc, const std::vector<std::string> &sfxPackNames,
                            const std::vector<LookupEntry> &bankEntries, const std::atomic<bool> *cancel,
                            std::vector<uint16_t> *counts, bool *cancelledOut, std::string *error)
{
    if (cancelledOut)
        *cancelledOut = false;
    std::vector<std::string> discPaths;
    std::vector<uint64_t> packSizes;
    discPaths.reserve(sfxPackNames.size());
    packSizes.reserve(sfxPackNames.size());
    for (const auto &name : sfxPackNames) {
        if (cancel && cancel->load(std::memory_order_relaxed)) {
            if (cancelledOut)
                *cancelledOut = true;
            SetError(error, "cancelled");
            return false;
        }
        std::string p = "AUDIO/SFX/" + name + "01.PAK";
        if (!disc.HasFile(p)) {
            SetError(error, p + " is not on the disc");
            return false;
        }
        uint64_t packSize = 0;
        if (!disc.FileSize(p, &packSize, error))
            return false;
        discPaths.push_back(std::move(p));
        packSizes.push_back(packSize);
    }

    counts->clear();
    counts->reserve(bankEntries.size());
    uint8_t raw[2];
    for (size_t idx = 0; idx < bankEntries.size(); ++idx) {
        if (cancel && cancel->load(std::memory_order_relaxed)) {
            if (cancelledOut)
                *cancelledOut = true;
            SetError(error, "cancelled");
            return false;
        }
        const auto &entry = bankEntries[idx];
        if (entry.packFile >= discPaths.size()) {
            SetError(error, "BANKLKUP.DAT bank " + std::to_string(idx) + " references invalid SFX pack " +
                                std::to_string(entry.packFile));
            return false;
        }
        const uint64_t packSize = packSizes[entry.packFile];
        if (entry.fileOffset > packSize || BANK_HEADER_BYTES > packSize - entry.fileOffset ||
            entry.numBytes > packSize - entry.fileOffset - BANK_HEADER_BYTES) {
            SetError(error, "BANKLKUP.DAT bank " + std::to_string(idx) + " span exceeds " +
                                discPaths[entry.packFile]);
            return false;
        }
        if (!disc.ReadRange(discPaths[entry.packFile], entry.fileOffset, 2, raw, error))
            return false;
        const uint16_t soundCount = ReadU16(raw);
        if (soundCount > BANK_HEADER_SOUNDS) {
            SetError(error, "BANKLKUP.DAT bank " + std::to_string(idx) + " sound count " +
                                std::to_string(soundCount) + " exceeds " + std::to_string(BANK_HEADER_SOUNDS));
            return false;
        }
        counts->push_back(soundCount);
    }
    return true;
}

// Ratcliff-Obershelp sequence matching matching Python difflib.SequenceMatcher(autojunk=False).
struct ContextSignature {
    int16_t gen;
    int16_t emg;
    int16_t gng;
    bool hasPly;
    bool hasGfd;

    bool operator==(const ContextSignature &o) const
    {
        return gen == o.gen && emg == o.emg && gng == o.gng && hasPly == o.hasPly && hasGfd == o.hasGfd;
    }
};

int16_t TranslateRawContextId(int16_t rawId, const std::vector<int16_t> *removedSorted)
{
    if (!removedSorted || removedSorted->empty())
        return rawId;
    int16_t translated = rawId;
    for (int16_t rem : *removedSorted) {
        if (rem <= translated)
            ++translated;
        else
            break;
    }
    return translated;
}

bool ValidateSpeechTableStructure(uint16_t plyRows, uint16_t gfdRows, uint16_t ctxRows,
                                  const std::vector<uint8_t> &genSpeechLookup,
                                  const std::vector<int16_t> &plySpeechLookup,
                                  const std::vector<int16_t> &gfdSpeechLookup,
                                  const std::vector<SpeechContextRow> &speechContextLookup,
                                  const std::vector<int16_t> *removedSorted,
                                  const std::vector<uint16_t> *bankSoundCounts, std::string *error)
{
    if (plyRows > PS2A_PLY_MAX_ROWS || gfdRows > PS2A_GFD_MAX_ROWS || ctxRows > PS2A_CTX_MAX_ROWS) {
        SetError(error, "PS2AUDIO.DAT speech table row count exceeds format capacity");
        return false;
    }
    if (speechContextLookup.size() != ctxRows) {
        SetError(error, "speechContextLookup length does not match ctxRows");
        return false;
    }
    const size_t expectedGen = GEN_SPEECH_ROWS * GEN_SPEECH_VOICES * 2;
    if (genSpeechLookup.size() != expectedGen) {
        SetError(error, "genSpeechLookup must be " + std::to_string(expectedGen) + " bytes");
        return false;
    }
    if (plySpeechLookup.size() != static_cast<size_t>(plyRows) * PLY_SPEECH_VOICES * 2) {
        SetError(error, "plySpeechLookup length does not match plyRows");
        return false;
    }
    if (gfdSpeechLookup.size() != static_cast<size_t>(gfdRows) * GFD_SPEECH_VOICES * 2) {
        SetError(error, "gfdSpeechLookup length does not match gfdRows");
        return false;
    }

    for (size_t idx = 0; idx < speechContextLookup.size(); ++idx) {
        const auto &row = speechContextLookup[idx];
        const int16_t rawId = row[0];
        if (rawId < 0 || rawId > CONTEXT_GLOBAL_END) {
            SetError(error, "context row " + std::to_string(idx) + " raw context ID out of bounds");
            return false;
        }
        const int16_t translatedId = TranslateRawContextId(rawId, removedSorted);
        if (translatedId < 0 || translatedId > CONTEXT_GLOBAL_END) {
            SetError(error, "context row " + std::to_string(idx) + " translated context ID out of bounds");
            return false;
        }
        const bool isPain =
            translatedId > CONTEXT_GLOBAL_PAIN_START && translatedId < CONTEXT_GLOBAL_PAIN_END;
        const int16_t colLimits[5] = {
            isPain ? PAIN_SPEECH_ROWS : static_cast<int16_t>(GEN_SPEECH_ROWS),
            isPain ? PAIN_SPEECH_ROWS : EMG_SPEECH_ROWS,
            isPain ? PAIN_SPEECH_ROWS : static_cast<int16_t>(plyRows),
            isPain ? PAIN_SPEECH_ROWS : GNG_SPEECH_ROWS,
            isPain ? PAIN_SPEECH_ROWS : static_cast<int16_t>(gfdRows),
        };
        static const char *const kColNames[5] = {"gen", "emg", "ply", "gng", "gfd"};
        for (size_t c = 1; c <= 5; ++c) {
            const int16_t val = row[c];
            if (val != -1 && (val < 0 || val >= colLimits[c - 1])) {
                SetError(error, "context row " + std::to_string(idx) + " " + kColNames[c - 1] +
                                    " index out of bounds");
                return false;
            }
        }
        if (row[6] < 0) {
            SetError(error, "context row " + std::to_string(idx) + " column 6 must be non-negative");
            return false;
        }
        if (row[7] != 0 && row[7] != 1) {
            SetError(error, "context row " + std::to_string(idx) + " column 7 must be 0 or 1");
            return false;
        }
    }

    if (bankSoundCounts) {
        if (GEN_VOICE_BANK_START + GEN_SPEECH_VOICES > bankSoundCounts->size() ||
            PLY_VOICE_BANK_START + PLY_SPEECH_VOICES > bankSoundCounts->size() ||
            GFD_VOICE_BANK_START + GFD_SPEECH_VOICES > bankSoundCounts->size()) {
            SetError(error, "bankSoundCounts is smaller than required speech voice bank range");
            return false;
        }
    }

    for (size_t ctx = 0; ctx < GEN_SPEECH_ROWS; ++ctx) {
        for (size_t voice = 0; voice < GEN_SPEECH_VOICES; ++voice) {
            const size_t base = (ctx * GEN_SPEECH_VOICES + voice) * 2;
            const uint8_t first = genSpeechLookup[base];
            const uint8_t last = genSpeechLookup[base + 1];
            if (first == 255)
                continue;
            if (first > last || last >= 255u) {
                SetError(error, "gGenSpeechLookup[" + std::to_string(ctx) + "][" + std::to_string(voice) +
                                    "] has invalid sound range");
                return false;
            }
            if (bankSoundCounts) {
                const uint16_t limit = (*bankSoundCounts)[GEN_VOICE_BANK_START + voice];
                if (last >= limit) {
                    SetError(error, "gGenSpeechLookup[" + std::to_string(ctx) + "][" + std::to_string(voice) +
                                        "] range exceeds bank size " + std::to_string(limit));
                    return false;
                }
            }
        }
    }

    for (size_t ctx = 0; ctx < plyRows; ++ctx) {
        for (size_t voice = 0; voice < PLY_SPEECH_VOICES; ++voice) {
            const size_t base = (ctx * PLY_SPEECH_VOICES + voice) * 2;
            const int16_t first = plySpeechLookup[base];
            const int16_t last = plySpeechLookup[base + 1];
            if (!((first == -1 && last == -1) ||
                  (first >= 0 && first <= last && last < static_cast<int16_t>(BANK_HEADER_SOUNDS)))) {
                SetError(error, "gPlySpeechLookup[" + std::to_string(ctx) + "][" + std::to_string(voice) +
                                    "] has invalid sound range");
                return false;
            }
            if (bankSoundCounts && first != -1) {
                const uint16_t limit = (*bankSoundCounts)[PLY_VOICE_BANK_START + voice];
                if (static_cast<uint16_t>(last) >= limit) {
                    SetError(error, "gPlySpeechLookup[" + std::to_string(ctx) + "][" + std::to_string(voice) +
                                        "] range exceeds bank size " + std::to_string(limit));
                    return false;
                }
            }
        }
    }

    for (size_t ctx = 0; ctx < gfdRows; ++ctx) {
        for (size_t voice = 0; voice < GFD_SPEECH_VOICES; ++voice) {
            const size_t base = (ctx * GFD_SPEECH_VOICES + voice) * 2;
            const int16_t first = gfdSpeechLookup[base];
            const int16_t last = gfdSpeechLookup[base + 1];
            if (!((first == -1 && last == -1) ||
                  (first >= 0 && first <= last && last < static_cast<int16_t>(BANK_HEADER_SOUNDS)))) {
                SetError(error, "gGfdSpeechLookup[" + std::to_string(ctx) + "][" + std::to_string(voice) +
                                    "] has invalid sound range");
                return false;
            }
            if (bankSoundCounts && first != -1) {
                const uint16_t limit = (*bankSoundCounts)[GFD_VOICE_BANK_START + voice];
                if (static_cast<uint16_t>(last) >= limit) {
                    SetError(error, "gGfdSpeechLookup[" + std::to_string(ctx) + "][" + std::to_string(voice) +
                                        "] range exceeds bank size " + std::to_string(limit));
                    return false;
                }
            }
        }
    }

    return true;
}

bool ValidateRemovedAlignment(const std::vector<SpeechContextRow> &pcCtxRows,
                              const std::set<int16_t> &pcGids,
                              const std::map<int16_t, SpeechContextRow> &ps2ByGid,
                              const std::vector<int16_t> &removedSorted, size_t expectedDelta)
{
    if (removedSorted.size() != expectedDelta)
        return false;
    std::set<int16_t> removedSet;
    for (size_t i = 0; i < removedSorted.size(); ++i) {
        if (i > 0 && removedSorted[i] <= removedSorted[i - 1])
            return false;
        if (!pcGids.count(removedSorted[i]))
            return false;
        removedSet.insert(removedSorted[i]);
    }
    for (const auto &pcRow : pcCtxRows) {
        const int16_t pcGid = pcRow[0];
        if (removedSet.count(pcGid))
            continue;
        int16_t shift = 0;
        for (int16_t rem : removedSorted) {
            if (rem < pcGid)
                ++shift;
        }
        const int16_t ps2Gid = static_cast<int16_t>(pcGid - shift);
        auto it = ps2ByGid.find(ps2Gid);
        if (it == ps2ByGid.end())
            return false;
        const auto &ps2Row = it->second;
        // GEN, EMG, and GNG context IDs remain identical across aligned PC and PS2 rows.
        if (pcRow[1] != ps2Row[1] || pcRow[2] != ps2Row[2] || pcRow[4] != ps2Row[4])
            return false;
        // PS2 may blank an individual PLY/GFD slot to -1, but never adds one PC lacked.
        if ((pcRow[3] < 0 && ps2Row[3] >= 0) || (pcRow[5] < 0 && ps2Row[5] >= 0))
            return false;
    }
    return true;
}

struct MatchBlock {
    size_t a;
    size_t b;
    size_t size;
};

void CollectMatchingBlocks(const std::vector<ContextSignature> &a, const std::vector<ContextSignature> &b, size_t alo,
                           size_t ahi, size_t blo, size_t bhi, std::vector<MatchBlock> &blocks)
{
    size_t bestI = alo;
    size_t bestJ = blo;
    size_t bestSize = 0;

    std::vector<size_t> prevRun(bhi - blo, 0);
    std::vector<size_t> currRun(bhi - blo, 0);
    for (size_t i = alo; i < ahi; ++i) {
        std::fill(currRun.begin(), currRun.end(), 0);
        for (size_t j = blo; j < bhi; ++j) {
            if (a[i] == b[j]) {
                size_t k = (j > blo) ? (prevRun[j - 1 - blo] + 1) : 1;
                currRun[j - blo] = k;
                if (k > bestSize) {
                    bestI = i + 1 - k;
                    bestJ = j + 1 - k;
                    bestSize = k;
                }
            }
        }
        prevRun.swap(currRun);
    }

    if (bestSize > 0) {
        if (alo < bestI && blo < bestJ)
            CollectMatchingBlocks(a, b, alo, bestI, blo, bestJ, blocks);
        blocks.push_back({bestI, bestJ, bestSize});
        if (bestI + bestSize < ahi && bestJ + bestSize < bhi)
            CollectMatchingBlocks(a, b, bestI + bestSize, ahi, bestJ + bestSize, bhi, blocks);
    }
}

bool ParsePackFilter(bool enabled, const std::vector<std::string> &filterList, const std::vector<std::string> &allNames,
                     const char *label, std::set<std::string> *selected, std::string *error)
{
    selected->clear();
    if (!enabled)
        return true;
    if (filterList.empty()) {
        for (const auto &name : allNames)
            selected->insert(name);
        return true;
    }

    std::map<std::string, std::string> byUpper;
    for (const auto &name : allNames)
        byUpper[ToUpperAscii(name)] = name;

    std::vector<std::string> unknown;
    for (const auto &item : filterList) {
        std::string key = ToUpperAscii(TrimAscii(item));
        if (key.empty())
            continue;
        auto it = byUpper.find(key);
        if (it == byUpper.end())
            unknown.push_back(key);
        else
            selected->insert(it->second);
    }
    if (!unknown.empty()) {
        std::ostringstream oss;
        oss << "unknown " << label << " pack names: ";
        for (size_t i = 0; i < unknown.size(); ++i) {
            if (i > 0)
                oss << ", ";
            oss << unknown[i];
        }
        SetError(error, oss.str());
        return false;
    }
    return true;
}

}  // namespace

const std::vector<SpeechContextRow> &DefaultPcSpeechContextRows()
{
    static const std::vector<SpeechContextRow> rows = []() {
        const size_t count = sizeof(kDefaultPcSpeechContextRows) / sizeof(kDefaultPcSpeechContextRows[0]);
        std::vector<SpeechContextRow> out;
        out.reserve(count);
        for (size_t i = 0; i < count; ++i) {
            SpeechContextRow row{};
            for (size_t c = 0; c < CTX_COLUMNS; ++c)
                row[c] = kDefaultPcSpeechContextRows[i][c];
            out.push_back(row);
        }
        return out;
    }();
    return rows;
}

const std::vector<int16_t> &DefaultPcMuffledContextIds()
{
    static const std::vector<int16_t> ids(
        kDefaultPcMuffledContextIds,
        kDefaultPcMuffledContextIds + sizeof(kDefaultPcMuffledContextIds) / sizeof(kDefaultPcMuffledContextIds[0]));
    return ids;
}

const std::map<std::string, uint32_t> &DefaultPcCutsceneMap()
{
    static const std::map<std::string, uint32_t> map = []() {
        std::map<std::string, uint32_t> out;
        const size_t count = sizeof(kDefaultPcCutsceneEntries) / sizeof(kDefaultPcCutsceneEntries[0]);
        for (size_t i = 0; i < count; ++i)
            out[kDefaultPcCutsceneEntries[i].first] = kDefaultPcCutsceneEntries[i].second;
        return out;
    }();
    return map;
}

std::vector<int16_t> DecodeSpuAdpcm(const uint8_t *data, size_t size, size_t maxBlocks, int32_t initialOld,
                                    int32_t initialOlder)
{
    size_t numBlocks = size / ADPCM_BLOCK_BYTES;
    if (maxBlocks < numBlocks)
        numBlocks = maxBlocks;
    std::vector<int16_t> out;
    out.reserve(numBlocks * ADPCM_BLOCK_SAMPLES);

    int32_t old = initialOld;
    int32_t older = initialOlder;
    for (size_t blockIdx = 0; blockIdx < numBlocks; ++blockIdx) {
        size_t base = blockIdx * ADPCM_BLOCK_BYTES;
        bool isTerminator = (data[base] == 0x00u && data[base + 1] == 0x07u &&
                             (data[base + 2] == 0x77u || data[base + 2] == 0x00u));
        if (isTerminator) {
            for (size_t byteIdx = 3; byteIdx < ADPCM_BLOCK_BYTES; ++byteIdx) {
                if (data[base + byteIdx] != data[base + 2]) {
                    isTerminator = false;
                    break;
                }
            }
        }
        if (isTerminator) {
            old = 0;
            older = 0;
            out.insert(out.end(), ADPCM_BLOCK_SAMPLES, 0);
            continue;
        }
        uint8_t header = data[base];
        int shift = header & 0x0F;
        if (shift > 12)
            shift = 9;
        int filt = header >> 4;
        const int32_t f0 = SPU_ADPCM_FILTERS[filt < 5 ? filt : 4][0];
        const int32_t f1 = SPU_ADPCM_FILTERS[filt < 5 ? filt : 4][1];
        const int32_t scale = 1 << (12 - shift);

        for (size_t byteIdx = 2; byteIdx < ADPCM_BLOCK_BYTES; ++byteIdx) {
            uint8_t byteVal = data[base + byteIdx];
            int nibbles[2] = {byteVal & 0x0F, byteVal >> 4};
            for (int n = 0; n < 2; ++n) {
                int32_t nibble = nibbles[n];
                if (nibble > 7)
                    nibble -= 16;
                int32_t sample = nibble * scale + FloorDiv64(old * f0 + older * f1 + 32);
                if (sample < -32768)
                    sample = -32768;
                else if (sample > 32767)
                    sample = 32767;
                out.push_back(static_cast<int16_t>(sample));
                older = old;
                old = sample;
            }
        }
    }
    return out;
}

bool DecodeP2adStream(const uint8_t *data, size_t size, DecodedP2adStream *out, size_t startBlock, size_t maxBlocks,
                      std::string *error)
{
    if (!data || !out) {
        SetError(error, "null buffer passed to DecodeP2adStream");
        return false;
    }
    if (size < P2AD_HEADER_BYTES) {
        SetError(error, "P2AD payload is shorter than its 16-byte header");
        return false;
    }
    if (std::memcmp(data, P2AD_MAGIC, 4) != 0) {
        SetError(error, "unexpected P2AD magic");
        return false;
    }
    uint16_t sampleRate = ReadU16(data + 4);
    uint16_t channels = ReadU16(data + 6);
    uint32_t totalFrames = ReadU32(data + 8);
    uint32_t chunkBytes = ReadU32(data + 12);

    if (channels != 1 && channels != 2) {
        SetError(error, "unsupported P2AD channel count " + std::to_string(channels));
        return false;
    }
    if (chunkBytes != P2AD_CHUNK_BYTES) {
        SetError(error, "unsupported P2AD chunk_adpcm_bytes " + std::to_string(chunkBytes));
        return false;
    }

    const uint8_t *payload = data + P2AD_HEADER_BYTES;
    size_t payloadSize = size - P2AD_HEADER_BYTES;
    size_t stride = ADPCM_BLOCK_BYTES * channels;
    size_t totalBlocks = payloadSize / stride;
    if (totalFrames != totalBlocks * ADPCM_BLOCK_SAMPLES) {
        SetError(error, "P2AD total_frames " + std::to_string(totalFrames) + " does not match " +
                            std::to_string(totalBlocks * ADPCM_BLOCK_SAMPLES));
        return false;
    }
    if (startBlock > totalBlocks) {
        SetError(error, "P2AD start_block " + std::to_string(startBlock) + " out of range 0.." +
                            std::to_string(totalBlocks));
        return false;
    }
    size_t endBlock = totalBlocks;
    if (maxBlocks < totalBlocks - startBlock)
        endBlock = startBlock + maxBlocks;

    std::vector<std::vector<uint8_t>> channelBlocks(channels);
    for (uint16_t ch = 0; ch < channels; ++ch)
        channelBlocks[ch].reserve((endBlock - startBlock) * ADPCM_BLOCK_BYTES);

    for (size_t blk = startBlock; blk < endBlock; ++blk) {
        size_t base = blk * stride;
        for (uint16_t ch = 0; ch < channels; ++ch) {
            const uint8_t *src = payload + base + ch * ADPCM_BLOCK_BYTES;
            channelBlocks[ch].insert(channelBlocks[ch].end(), src, src + ADPCM_BLOCK_BYTES);
        }
    }

    out->sampleRate = sampleRate;
    out->channels = channels;
    out->totalFrames = totalFrames;
    out->chunkAdpcmBytes = chunkBytes;
    out->pcm.clear();
    out->pcm.reserve(channels);
    for (uint16_t ch = 0; ch < channels; ++ch)
        out->pcm.push_back(DecodeSpuAdpcm(channelBlocks[ch].data(), channelBlocks[ch].size()));
    return true;
}

std::pair<double, int> PcmCorrelation(const std::vector<int16_t> &samplesA, const std::vector<int16_t> &samplesB,
                                      int maxLag, size_t maxPoints)
{
    size_t length = std::min(samplesA.size(), samplesB.size());
    if (maxLag < 0)
        maxLag = 0;
    if (length <= static_cast<size_t>(maxLag) * 2 + 16)
        maxLag = static_cast<int>(std::min<size_t>(static_cast<size_t>(maxLag), length / 4));
    if (length < static_cast<size_t>(maxLag) + 16)
        return {0.0, 0};

    size_t span = length - static_cast<size_t>(maxLag);
    size_t step = (maxPoints > 0) ? std::max<size_t>(1, span / maxPoints) : 1;
    double bestCorr = -1.0;
    int bestLag = 0;

    for (int lag = -maxLag; lag <= maxLag; ++lag) {
        size_t start = (lag < 0) ? static_cast<size_t>(-lag) : 0;
        size_t end = (lag > 0) ? (length - static_cast<size_t>(lag)) : length;
        double sumA = 0.0;
        double sumB = 0.0;
        double sumAB = 0.0;
        for (size_t idx = start; idx < end; idx += step) {
            double va = static_cast<double>(samplesA[idx]);
            double vb = static_cast<double>(samplesB[static_cast<size_t>(static_cast<ptrdiff_t>(idx) + lag)]);
            sumA += va * va;
            sumB += vb * vb;
            sumAB += va * vb;
        }
        double corr = (sumA > 0.0 && sumB > 0.0) ? (sumAB / std::sqrt(sumA * sumB)) : 0.0;
        if (corr > bestCorr) {
            bestCorr = corr;
            bestLag = lag;
        }
    }
    return {bestCorr, bestLag};
}

bool ParseSystemCnfBootFile(const uint8_t *data, size_t size, std::string *bootFile, std::string *error)
{
    if (size > 0 && !data) {
        SetError(error, "null buffer passed to ParseSystemCnfBootFile");
        return false;
    }
    return Ps2::ParseSystemCnf(data, size, bootFile, nullptr, nullptr, nullptr, error);
}

bool ParseElfSegments(const uint8_t *elfData, size_t elfSize, std::vector<ElfSegment> *segments, std::string *error)
{
    if (!elfData || !segments) {
        SetError(error, "null buffer passed to ParseElfSegments");
        return false;
    }
    if (elfSize < 52 || elfData[0] != 0x7F || elfData[1] != 'E' || elfData[2] != 'L' || elfData[3] != 'F') {
        SetError(error, "boot executable is not an ELF binary");
        return false;
    }
    if (elfData[4] != 1 || elfData[5] != 1) {
        SetError(error, "boot executable is not a 32-bit little-endian ELF");
        return false;
    }
    uint32_t ePhoff = ReadU32(elfData + 28);
    uint16_t ePhentsize = ReadU16(elfData + 42);
    uint16_t ePhnum = ReadU16(elfData + 44);
    if (ePhentsize < 32 ||
        static_cast<uint64_t>(ePhoff) + static_cast<uint64_t>(ePhentsize) * static_cast<uint64_t>(ePhnum) > elfSize) {
        SetError(error, "ELF program header table is truncated");
        return false;
    }

    segments->clear();
    for (uint16_t idx = 0; idx < ePhnum; ++idx) {
        const uint8_t *ph = elfData + ePhoff + static_cast<size_t>(idx) * ePhentsize;
        uint32_t pType = ReadU32(ph + 0);
        uint32_t pOffset = ReadU32(ph + 4);
        uint32_t pVaddr = ReadU32(ph + 8);
        uint32_t pFilesz = ReadU32(ph + 16);
        if (pType == 1 && pFilesz > 0) {
            if (static_cast<uint64_t>(pOffset) + static_cast<uint64_t>(pFilesz) > elfSize) {
                SetError(error, "ELF segment " + std::to_string(idx) + " extends past end of file");
                return false;
            }
            segments->push_back({pOffset, pVaddr, pFilesz});
        }
    }
    if (segments->empty()) {
        SetError(error, "ELF contains no loaded PT_LOAD segments");
        return false;
    }
    return true;
}

bool FileOffsetToVa(const std::vector<ElfSegment> &segments, uint32_t fileOffset, uint32_t *vaddr, std::string *error)
{
    for (const auto &seg : segments) {
        if (fileOffset >= seg.fileOffset && (fileOffset - seg.fileOffset) < seg.fileSize) {
            *vaddr = seg.vaddr + (fileOffset - seg.fileOffset);
            return true;
        }
    }
    std::ostringstream oss;
    oss << "file offset 0x" << std::hex << fileOffset << " does not fall in any ELF segment";
    SetError(error, oss.str());
    return false;
}

bool VaToFileOffset(const std::vector<ElfSegment> &segments, uint32_t vaddr, uint32_t *fileOffset)
{
    for (const auto &seg : segments) {
        if (vaddr >= seg.vaddr && (vaddr - seg.vaddr) < seg.fileSize) {
            *fileOffset = seg.fileOffset + (vaddr - seg.vaddr);
            return true;
        }
    }
    return false;
}

bool ScanScriptBanksAndNull(const uint8_t *elfData, size_t elfSize, const std::vector<ElfSegment> &segments,
                            std::array<int32_t, SCRIPT_BANKS_COUNT> *scriptBanks, int32_t *scriptNullBank,
                            bool useBankRange, int32_t minScriptBank, int32_t maxScriptBank, std::string *error)
{
    struct Match {
        std::array<int32_t, SCRIPT_BANKS_COUNT> table;
        int32_t nullBank;
    };
    std::vector<Match> matches;

    for (const auto &seg : segments) {
        size_t wordCount = seg.fileSize / 4;
        if (wordCount < 32)
            continue;
        const uint8_t *segBase = elfData + seg.fileOffset;
        auto wordAt = [segBase](size_t idx) -> uint32_t { return ReadU32(segBase + idx * 4); };

        for (size_t idx = 0; idx + 24 < wordCount; ++idx) {
            uint32_t w0 = wordAt(idx);
            // Match slti $at, reg_ev, 1800 followed shortly by slti $at, reg_ev, 2000.
            if ((w0 >> 26) != 0x0Au || (w0 & 0xFFFFu) != 1800u)
                continue;
            uint32_t regEv = (w0 >> 21) & 31u;

            size_t idx2000 = 0;
            bool found2000 = false;
            for (size_t k = 2; k < 14; ++k) {
                uint32_t wk = wordAt(idx + k);
                if ((wk >> 26) == 0x0Au && ((wk >> 21) & 31u) == regEv && (wk & 0xFFFFu) == 2000u) {
                    idx2000 = idx + k;
                    found2000 = true;
                    break;
                }
            }
            if (!found2000)
                continue;

            // Resolve folded address (&gScriptBanksLookup[-1800]) from lui + addiu.
            uint32_t tableVa = 0;
            size_t addiuIdx = 0;
            bool foundTableVa = false;
            size_t kLimit = std::min(wordCount - 4, idx2000 + 10);
            for (size_t k = idx2000 + 1; k < kLimit; ++k) {
                uint32_t wl = wordAt(k);
                if ((wl >> 26) != 0x0Fu)
                    continue;
                uint32_t regPtr = (wl >> 16) & 31u;
                uint32_t hi = wl & 0xFFFFu;
                size_t mLimit = std::min(wordCount - 2, k + 6);
                for (size_t m = k + 1; m < mLimit; ++m) {
                    uint32_t wa = wordAt(m);
                    if ((wa >> 26) == 0x09u && ((wa >> 21) & 31u) == regPtr) {
                        int32_t lo = static_cast<int32_t>(static_cast<int16_t>(wa & 0xFFFFu));
                        uint32_t foldedVa = static_cast<uint32_t>((hi << 16) + static_cast<uint32_t>(lo));
                        tableVa = static_cast<uint32_t>(foldedVa + 1800u * 4u);
                        addiuIdx = m;
                        foundTableVa = true;
                        break;
                    }
                }
                if (foundTableVa)
                    break;
            }
            if (!foundTableVa)
                continue;

            // Find ori reg, $zero, 0xffff followed by addiu reg, $zero, script_null_bank.
            int32_t nullBank = 0;
            bool foundNull = false;
            size_t nullKLimit = std::min(wordCount - 2, addiuIdx + 24);
            for (size_t k = addiuIdx + 1; k < nullKLimit; ++k) {
                uint32_t wf = wordAt(k);
                if ((wf >> 26) == 0x0Du && ((wf >> 21) & 31u) == 0u && (wf & 0xFFFFu) == 0xFFFFu) {
                    size_t mLimit = std::min(wordCount, k + 8);
                    for (size_t m = k + 1; m < mLimit; ++m) {
                        uint32_t wn = wordAt(m);
                        if ((wn >> 26) == 0x09u && ((wn >> 21) & 31u) == 0u) {
                            int32_t cand = static_cast<int32_t>(static_cast<int16_t>(wn & 0xFFFFu));
                            if (cand >= 0 && cand < 1000) {
                                nullBank = cand;
                                foundNull = true;
                                break;
                            }
                        }
                    }
                    if (foundNull)
                        break;
                }
            }
            if (!foundNull)
                continue;

            uint32_t tableOff = 0;
            if (!VaToFileOffset(segments, tableVa, &tableOff))
                continue;
            if (static_cast<uint64_t>(tableOff) + SCRIPT_BANKS_COUNT * 4 > elfSize)
                continue;

            std::array<int32_t, SCRIPT_BANKS_COUNT> table{};
            for (size_t i = 0; i < SCRIPT_BANKS_COUNT; ++i)
                table[i] = ReadI32(elfData + tableOff + i * 4);

            bool nullSlotsOk = true;
            for (size_t slot : SCRIPT_NULL_SLOTS) {
                if (table[slot] != nullBank) {
                    nullSlotsOk = false;
                    break;
                }
            }
            if (!nullSlotsOk)
                continue;

            if (useBankRange) {
                bool rangeOk = true;
                for (int32_t bank : table) {
                    if (bank < minScriptBank || bank > maxScriptBank) {
                        rangeOk = false;
                        break;
                    }
                }
                if (!rangeOk)
                    continue;
            }
            matches.push_back({table, nullBank});
        }
    }

    if (matches.size() != 1) {
        SetError(error, "expected 1 script bank lookup match in boot ELF, found " + std::to_string(matches.size()));
        return false;
    }
    *scriptBanks = matches[0].table;
    *scriptNullBank = matches[0].nullBank;
    return true;
}

bool FindScannerBankBase(const std::vector<uint16_t> &bankSoundCounts, const std::vector<uint8_t> &bankPackIds,
                         uint8_t scriptPackId, int32_t *scannerBase, const uint8_t *elfData, size_t elfSize,
                         const std::vector<ElfSegment> *segments, std::string *error)
{
    if (bankSoundCounts.size() != bankPackIds.size()) {
        SetError(error, "bank sound count and pack ID vector sizes do not match");
        return false;
    }
    const size_t sigLen = SCANNER_BANK_SOUND_COUNTS.size();
    std::vector<int32_t> candidates;
    for (size_t bankId = 0; bankId + sigLen <= bankSoundCounts.size(); ++bankId) {
        bool match = true;
        for (size_t k = 0; k < sigLen; ++k) {
            if (bankPackIds[bankId + k] != scriptPackId || bankSoundCounts[bankId + k] != SCANNER_BANK_SOUND_COUNTS[k]) {
                match = false;
                break;
            }
        }
        if (match)
            candidates.push_back(static_cast<int32_t>(bankId));
    }

    if (candidates.size() != 1) {
        SetError(error, "expected 1 scanner bank sequence in SCRIPT pack, found " + std::to_string(candidates.size()));
        return false;
    }
    int32_t base = candidates[0];

    if (elfData && elfSize > 0 && segments) {
        bool confirmed = false;
        const uint32_t neededMask = (1u << sigLen) - 1u;
        for (const auto &seg : *segments) {
            size_t wordCount = seg.fileSize / 4;
            const uint8_t *segBase = elfData + seg.fileOffset;
            for (size_t idx = 0; idx < wordCount; ++idx) {
                uint32_t word = ReadU32(segBase + idx * 4);
                uint32_t op = word >> 26;
                if ((op == 0x09u || op == 0x0Du) && static_cast<int32_t>(word & 0xFFFFu) == base) {
                    size_t start = (idx > 40) ? (idx - 40) : 0;
                    size_t end = std::min(wordCount, idx + 80);
                    uint32_t seenMask = 0;
                    for (size_t j = start; j < end; ++j) {
                        uint32_t wj = ReadU32(segBase + j * 4);
                        uint32_t opj = wj >> 26;
                        if (opj == 0x09u || opj == 0x0Du) {
                            int32_t imm = static_cast<int32_t>(wj & 0xFFFFu);
                            if (imm >= base && imm < base + static_cast<int32_t>(sigLen))
                                seenMask |= (1u << (imm - base));
                        }
                    }
                    if (seenMask == neededMask) {
                        confirmed = true;
                        break;
                    }
                }
            }
            if (confirmed)
                break;
        }
        if (!confirmed) {
            SetError(error, "boot ELF did not confirm scanner bank base " + std::to_string(base));
            return false;
        }
    }

    *scannerBase = base;
    return true;
}

bool ScanSpeechTables(const uint8_t *elfData, size_t elfSize, SpeechTables *out, std::string *error)
{
    uint8_t ctxSig[CTX_COLUMNS * 2];
    const int16_t sigVals[CTX_COLUMNS] = {0, -1, -1, -1, -1, -1, 7000, 0};
    for (size_t i = 0; i < CTX_COLUMNS; ++i)
        WriteI16(ctxSig + i * 2, sigVals[i]);

    size_t ctxOff = 0;
    if (!FindUniquePattern(elfData, elfSize, ctxSig, sizeof(ctxSig), "gSpeechContextLookup", &ctxOff, error))
        return false;

    std::vector<SpeechContextRow> ctxRows;
    size_t pos = ctxOff;
    bool sentinelFound = false;
    while (pos + CTX_COLUMNS * 2 <= elfSize) {
        SpeechContextRow row{};
        for (size_t c = 0; c < CTX_COLUMNS; ++c)
            row[c] = ReadI16(elfData + pos + c * 2);
        pos += CTX_COLUMNS * 2;
        if (row[0] == -1) {
            sentinelFound = true;
            break;
        }
        if (row[0] < 0 || row[0] > CONTEXT_GLOBAL_END || row[6] < 0 || (row[7] != 0 && row[7] != 1)) {
            SetError(error, "corrupt gSpeechContextLookup row encountered");
            return false;
        }
        ctxRows.push_back(row);
        if (ctxRows.size() > PS2A_CTX_MAX_ROWS) {
            SetError(error, "gSpeechContextLookup exceeded maximum expected row count");
            return false;
        }
    }
    if (!sentinelFound || ctxRows.empty()) {
        SetError(error, "gSpeechContextLookup terminator sentinel was not found");
        return false;
    }

    int16_t maxPly = -1;
    int16_t maxGfd = -1;
    for (const auto &r : ctxRows) {
        if (r[3] > maxPly)
            maxPly = r[3];
        if (r[5] > maxGfd)
            maxGfd = r[5];
    }
    if (maxPly < 0 || maxGfd < 0) {
        SetError(error, "gSpeechContextLookup contains no player or girlfriend context indices");
        return false;
    }
    uint16_t plyRows = static_cast<uint16_t>(maxPly + 1);
    uint16_t gfdRows = static_cast<uint16_t>(maxGfd + 1);
    if (plyRows > PS2A_PLY_MAX_ROWS) {
        SetError(error, "gPlySpeechLookup row count " + std::to_string(plyRows) + " exceeds maximum " +
                            std::to_string(PS2A_PLY_MAX_ROWS));
        return false;
    }
    if (gfdRows > PS2A_GFD_MAX_ROWS) {
        SetError(error, "gGfdSpeechLookup row count " + std::to_string(gfdRows) + " exceeds maximum " +
                            std::to_string(PS2A_GFD_MAX_ROWS));
        return false;
    }

    std::vector<uint8_t> genV2b(GEN_SPEECH_VOICES * 2);
    for (size_t i = 0; i < GEN_SPEECH_VOICES; ++i)
        WriteI16(genV2b.data() + i * 2, static_cast<int16_t>(GEN_VOICE_BANK_START + i));
    size_t genOff = 0;
    if (!FindAligned16TableOffset(elfData, elfSize, genV2b.data(), genV2b.size(), "gGenSpeechVoiceToBankLookup",
                                  &genOff, error)) {
        return false;
    }
    const size_t genSize = GEN_SPEECH_ROWS * GEN_SPEECH_VOICES * 2;
    if (genOff > elfSize || genSize > elfSize - genOff) {
        SetError(error, "gGenSpeechLookup extends past end of ELF");
        return false;
    }

    std::vector<uint8_t> plyV2b(PLY_SPEECH_VOICES * 2);
    for (size_t i = 0; i < PLY_SPEECH_VOICES; ++i)
        WriteI16(plyV2b.data() + i * 2, static_cast<int16_t>(PLY_VOICE_BANK_START + i));
    size_t plyOff = 0;
    if (!FindAligned16TableOffset(elfData, elfSize, plyV2b.data(), plyV2b.size(), "gPlySpeechVoiceToBankLookup",
                                  &plyOff, error)) {
        return false;
    }
    const size_t plyCount = static_cast<size_t>(plyRows) * PLY_SPEECH_VOICES * 2;
    if (plyOff > elfSize || plyCount > (elfSize - plyOff) / 2u) {
        SetError(error, "gPlySpeechLookup extends past end of ELF");
        return false;
    }

    std::vector<uint8_t> gfdV2b(GFD_SPEECH_VOICES * 2);
    for (size_t i = 0; i < GFD_SPEECH_VOICES; ++i)
        WriteI16(gfdV2b.data() + i * 2, static_cast<int16_t>(GFD_VOICE_BANK_START + i));
    size_t gfdOff = 0;
    if (!FindAligned16TableOffset(elfData, elfSize, gfdV2b.data(), gfdV2b.size(), "gGfdSpeechVoiceToBankLookup",
                                  &gfdOff, error)) {
        return false;
    }
    const size_t gfdCount = static_cast<size_t>(gfdRows) * GFD_SPEECH_VOICES * 2;
    if (gfdOff > elfSize || gfdCount > (elfSize - gfdOff) / 2u) {
        SetError(error, "gGfdSpeechLookup extends past end of ELF");
        return false;
    }

    out->genSpeechLookup.assign(elfData + genOff, elfData + genOff + genSize);
    out->plyRows = plyRows;
    out->plySpeechLookup.resize(plyCount);
    for (size_t i = 0; i < plyCount; ++i)
        out->plySpeechLookup[i] = ReadI16(elfData + plyOff + i * 2);
    out->gfdRows = gfdRows;
    out->gfdSpeechLookup.resize(gfdCount);
    for (size_t i = 0; i < gfdCount; ++i)
        out->gfdSpeechLookup[i] = ReadI16(elfData + gfdOff + i * 2);
    out->ctxRows = static_cast<uint16_t>(ctxRows.size());
    out->speechContextLookup = std::move(ctxRows);
    return true;
}

bool ValidateSpeechBounds(const SpeechTables &tables, const std::vector<uint16_t> &bankSoundCounts, std::string *error)
{
    return ValidateSpeechTableStructure(tables.plyRows, tables.gfdRows, tables.ctxRows, tables.genSpeechLookup,
                                        tables.plySpeechLookup, tables.gfdSpeechLookup, tables.speechContextLookup,
                                        nullptr, &bankSoundCounts, error);
}

bool DeriveRemovedContextIds(const std::vector<SpeechContextRow> &pcCtxRows,
                             const std::vector<SpeechContextRow> &ps2CtxRows, std::vector<int16_t> *removedIds,
                             const std::vector<int16_t> *candidateRemovedIds, std::string *error)
{
    if (ps2CtxRows.size() > pcCtxRows.size()) {
        SetError(error, "PS2 speech context table (" + std::to_string(ps2CtxRows.size()) +
                            " rows) is larger than PC (" + std::to_string(pcCtxRows.size()) + ")");
        return false;
    }

    std::set<int16_t> pcGids;
    for (const auto &pcRow : pcCtxRows) {
        if (!pcGids.insert(pcRow[0]).second) {
            SetError(error, "PC speech context table contains duplicate global context ID " +
                                std::to_string(pcRow[0]));
            return false;
        }
    }
    std::map<int16_t, SpeechContextRow> ps2ByGid;
    for (const auto &row : ps2CtxRows) {
        if (!ps2ByGid.emplace(row[0], row).second) {
            SetError(error, "PS2 speech context table contains duplicate global context ID " +
                                std::to_string(row[0]));
            return false;
        }
    }

    size_t delta = pcCtxRows.size() - ps2CtxRows.size();
    if (delta == 0) {
        const std::vector<int16_t> empty;
        if (!ValidateRemovedAlignment(pcCtxRows, pcGids, ps2ByGid, empty, 0)) {
            SetError(error, "PC and PS2 speech context tables are structurally misaligned");
            return false;
        }
        removedIds->clear();
        return true;
    }
    if (delta > PS2A_MAX_REMOVED_CTX) {
        SetError(error, "too many removed speech contexts (" + std::to_string(delta) + " > " +
                            std::to_string(PS2A_MAX_REMOVED_CTX) + ")");
        return false;
    }

    if (candidateRemovedIds && candidateRemovedIds->size() == delta) {
        std::vector<int16_t> removed = *candidateRemovedIds;
        std::sort(removed.begin(), removed.end());
        if (ValidateRemovedAlignment(pcCtxRows, pcGids, ps2ByGid, removed, delta)) {
            *removedIds = std::move(removed);
            return true;
        }
    }

    // Fallback structural alignment when explicit candidate IDs are not supplied.
    std::vector<ContextSignature> pcSig;
    pcSig.reserve(pcCtxRows.size());
    for (const auto &r : pcCtxRows)
        pcSig.push_back({r[1], r[2], r[4], r[3] >= 0, r[5] >= 0});

    std::vector<ContextSignature> ps2Sig;
    ps2Sig.reserve(ps2CtxRows.size());
    for (const auto &r : ps2CtxRows)
        ps2Sig.push_back({r[1], r[2], r[4], r[3] >= 0, r[5] >= 0});

    std::vector<MatchBlock> rawBlocks;
    CollectMatchingBlocks(pcSig, ps2Sig, 0, pcSig.size(), 0, ps2Sig.size(), rawBlocks);
    std::sort(rawBlocks.begin(), rawBlocks.end(), [](const MatchBlock &x, const MatchBlock &y) {
        return (x.a != y.a) ? (x.a < y.a) : (x.b < y.b);
    });

    // Collapse adjacent matching blocks exactly like Python SequenceMatcher.get_matching_blocks.
    std::vector<MatchBlock> blocks;
    for (const auto &blk : rawBlocks) {
        if (!blocks.empty() && blocks.back().a + blocks.back().size == blk.a &&
            blocks.back().b + blocks.back().size == blk.b) {
            blocks.back().size += blk.size;
        } else {
            blocks.push_back(blk);
        }
    }
    blocks.push_back({pcSig.size(), ps2Sig.size(), 0});

    std::vector<int16_t> removed;
    size_t i = 0;
    size_t j = 0;
    for (const auto &blk : blocks) {
        size_t ai = blk.a;
        size_t bj = blk.b;
        if (i < ai && j == bj) {
            for (size_t k = i; k < ai; ++k)
                removed.push_back(pcCtxRows[k][0]);
        } else if (i < ai && j < bj && (ai - i) > (bj - j)) {
            size_t extra = (ai - i) - (bj - j);
            for (size_t k = ai - extra; k < ai; ++k)
                removed.push_back(pcCtxRows[k][0]);
        }
        i = ai + blk.size;
        j = bj + blk.size;
    }

    std::sort(removed.begin(), removed.end());
    if (removed.size() != delta) {
        SetError(error, "failed to align removed speech context IDs: expected " + std::to_string(delta) + ", got " +
                            std::to_string(removed.size()));
        return false;
    }
    if (!ValidateRemovedAlignment(pcCtxRows, pcGids, ps2ByGid, removed, delta)) {
        SetError(error, "fallback speech context alignment failed structural validation");
        return false;
    }
    *removedIds = std::move(removed);
    return true;
}

bool ScanCutsceneTable(const uint8_t *elfData, size_t elfSize, const std::vector<ElfSegment> &segments,
                       const uint8_t *overlayData, size_t overlaySize, uint32_t numTracks,
                       std::vector<CutsceneEntry> *entries, std::string *error)
{
    const uint8_t anchor[8] = {'B', 'C', 'E', 'S', 'A', 'R', '2', '\0'};
    size_t strOff = 0;
    if (!FindUniquePattern(elfData, elfSize, anchor, sizeof(anchor), "BCESAR2 cutscene anchor string", &strOff, error))
        return false;

    uint32_t strVa = 0;
    if (!FileOffsetToVa(segments, static_cast<uint32_t>(strOff), &strVa, error))
        return false;

    uint8_t vaBytes[4];
    WriteU32(vaBytes, strVa);
    size_t tableOff = 0;
    if (!FindUniquePattern(overlayData, overlaySize, vaBytes, sizeof(vaBytes), "CUTSCENE overlay musicNameIdAssoc",
                           &tableOff, error)) {
        return false;
    }

    entries->clear();
    size_t pos = tableOff;
    bool sentinelFound = false;
    while (pos + 8 <= overlaySize) {
        uint32_t ptrVa = ReadU32(overlayData + pos);
        uint32_t trackId = ReadU32(overlayData + pos + 4);
        pos += 8;
        if (ptrVa == 0 && trackId == 0) {
            sentinelFound = true;
            break;
        }
        uint32_t nameOff = 0;
        if (!VaToFileOffset(segments, ptrVa, &nameOff)) {
            SetError(error, "cutscene entry string pointer falls outside ELF segments");
            return false;
        }
        size_t maxEnd = std::min(elfSize, static_cast<size_t>(nameOff) + 64);
        size_t nul = nameOff;
        while (nul < maxEnd && elfData[nul] != 0)
            ++nul;
        if (nul == maxEnd) {
            SetError(error, "unterminated cutscene name in ELF");
            return false;
        }
        if (numTracks > 0 && trackId >= numTracks) {
            SetError(error, "cutscene track id " + std::to_string(trackId) + " >= total tracks " +
                                std::to_string(numTracks));
            return false;
        }
        entries->push_back({std::string(reinterpret_cast<const char *>(elfData + nameOff), nul - nameOff), trackId});
    }

    if (!sentinelFound) {
        SetError(error, "cutscene track table lacks (0, 0) terminator sentinel");
        return false;
    }
    if (entries->empty()) {
        SetError(error, "no cutscene track entries extracted from CUTSCENE overlay");
        return false;
    }
    return true;
}

bool BuildCutscenePermutation(const std::vector<CutsceneEntry> &ps2Entries,
                              const std::map<std::string, uint32_t> &pcCutsceneMap,
                              std::map<uint32_t, uint32_t> *permutation, std::string *error)
{
    std::map<uint32_t, uint32_t> fullMap;
    for (const auto &entry : ps2Entries) {
        std::string key = ToLowerAscii(entry.name);
        auto it = pcCutsceneMap.find(key);
        if (it == pcCutsceneMap.end()) {
            SetError(error, "PS2 cutscene name '" + entry.name + "' absent from PC cutscene map");
            return false;
        }
        uint32_t pcId = it->second;
        auto existing = fullMap.find(pcId);
        if (existing != fullMap.end() && existing->second != entry.trackId) {
            SetError(error, "conflicting PS2 cutscene track IDs for PC track " + std::to_string(pcId));
            return false;
        }
        fullMap[pcId] = entry.trackId;
    }

    std::map<uint32_t, uint32_t> perm;
    std::set<uint32_t> keys;
    std::set<uint32_t> values;
    for (const auto &kv : fullMap) {
        if (kv.first != kv.second) {
            perm[kv.first] = kv.second;
            keys.insert(kv.first);
            values.insert(kv.second);
        }
    }
    if (keys != values) {
        SetError(error, "cutscene track remapping is not a closed permutation");
        return false;
    }
    *permutation = std::move(perm);
    return true;
}

bool SerializePs2AudioDat(const Ps2AudioConfig &config, std::vector<uint8_t> *out, std::string *error)
{
    if (!out) {
        SetError(error, "output buffer is null");
        return false;
    }
    if ((config.flags & ~PS2A_VALID_FLAGS) != 0) {
        SetError(error, "PS2AUDIO.DAT contains unknown flag bits");
        return false;
    }
    if (config.scriptNullBank < 0 || config.scriptNullBank > PS2A_MAX_BANK_ID ||
        config.scannerBankBase < 0 ||
        config.scannerBankBase > PS2A_MAX_BANK_ID - PS2A_SCANNER_BANK_SPAN) {
        SetError(error, "PS2AUDIO.DAT bank base indices are out of valid range");
        return false;
    }
    for (int32_t bank : config.scriptBanksLookup) {
        if (bank < -1 || bank > PS2A_MAX_BANK_ID) {
            SetError(error, "PS2AUDIO.DAT scriptBanksLookup contains invalid bank index");
            return false;
        }
    }
    if (config.removedCtxIds.size() > PS2A_MAX_REMOVED_CTX) {
        SetError(error, "removedCtxIds exceeds max " + std::to_string(PS2A_MAX_REMOVED_CTX));
        return false;
    }
    if (config.plyRows > PS2A_PLY_MAX_ROWS || config.gfdRows > PS2A_GFD_MAX_ROWS ||
        config.ctxRows > PS2A_CTX_MAX_ROWS) {
        SetError(error, "PS2AUDIO.DAT speech table row count exceeds format capacity");
        return false;
    }
    const uint32_t expandedRows =
        static_cast<uint32_t>(config.ctxRows) + static_cast<uint32_t>(config.removedCtxIds.size());
    if (expandedRows > PS2A_CTX_MAX_ROWS) {
        SetError(error, "PS2AUDIO.DAT expanded speech context rows exceed format capacity");
        return false;
    }
    const size_t expectedGen = GEN_SPEECH_ROWS * GEN_SPEECH_VOICES * 2;
    if (config.genSpeechLookup.size() != expectedGen) {
        SetError(error, "genSpeechLookup must be " + std::to_string(expectedGen) + " bytes");
        return false;
    }
    if (config.plySpeechLookup.size() != static_cast<size_t>(config.plyRows) * PLY_SPEECH_VOICES * 2) {
        SetError(error, "plySpeechLookup length does not match plyRows");
        return false;
    }
    if (config.gfdSpeechLookup.size() != static_cast<size_t>(config.gfdRows) * GFD_SPEECH_VOICES * 2) {
        SetError(error, "gfdSpeechLookup length does not match gfdRows");
        return false;
    }
    if (config.speechContextLookup.size() != config.ctxRows) {
        SetError(error, "speechContextLookup length does not match ctxRows");
        return false;
    }

    const std::vector<int16_t> &removedSorted = config.removedCtxIds;
    for (size_t i = 0; i < removedSorted.size(); ++i) {
        if (removedSorted[i] < 0 || static_cast<uint32_t>(removedSorted[i]) >= expandedRows) {
            SetError(error, "PS2AUDIO.DAT removed context id out of bounds");
            return false;
        }
        if (i > 0 && removedSorted[i] <= removedSorted[i - 1]) {
            SetError(error, "PS2AUDIO.DAT removedCtxIds must be strictly sorted and unique");
            return false;
        }
    }
    if (!ValidateSpeechTableStructure(config.plyRows, config.gfdRows, config.ctxRows, config.genSpeechLookup,
                                      config.plySpeechLookup, config.gfdSpeechLookup, config.speechContextLookup,
                                      &removedSorted, nullptr, error)) {
        return false;
    }

    const size_t totalBytes = PS2A_HEADER_BYTES + PS2A_MAX_REMOVED_CTX * 2 + SCRIPT_BANKS_COUNT * 4 + expectedGen +
                              config.plySpeechLookup.size() * 2 + config.gfdSpeechLookup.size() * 2 +
                              config.speechContextLookup.size() * CTX_COLUMNS * 2;
    out->clear();
    out->reserve(totalBytes);

    out->insert(out->end(), PS2A_MAGIC, PS2A_MAGIC + 4);
    AppendU32(*out, PS2A_VERSION);
    AppendU32(*out, config.flags);
    AppendI32(*out, config.scriptNullBank);
    AppendI32(*out, config.scannerBankBase);
    AppendU32(*out, static_cast<uint32_t>(removedSorted.size()));
    AppendU16(*out, config.plyRows);
    AppendU16(*out, config.gfdRows);
    AppendU16(*out, config.ctxRows);
    AppendU16(*out, 0);

    for (size_t i = 0; i < PS2A_MAX_REMOVED_CTX; ++i)
        AppendI16(*out, (i < removedSorted.size()) ? removedSorted[i] : static_cast<int16_t>(-1));
    for (int32_t bank : config.scriptBanksLookup)
        AppendI32(*out, bank);
    out->insert(out->end(), config.genSpeechLookup.begin(), config.genSpeechLookup.end());
    for (int16_t v : config.plySpeechLookup)
        AppendI16(*out, v);
    for (int16_t v : config.gfdSpeechLookup)
        AppendI16(*out, v);
    for (const auto &row : config.speechContextLookup) {
        for (int16_t v : row)
            AppendI16(*out, v);
    }
    return true;
}

bool ParsePs2AudioDat(const uint8_t *data, size_t size, Ps2AudioConfig *out, std::string *error)
{
    if (!data || !out) {
        SetError(error, "null buffer passed to ParsePs2AudioDat");
        return false;
    }
    if (size < PS2A_HEADER_BYTES) {
        SetError(error, "PS2AUDIO.DAT is shorter than its 32-byte header");
        return false;
    }
    if (std::memcmp(data, PS2A_MAGIC, 4) != 0) {
        SetError(error, "unexpected PS2AUDIO.DAT magic");
        return false;
    }
    uint32_t version = ReadU32(data + 4);
    uint32_t flags = ReadU32(data + 8);
    int32_t scriptNullBank = ReadI32(data + 12);
    int32_t scannerBankBase = ReadI32(data + 16);
    uint32_t removedCtxCount = ReadU32(data + 20);
    uint16_t plyRows = ReadU16(data + 24);
    uint16_t gfdRows = ReadU16(data + 26);
    uint16_t ctxRows = ReadU16(data + 28);
    uint16_t reserved = ReadU16(data + 30);

    if (version != PS2A_VERSION) {
        SetError(error, "unsupported PS2AUDIO.DAT version " + std::to_string(version));
        return false;
    }
    if (reserved != 0) {
        SetError(error, "non-zero reserved field " + std::to_string(reserved) + " in PS2AUDIO.DAT");
        return false;
    }
    if ((flags & ~PS2A_VALID_FLAGS) != 0) {
        SetError(error, "PS2AUDIO.DAT contains unknown flag bits");
        return false;
    }
    if (scriptNullBank < 0 || scriptNullBank > PS2A_MAX_BANK_ID || scannerBankBase < 0 ||
        scannerBankBase > PS2A_MAX_BANK_ID - PS2A_SCANNER_BANK_SPAN) {
        SetError(error, "PS2AUDIO.DAT bank base indices are out of valid range");
        return false;
    }
    if (removedCtxCount > PS2A_MAX_REMOVED_CTX) {
        SetError(error, "invalid removed_ctx_count " + std::to_string(removedCtxCount));
        return false;
    }
    if (plyRows > PS2A_PLY_MAX_ROWS || gfdRows > PS2A_GFD_MAX_ROWS || ctxRows > PS2A_CTX_MAX_ROWS) {
        SetError(error, "PS2AUDIO.DAT speech table row count exceeds format capacity");
        return false;
    }
    const uint32_t expandedRows = static_cast<uint32_t>(ctxRows) + removedCtxCount;
    if (expandedRows > PS2A_CTX_MAX_ROWS) {
        SetError(error, "PS2AUDIO.DAT expanded speech context rows exceed format capacity");
        return false;
    }

    const uint64_t genLen = static_cast<uint64_t>(GEN_SPEECH_ROWS) * GEN_SPEECH_VOICES * 2u;
    const uint64_t plyLen = static_cast<uint64_t>(plyRows) * PLY_SPEECH_VOICES * 2u * 2u;
    const uint64_t gfdLen = static_cast<uint64_t>(gfdRows) * GFD_SPEECH_VOICES * 2u * 2u;
    const uint64_t ctxLen = static_cast<uint64_t>(ctxRows) * CTX_COLUMNS * 2u;
    const uint64_t expectedTotal = PS2A_HEADER_BYTES + PS2A_MAX_REMOVED_CTX * 2u + SCRIPT_BANKS_COUNT * 4u +
                                   genLen + plyLen + gfdLen + ctxLen;
    if (static_cast<uint64_t>(size) != expectedTotal) {
        SetError(error, "PS2AUDIO.DAT length " + std::to_string(size) + " != expected " + std::to_string(expectedTotal));
        return false;
    }

    size_t pos = PS2A_HEADER_BYTES;
    std::vector<int16_t> removedIds;
    removedIds.reserve(removedCtxCount);
    for (size_t i = 0; i < PS2A_MAX_REMOVED_CTX; ++i) {
        int16_t v = ReadI16(data + pos + i * 2);
        if (i < removedCtxCount) {
            if (v < 0 || static_cast<uint32_t>(v) >= expandedRows ||
                (!removedIds.empty() && v <= removedIds.back())) {
                SetError(error, "PS2AUDIO.DAT removed_ctx_ids contains invalid or unsorted entry");
                return false;
            }
            removedIds.push_back(v);
        } else if (v != -1) {
            SetError(error, "PS2AUDIO.DAT removed_ctx_ids tail padding is not -1");
            return false;
        }
    }
    pos += PS2A_MAX_REMOVED_CTX * 2;

    std::array<int32_t, SCRIPT_BANKS_COUNT> scriptBanks{};
    for (size_t i = 0; i < SCRIPT_BANKS_COUNT; ++i) {
        scriptBanks[i] = ReadI32(data + pos + i * 4);
        if (scriptBanks[i] < -1 || scriptBanks[i] > PS2A_MAX_BANK_ID) {
            SetError(error, "PS2AUDIO.DAT scriptBanksLookup contains invalid bank index");
            return false;
        }
    }
    pos += SCRIPT_BANKS_COUNT * 4;

    Ps2AudioConfig parsed;
    parsed.flags = flags;
    parsed.scriptNullBank = scriptNullBank;
    parsed.scannerBankBase = scannerBankBase;
    parsed.removedCtxIds = std::move(removedIds);
    parsed.scriptBanksLookup = scriptBanks;
    parsed.genSpeechLookup.assign(data + pos, data + pos + static_cast<size_t>(genLen));
    pos += static_cast<size_t>(genLen);

    parsed.plyRows = plyRows;
    parsed.plySpeechLookup.resize(static_cast<size_t>(plyLen) / 2u);
    for (size_t i = 0; i < parsed.plySpeechLookup.size(); ++i)
        parsed.plySpeechLookup[i] = ReadI16(data + pos + i * 2);
    pos += static_cast<size_t>(plyLen);

    parsed.gfdRows = gfdRows;
    parsed.gfdSpeechLookup.resize(static_cast<size_t>(gfdLen) / 2u);
    for (size_t i = 0; i < parsed.gfdSpeechLookup.size(); ++i)
        parsed.gfdSpeechLookup[i] = ReadI16(data + pos + i * 2);
    pos += static_cast<size_t>(gfdLen);

    parsed.ctxRows = ctxRows;
    parsed.speechContextLookup.resize(ctxRows);
    for (size_t r = 0; r < ctxRows; ++r) {
        for (size_t c = 0; c < CTX_COLUMNS; ++c)
            parsed.speechContextLookup[r][c] = ReadI16(data + pos + (r * CTX_COLUMNS + c) * 2);
    }

    if (!ValidateSpeechTableStructure(parsed.plyRows, parsed.gfdRows, parsed.ctxRows, parsed.genSpeechLookup,
                                      parsed.plySpeechLookup, parsed.gfdSpeechLookup, parsed.speechContextLookup,
                                      &parsed.removedCtxIds, nullptr, error)) {
        return false;
    }

    *out = std::move(parsed);
    return true;
}

bool ConvertBankSlotData(const uint8_t *ps2Data, size_t ps2Size, const std::map<uint32_t, uint32_t> &minSlotSizes,
                         std::vector<uint8_t> *out, std::string *error)
{
    if (!ps2Data || !out) {
        SetError(error, "null buffer passed to ConvertBankSlotData");
        return false;
    }
    if (ps2Size < 2) {
        SetError(error, "BANKSLOT.DAT is truncated");
        return false;
    }
    uint16_t numSlots = ReadU16(ps2Data);
    size_t expectedLen = 2 + static_cast<size_t>(numSlots) * BANK_SLOT_BYTES;
    if (ps2Size != expectedLen) {
        SetError(error, "BANKSLOT.DAT size " + std::to_string(ps2Size) + " != expected " +
                            std::to_string(expectedLen) + " for " + std::to_string(numSlots) + " slots");
        return false;
    }
    if (numSlots < 2) {
        SetError(error, "BANKSLOT.DAT must have at least 2 slots, found " + std::to_string(numSlots));
        return false;
    }

    const uint16_t outSlots = static_cast<uint16_t>(numSlots - 1);
    if (outSlots > BANK_MAX_SLOTS) {
        SetError(error, "BANKSLOT.DAT output slot count " + std::to_string(outSlots) + " exceeds engine limit " +
                            std::to_string(BANK_MAX_SLOTS));
        return false;
    }
    out->resize(2 + static_cast<size_t>(outSlots) * BANK_SLOT_BYTES);
    WriteU16(out->data(), outSlots);

    uint32_t sramAddr = 0;
    for (uint32_t pcSlotIdx = 0; pcSlotIdx < outSlots; ++pcSlotIdx) {
        const uint8_t *src = ps2Data + 2 + static_cast<size_t>(pcSlotIdx + 1) * BANK_SLOT_BYTES;
        uint8_t *dst = out->data() + 2 + static_cast<size_t>(pcSlotIdx) * BANK_SLOT_BYTES;
        std::memcpy(dst, src, BANK_SLOT_BYTES);

        uint32_t numBytes = ReadU32(dst + 4);
        auto it = minSlotSizes.find(pcSlotIdx);
        if (it != minSlotSizes.end() && it->second > numBytes)
            numBytes = it->second;

        if (numBytes > std::numeric_limits<uint32_t>::max() - sramAddr) {
            out->clear();
            SetError(error, "BANKSLOT.DAT total slot size overflows 32-bit SRAM address range");
            return false;
        }
        WriteU32(dst + 0, sramAddr);
        WriteU32(dst + 4, numBytes);
        sramAddr += numBytes;
    }
    return true;
}

bool ConvertEventVolData(const uint8_t *ps2Data, size_t ps2Size, std::vector<uint8_t> *out, std::string *error)
{
    if (!ps2Data || !out) {
        SetError(error, "null buffer passed to ConvertEventVolData");
        return false;
    }
    if (ps2Size < EVENT_VOL_SIZE) {
        SetError(error, "EVENTVOL.DAT size " + std::to_string(ps2Size) + " < required " +
                            std::to_string(EVENT_VOL_SIZE));
        return false;
    }
    out->assign(ps2Data, ps2Data + EVENT_VOL_SIZE);
    return true;
}

bool ParsePackNames(const uint8_t *rawData, size_t rawSize, size_t entrySize, std::vector<std::string> *names,
                    std::string *error)
{
    if (!rawData || !names) {
        SetError(error, "null buffer passed to ParsePackNames");
        return false;
    }
    if (entrySize < 9 || rawSize == 0 || (rawSize % entrySize) != 0) {
        SetError(error, "pack table size " + std::to_string(rawSize) + " is not a multiple of " +
                            std::to_string(entrySize));
        return false;
    }
    names->clear();
    names->reserve(rawSize / entrySize);
    std::set<std::string> seenUpper;
    for (size_t off = 0; off < rawSize; off += entrySize) {
        size_t len = 0;
        while (len < 9 && rawData[off + len] != 0)
            ++len;
        std::string rawName =
            ToUpperAscii(TrimAscii(std::string(reinterpret_cast<const char *>(rawData + off), len)));
        if (EndsWith(rawName, "01.PAK"))
            rawName.resize(rawName.size() - 6);
        else if (EndsWith(rawName, ".PAK"))
            rawName.resize(rawName.size() - 4);
        if (rawName.empty() || rawName.size() > 8) {
            SetError(error, "invalid pack name '" + rawName + "' at offset " + std::to_string(off));
            return false;
        }
        for (unsigned char c : rawName) {
            if (!IsSafePackNameChar(c)) {
                SetError(error, "invalid pack name '" + rawName + "' at offset " + std::to_string(off));
                return false;
            }
        }
        if (!seenUpper.insert(rawName).second) {
            SetError(error, "duplicate pack name '" + rawName + "' at offset " + std::to_string(off));
            return false;
        }
        names->push_back(std::move(rawName));
    }
    return true;
}

bool SerializePakFilesDat(const std::vector<std::string> &packNames, std::vector<uint8_t> *out, std::string *error)
{
    out->assign(packNames.size() * PAK_FILE_ENTRY_BYTES, 0);
    for (size_t i = 0; i < packNames.size(); ++i) {
        if (packNames[i].size() > 8) {
            SetError(error, "SFX pack name '" + packNames[i] + "' exceeds 8 characters");
            return false;
        }
        std::memcpy(out->data() + i * PAK_FILE_ENTRY_BYTES, packNames[i].data(), packNames[i].size());
    }
    return true;
}

bool SerializeStrmPaksDat(const std::vector<std::string> &packNames, std::vector<uint8_t> *out, std::string *error)
{
    out->assign(packNames.size() * STRM_PAK_ENTRY_BYTES, 0);
    for (size_t i = 0; i < packNames.size(); ++i) {
        if (packNames[i].size() > 8) {
            SetError(error, "stream pack name '" + packNames[i] + "' exceeds 8 characters");
            return false;
        }
        std::memcpy(out->data() + i * STRM_PAK_ENTRY_BYTES, packNames[i].data(), packNames[i].size());
    }
    return true;
}

bool ParseLookupTable(const uint8_t *rawData, size_t rawSize, const char *label, std::vector<LookupEntry> *entries,
                      std::string *error)
{
    if (!rawData || !entries) {
        SetError(error, "null buffer passed to ParseLookupTable");
        return false;
    }
    if (rawSize == 0 || (rawSize % LOOKUP_ENTRY_BYTES) != 0) {
        SetError(error, std::string(label) + " size " + std::to_string(rawSize) + " is not a multiple of 12");
        return false;
    }
    size_t count = rawSize / LOOKUP_ENTRY_BYTES;
    entries->clear();
    entries->reserve(count);
    for (size_t i = 0; i < count; ++i) {
        const uint8_t *p = rawData + i * LOOKUP_ENTRY_BYTES;
        entries->push_back({p[0], ReadU32(p + 4), ReadU32(p + 8)});
    }
    return true;
}

std::vector<uint8_t> SerializeLookupTable(const std::vector<LookupEntry> &entries)
{
    std::vector<uint8_t> out(entries.size() * LOOKUP_ENTRY_BYTES, 0);
    for (size_t i = 0; i < entries.size(); ++i) {
        uint8_t *p = out.data() + i * LOOKUP_ENTRY_BYTES;
        p[0] = entries[i].packFile;
        WriteU32(p + 4, entries[i].fileOffset);
        WriteU32(p + 8, entries[i].numBytes);
    }
    return out;
}

bool ReindexSfxBank(const uint8_t *bankHeader, size_t headerSize, const uint8_t *bankPayload, size_t payloadSize,
                    const std::vector<int> &indexMap, int expectedPs2Sounds, std::vector<uint8_t> *outHeader,
                    std::vector<uint8_t> *outPayload, std::string *error)
{
    if (!bankHeader || (payloadSize > 0 && !bankPayload) || !outHeader || !outPayload) {
        SetError(error, "null buffer passed to ReindexSfxBank");
        return false;
    }
    if (headerSize != BANK_HEADER_BYTES) {
        SetError(error, "bank header size " + std::to_string(headerSize) + " != " + std::to_string(BANK_HEADER_BYTES));
        return false;
    }
    uint16_t numSounds = ReadU16(bankHeader);
    if (expectedPs2Sounds >= 0 && numSounds != static_cast<uint16_t>(expectedPs2Sounds)) {
        SetError(error, "expected " + std::to_string(expectedPs2Sounds) + " PS2 sounds in bank, found " +
                            std::to_string(numSounds));
        return false;
    }
    if (numSounds > BANK_HEADER_SOUNDS) {
        SetError(error, "bank sound count " + std::to_string(numSounds) + " exceeds " +
                            std::to_string(BANK_HEADER_SOUNDS));
        return false;
    }
    if (indexMap.size() > BANK_HEADER_SOUNDS) {
        SetError(error, "target bank sound count " + std::to_string(indexMap.size()) + " exceeds " +
                            std::to_string(BANK_HEADER_SOUNDS));
        return false;
    }

    struct RawSound {
        int32_t startOff;
        int32_t endOff;
        int32_t loopOff;
        uint16_t freq;
        int16_t headroom;
    };
    std::vector<RawSound> ps2Sounds(numSounds);
    for (uint16_t idx = 0; idx < numSounds; ++idx) {
        const uint8_t *entry = bankHeader + 4 + idx * BANK_SOUND_ENTRY_BYTES;
        ps2Sounds[idx].startOff = ReadI32(entry + 0);
        ps2Sounds[idx].loopOff = ReadI32(entry + 4);
        ps2Sounds[idx].freq = ReadU16(entry + 8);
        ps2Sounds[idx].headroom = ReadI16(entry + 10);
    }
    if (payloadSize > static_cast<size_t>(std::numeric_limits<int32_t>::max())) {
        SetError(error, "bank payload size exceeds signed 32-bit offset range");
        return false;
    }
    for (uint16_t idx = 0; idx < numSounds; ++idx) {
        int32_t endOff =
            (idx + 1 < numSounds) ? ps2Sounds[idx + 1].startOff : static_cast<int32_t>(payloadSize);
        if (ps2Sounds[idx].startOff < 0 || endOff < ps2Sounds[idx].startOff ||
            static_cast<size_t>(endOff) > payloadSize) {
            SetError(error, "invalid PS2 sound " + std::to_string(idx) + " byte range in payload");
            return false;
        }
        const size_t sndLen = static_cast<size_t>(endOff - ps2Sounds[idx].startOff);
        if ((sndLen % ADPCM_BLOCK_BYTES) != 0) {
            SetError(error, "PS2 sound " + std::to_string(idx) + " length is not 16-byte ADPCM aligned");
            return false;
        }
        if (ps2Sounds[idx].freq == 0) {
            SetError(error, "PS2 sound " + std::to_string(idx) + " has zero sample rate");
            return false;
        }
        const int32_t loopOff = ps2Sounds[idx].loopOff;
        if (loopOff != -1 &&
            (loopOff < 0 || static_cast<size_t>(loopOff) >= sndLen || (loopOff % ADPCM_BLOCK_BYTES) != 0)) {
            SetError(error, "PS2 sound " + std::to_string(idx) + " has invalid loop offset");
            return false;
        }
        ps2Sounds[idx].endOff = endOff;
    }

    outHeader->assign(BANK_HEADER_BYTES, 0);
    WriteU16(outHeader->data() + 0, static_cast<uint16_t>(indexMap.size()));
    WriteU16(outHeader->data() + 2, 0);
    outPayload->clear();

    for (size_t outIdx = 0; outIdx < indexMap.size(); ++outIdx) {
        if (outPayload->size() > static_cast<size_t>(std::numeric_limits<int32_t>::max())) {
            SetError(error, "re-indexed bank payload exceeds signed 32-bit offset range");
            return false;
        }
        int32_t outOff = static_cast<int32_t>(outPayload->size());
        uint8_t *dstEntry = outHeader->data() + 4 + outIdx * BANK_SOUND_ENTRY_BYTES;
        int ps2Idx = indexMap[outIdx];
        if (ps2Idx < 0) {
            if (ADPCM_BLOCK_BYTES >
                static_cast<size_t>(std::numeric_limits<int32_t>::max()) - outPayload->size()) {
                SetError(error, "re-indexed bank payload exceeds signed 32-bit offset range");
                return false;
            }
            outPayload->insert(outPayload->end(), SILENT_ADPCM_BLOCK, SILENT_ADPCM_BLOCK + ADPCM_BLOCK_BYTES);
            WriteI32(dstEntry + 0, outOff);
            WriteI32(dstEntry + 4, -1);
            WriteU16(dstEntry + 8, SILENT_SOUND_FREQ);
            WriteI16(dstEntry + 10, 0);
        } else {
            if (ps2Idx >= static_cast<int>(numSounds)) {
                SetError(error, "re-index map references out-of-range PS2 sound " + std::to_string(ps2Idx));
                return false;
            }
            const auto &snd = ps2Sounds[static_cast<size_t>(ps2Idx)];
            const size_t sndLen = static_cast<size_t>(snd.endOff - snd.startOff);
            if (sndLen > static_cast<size_t>(std::numeric_limits<int32_t>::max()) - outPayload->size()) {
                SetError(error, "re-indexed bank payload exceeds signed 32-bit offset range");
                return false;
            }
            outPayload->insert(outPayload->end(), bankPayload + snd.startOff, bankPayload + snd.endOff);
            WriteI32(dstEntry + 0, outOff);
            WriteI32(dstEntry + 4, snd.loopOff);
            WriteU16(dstEntry + 8, snd.freq);
            WriteI16(dstEntry + 10, snd.headroom);
        }
    }
    if (outPayload->size() > static_cast<size_t>(std::numeric_limits<int32_t>::max())) {
        SetError(error, "re-indexed bank payload exceeds signed 32-bit offset range");
        return false;
    }
    return true;
}

bool RebuildGenrlPack(const DiscReader &disc, const std::string &genrlDiscPath,
                      const std::vector<LookupEntry> &bankEntries, uint8_t genrlPackIdx, const ByteWriter &writer,
                      std::vector<LookupEntry> *updatedEntries, std::map<uint32_t, uint32_t> *newSizes,
                      std::string *error)
{
    return RebuildGenrlPackInternal(disc, nullptr, genrlDiscPath, bankEntries, genrlPackIdx, &writer, nullptr,
                                    updatedEntries, newSizes, nullptr, error);
}

bool InterleaveStereoAdpcmChunks(const uint8_t *left, const uint8_t *right, size_t numBytes, uint8_t *dst,
                                 std::string *error)
{
    if ((numBytes % ADPCM_BLOCK_BYTES) != 0) {
        SetError(error, "stereo ADPCM chunk length " + std::to_string(numBytes) + " is not 16-byte aligned");
        return false;
    }
    InterleaveStereoAdpcmFast(left, right, numBytes, dst);
    return true;
}

bool ParseTrackHeaderStreams(const uint8_t *header, size_t headerSize, int16_t *numStreams,
                             std::array<TrackStreamEntry, TRACK_STREAMS_COUNT> *streams, std::string *error)
{
    if (headerSize != TRACK_HEADER_BYTES) {
        SetError(error, "track header size " + std::to_string(headerSize) + " != " + std::to_string(TRACK_HEADER_BYTES));
        return false;
    }
    const size_t base = TRACK_BEATS_COUNT * 8;
    for (size_t idx = 0; idx < TRACK_STREAMS_COUNT; ++idx) {
        const uint8_t *p = header + base + idx * 8;
        (*streams)[idx].numBytes = ReadU32(p + 0);
        (*streams)[idx].freq = ReadU16(p + 4);
        (*streams)[idx].headroom = ReadI16(p + 6);
    }
    *numStreams = ReadI16(header + base + TRACK_STREAMS_COUNT * 8);
    return true;
}

bool ConvertStreamTrack(const uint8_t *header, size_t headerSize, const uint8_t *discPayload, size_t discPayloadSize,
                        std::vector<uint8_t> *outTrack, uint32_t *outPayloadBytes, std::string *error)
{
    ParsedStreamSpec spec;
    if (!ResolveTrackStreamSpec(header, headerSize, &spec, error))
        return false;

    const uint64_t adpcmOutBytes =
        static_cast<uint64_t>(spec.chBytes) * static_cast<uint64_t>(spec.channels);
    const uint64_t payloadBytes = static_cast<uint64_t>(P2AD_HEADER_BYTES) + adpcmOutBytes;
    if (payloadBytes > std::numeric_limits<uint32_t>::max()) {
        SetError(error, "stream track payload size overflows uint32");
        return false;
    }
    const uint64_t totalOutBytes = static_cast<uint64_t>(TRACK_HEADER_BYTES) + payloadBytes;
    if (totalOutBytes > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
        SetError(error, "stream track output exceeds addressable memory");
        return false;
    }
    const uint64_t requiredDiscBytes = RequiredDiscPayloadBytes(spec);
    if (requiredDiscBytes > static_cast<uint64_t>(discPayloadSize)) {
        SetError(error, "stream track payload truncated (" + std::to_string(discPayloadSize) + " < " +
                            std::to_string(requiredDiscBytes) + ")");
        return false;
    }

    outTrack->resize(static_cast<size_t>(totalOutBytes));

    std::memcpy(outTrack->data(), header, TRACK_HEADER_BYTES);
    PackP2adHeader(outTrack->data() + TRACK_HEADER_BYTES, spec);

    uint8_t *adpcmDst = outTrack->data() + TRACK_HEADER_BYTES + P2AD_HEADER_BYTES;
    if (spec.channels == 1) {
        if (spec.chBytes > 0)
            std::memcpy(adpcmDst, discPayload, spec.chBytes);
    } else {
        uint64_t remaining = spec.chBytes;
        uint64_t framePos = 0;
        while (remaining > 0) {
            const uint32_t take = static_cast<uint32_t>(std::min<uint64_t>(DISC_CHANNEL_CHUNK, remaining));
            const uint64_t endR = framePos + static_cast<uint64_t>(spec.offR) + take;
            if (endR > static_cast<uint64_t>(discPayloadSize)) {
                SetError(error, "stereo track payload truncated at frame offset");
                return false;
            }
            InterleaveStereoAdpcmFast(discPayload + static_cast<size_t>(framePos) + spec.offL,
                                      discPayload + static_cast<size_t>(framePos) + spec.offR, take, adpcmDst);
            adpcmDst += static_cast<size_t>(take) * 2;
            remaining -= take;
            framePos += DISC_FRAME_STRIDE;
        }
    }

    *outPayloadBytes = static_cast<uint32_t>(payloadBytes);
    return true;
}

bool ConvertStreamTrackStreaming(const DiscReader &disc, const std::string &packDiscPath, uint64_t trackOffset,
                                 uint32_t discPayloadLen, const ByteWriter &writer, uint32_t *outPayloadBytes,
                                 std::string *error)
{
    StreamScratch scratch;
    return ConvertStreamTrackStreamingInternal(disc, nullptr, packDiscPath, trackOffset, discPayloadLen, writer,
                                               &scratch, nullptr, outPayloadBytes, nullptr, error);
}

namespace {

bool ExtractPs2AudioMetadataInternal(const DiscReader &disc, AudioMetadata *out, uint32_t flags,
                                     const std::vector<SpeechContextRow> *pcSpeechContextRows,
                                     const std::vector<int16_t> *pcRemovedContextCandidates,
                                     const std::map<std::string, uint32_t> *pcCutsceneMap,
                                     const std::atomic<bool> *cancel, bool *cancelledOut, std::string *error)
{
    if (cancelledOut)
        *cancelledOut = false;
    auto checkCancel = [&]() -> bool {
        if (cancel && cancel->load(std::memory_order_relaxed)) {
            if (cancelledOut)
                *cancelledOut = true;
            SetError(error, "cancelled");
            return true;
        }
        return false;
    };

    if (checkCancel())
        return false;

    std::string bootName;
    if (disc.HasFile("SYSTEM.CNF")) {
        std::vector<uint8_t> cnfBytes;
        if (!disc.ReadFile("SYSTEM.CNF", &cnfBytes, error))
            return false;
        if (!ParseSystemCnfBootFile(cnfBytes.data(), cnfBytes.size(), &bootName, error))
            return false;
    } else if (disc.HasFile("SLUS_209.46")) {
        bootName = "SLUS_209.46";
    } else if (disc.HasFile("SLES_525.41")) {
        bootName = "SLES_525.41";
    } else {
        SetError(error, "SYSTEM.CNF is missing from disc");
        return false;
    }

    if (checkCancel())
        return false;

    std::vector<uint8_t> elfBytes;
    if (!disc.ReadFile(bootName, &elfBytes, error))
        return false;
    std::vector<ElfSegment> segments;
    if (!ParseElfSegments(elfBytes.data(), elfBytes.size(), &segments, error))
        return false;

    if (checkCancel())
        return false;

    std::string cutsceneOverlayName;
    if (disc.HasFile("CUTSCENE.NM"))
        cutsceneOverlayName = "CUTSCENE.NM";
    else if (disc.HasFile("CUTSCENE.PM"))
        cutsceneOverlayName = "CUTSCENE.PM";
    else {
        SetError(error, "disc lacks both CUTSCENE.NM and CUTSCENE.PM");
        return false;
    }
    std::vector<uint8_t> overlayBytes;
    if (!disc.ReadFile(cutsceneOverlayName, &overlayBytes, error))
        return false;

    if (checkCancel())
        return false;

    std::vector<uint8_t> pakFilesRaw;
    std::vector<uint8_t> bankLkupRaw;
    std::vector<uint8_t> trakLkupRaw;
    if (!disc.ReadFile("AUDIO/CONFIG/PAKFILES.DAT", &pakFilesRaw, error))
        return false;
    if (!disc.ReadFile("AUDIO/CONFIG/BANKLKUP.DAT", &bankLkupRaw, error))
        return false;
    if (!disc.ReadFile("AUDIO/CONFIG/TRAKLKUP.DAT", &trakLkupRaw, error))
        return false;

    std::vector<std::string> sfxPackNames;
    std::vector<LookupEntry> bankEntries;
    std::vector<LookupEntry> trakEntries;
    if (!ParsePackNames(pakFilesRaw.data(), pakFilesRaw.size(), PAK_FILE_ENTRY_BYTES, &sfxPackNames, error))
        return false;
    if (!ParseLookupTable(bankLkupRaw.data(), bankLkupRaw.size(), "BANKLKUP.DAT", &bankEntries, error))
        return false;
    if (!ParseLookupTable(trakLkupRaw.data(), trakLkupRaw.size(), "TRAKLKUP.DAT", &trakEntries, error))
        return false;

    std::vector<uint16_t> bankSoundCounts;
    if (!ReadAllBankSoundCounts(disc, sfxPackNames, bankEntries, cancel, &bankSoundCounts, cancelledOut, error))
        return false;

    if (checkCancel())
        return false;

    int scriptPackIdx = -1;
    for (size_t i = 0; i < sfxPackNames.size(); ++i) {
        if (ToUpperAscii(sfxPackNames[i]) == "SCRIPT") {
            scriptPackIdx = static_cast<int>(i);
            break;
        }
    }
    if (scriptPackIdx < 0) {
        SetError(error, "PAKFILES.DAT does not contain SCRIPT pack");
        return false;
    }

    bool hasScriptBank = false;
    int32_t minScriptBank = 0;
    int32_t maxScriptBank = 0;
    std::vector<uint8_t> bankPackIds;
    bankPackIds.reserve(bankEntries.size());
    for (size_t idx = 0; idx < bankEntries.size(); ++idx) {
        bankPackIds.push_back(bankEntries[idx].packFile);
        if (bankEntries[idx].packFile == static_cast<uint8_t>(scriptPackIdx)) {
            int32_t bid = static_cast<int32_t>(idx);
            if (!hasScriptBank) {
                minScriptBank = bid;
                maxScriptBank = bid;
                hasScriptBank = true;
            } else {
                minScriptBank = std::min(minScriptBank, bid);
                maxScriptBank = std::max(maxScriptBank, bid);
            }
        }
    }
    if (!hasScriptBank) {
        SetError(error, "BANKLKUP.DAT contains no SCRIPT banks");
        return false;
    }

    std::array<int32_t, SCRIPT_BANKS_COUNT> scriptBanksLookup{};
    int32_t scriptNullBank = 0;
    if (!ScanScriptBanksAndNull(elfBytes.data(), elfBytes.size(), segments, &scriptBanksLookup, &scriptNullBank, true,
                                minScriptBank, maxScriptBank, error)) {
        return false;
    }

    if (checkCancel())
        return false;

    int32_t scannerBankBase = 0;
    if (!FindScannerBankBase(bankSoundCounts, bankPackIds, static_cast<uint8_t>(scriptPackIdx), &scannerBankBase,
                             elfBytes.data(), elfBytes.size(), &segments, error)) {
        return false;
    }

    SpeechTables speechTables;
    if (!ScanSpeechTables(elfBytes.data(), elfBytes.size(), &speechTables, error))
        return false;
    if (!ValidateSpeechBounds(speechTables, bankSoundCounts, error))
        return false;

    if (checkCancel())
        return false;

    const auto &pcCtx = pcSpeechContextRows ? *pcSpeechContextRows : DefaultPcSpeechContextRows();
    const std::vector<int16_t> *candidates = pcRemovedContextCandidates
                                                 ? pcRemovedContextCandidates
                                                 : (pcSpeechContextRows ? nullptr : &DefaultPcMuffledContextIds());
    std::vector<int16_t> removedCtxIds;
    if (!DeriveRemovedContextIds(pcCtx, speechTables.speechContextLookup, &removedCtxIds, candidates, error))
        return false;

    if (!ValidateSpeechTableStructure(speechTables.plyRows, speechTables.gfdRows, speechTables.ctxRows,
                                      speechTables.genSpeechLookup, speechTables.plySpeechLookup,
                                      speechTables.gfdSpeechLookup, speechTables.speechContextLookup, &removedCtxIds,
                                      &bankSoundCounts, error)) {
        return false;
    }

    if (checkCancel())
        return false;

    std::vector<CutsceneEntry> ps2CutsceneEntries;
    if (!ScanCutsceneTable(elfBytes.data(), elfBytes.size(), segments, overlayBytes.data(), overlayBytes.size(),
                           static_cast<uint32_t>(trakEntries.size()), &ps2CutsceneEntries, error)) {
        return false;
    }

    const auto &pcCutMap = pcCutsceneMap ? *pcCutsceneMap : DefaultPcCutsceneMap();
    std::map<uint32_t, uint32_t> cutscenePerm;
    if (!BuildCutscenePermutation(ps2CutsceneEntries, pcCutMap, &cutscenePerm, error))
        return false;

    out->bootElf = std::move(bootName);
    out->cutsceneOverlay = std::move(cutsceneOverlayName);
    out->config.flags = flags;
    out->config.scriptNullBank = scriptNullBank;
    out->config.scannerBankBase = scannerBankBase;
    out->config.removedCtxIds = std::move(removedCtxIds);
    out->config.scriptBanksLookup = scriptBanksLookup;
    out->config.genSpeechLookup = std::move(speechTables.genSpeechLookup);
    out->config.plyRows = speechTables.plyRows;
    out->config.plySpeechLookup = std::move(speechTables.plySpeechLookup);
    out->config.gfdRows = speechTables.gfdRows;
    out->config.gfdSpeechLookup = std::move(speechTables.gfdSpeechLookup);
    out->config.ctxRows = speechTables.ctxRows;
    out->config.speechContextLookup = std::move(speechTables.speechContextLookup);
    out->cutscenePermutation = std::move(cutscenePerm);
    out->cutsceneCount = ps2CutsceneEntries.size();
    out->bankSoundCounts = std::move(bankSoundCounts);
    return true;
}

}  // namespace

bool ExtractPs2AudioMetadata(const DiscReader &disc, AudioMetadata *out, uint32_t flags,
                             const std::vector<SpeechContextRow> *pcSpeechContextRows,
                             const std::vector<int16_t> *pcRemovedContextCandidates,
                             const std::map<std::string, uint32_t> *pcCutsceneMap, std::string *error,
                             const std::atomic<bool> *cancel)
{
    return ExtractPs2AudioMetadataInternal(disc, out, flags, pcSpeechContextRows, pcRemovedContextCandidates,
                                           pcCutsceneMap, cancel, nullptr, error);
}

bool ConvertAudio(const DiscReader &disc, const Options &options, Summary *summary, std::string *error)
{
    const auto tStart = std::chrono::steady_clock::now();
    Summary localSummary;

    auto failCancelled = [&]() -> bool {
        localSummary.cancelled = true;
        if (summary)
            *summary = localSummary;
        SetError(error, "cancelled");
        return false;
    };

    if (options.cancel && options.cancel->load(std::memory_order_relaxed))
        return failCancelled();

    AudioMetadata meta;
    bool metaCancelled = false;
    if (!ExtractPs2AudioMetadataInternal(disc, &meta, options.flags, options.pcSpeechContextRows,
                                         options.pcRemovedContextCandidates, options.pcCutsceneMap, options.cancel,
                                         &metaCancelled, error)) {
        if (metaCancelled) {
            localSummary.cancelled = true;
            if (summary)
                *summary = localSummary;
        }
        return false;
    }

    if (options.cancel && options.cancel->load(std::memory_order_relaxed))
        return failCancelled();

    std::vector<uint8_t> pakFilesRaw;
    std::vector<uint8_t> strmPaksRaw;
    std::vector<uint8_t> bankLkupRaw;
    std::vector<uint8_t> trakLkupRaw;
    if (!disc.ReadFile("AUDIO/CONFIG/PAKFILES.DAT", &pakFilesRaw, error))
        return false;
    if (!disc.ReadFile("AUDIO/CONFIG/STRMPAKS.DAT", &strmPaksRaw, error))
        return false;
    if (!disc.ReadFile("AUDIO/CONFIG/BANKLKUP.DAT", &bankLkupRaw, error))
        return false;
    if (!disc.ReadFile("AUDIO/CONFIG/TRAKLKUP.DAT", &trakLkupRaw, error))
        return false;

    std::vector<std::string> sfxPackNames;
    std::vector<std::string> strmPackNames;
    std::vector<LookupEntry> bankEntries;
    std::vector<LookupEntry> trakEntries;
    if (!ParsePackNames(pakFilesRaw.data(), pakFilesRaw.size(), PAK_FILE_ENTRY_BYTES, &sfxPackNames, error))
        return false;
    if (!ParsePackNames(strmPaksRaw.data(), strmPaksRaw.size(), STRM_PAK_ENTRY_BYTES, &strmPackNames, error))
        return false;
    if (sfxPackNames.size() > MAX_AUDIO_PACKS || strmPackNames.size() > MAX_AUDIO_PACKS) {
        SetError(error, "audio pack table exceeds 256-entry uint8 index limit");
        return false;
    }
    if (!ParseLookupTable(bankLkupRaw.data(), bankLkupRaw.size(), "BANKLKUP.DAT", &bankEntries, error))
        return false;
    if (!ParseLookupTable(trakLkupRaw.data(), trakLkupRaw.size(), "TRAKLKUP.DAT", &trakEntries, error))
        return false;

    std::set<std::string> selectedSfx;
    std::set<std::string> selectedStreams;
    if (!ParsePackFilter(options.convertSfx, options.sfxPacks, sfxPackNames, "SFX", &selectedSfx, error))
        return false;
    if (!ParsePackFilter(options.convertStreams, options.streamPacks, strmPackNames, "stream", &selectedStreams, error))
        return false;

    int genrlPackIdx = -1;
    for (size_t i = 0; i < sfxPackNames.size(); ++i) {
        if (ToUpperAscii(sfxPackNames[i]) == "GENRL") {
            genrlPackIdx = static_cast<int>(i);
            break;
        }
    }
    if (genrlPackIdx < 0) {
        SetError(error, "PAKFILES.DAT does not contain GENRL pack");
        return false;
    }

    namespace fs = std::filesystem;
    const fs::path outRoot = PathUtil::PathFromUtf8(options.outputDir);
    const fs::path cfgDir = outRoot / "audio" / "CONFIG";
    const fs::path sfxDir = outRoot / "audio" / "sfx";
    const fs::path strmDir = outRoot / "audio" / "streams";

    std::error_code ec;
    fs::create_directories(cfgDir, ec);
    if (ec) {
        SetError(error, "failed to create directory " + PathUtil::SafePathString(cfgDir) + ": " + ec.message());
        return false;
    }
    if (!selectedSfx.empty()) {
        fs::create_directories(sfxDir, ec);
        if (ec) {
            SetError(error, "failed to create directory " + PathUtil::SafePathString(sfxDir) + ": " + ec.message());
            return false;
        }
    }
    if (!selectedStreams.empty()) {
        fs::create_directories(strmDir, ec);
        if (ec) {
            SetError(error, "failed to create directory " + PathUtil::SafePathString(strmDir) + ": " + ec.message());
            return false;
        }
    }

    // Group stream track indices by pack and verify all selected disc files exist.
    struct TrackRef {
        uint32_t trackId;
        uint32_t offset;
        uint32_t size;
    };
    std::vector<std::vector<TrackRef>> tracksByPack(strmPackNames.size());
    for (uint32_t tid = 0; tid < trakEntries.size(); ++tid) {
        const auto &e = trakEntries[tid];
        if (e.packFile >= strmPackNames.size()) {
            SetError(error, "TRAKLKUP.DAT track " + std::to_string(tid) + " references invalid stream pack " +
                                std::to_string(e.packFile));
            return false;
        }
        tracksByPack[e.packFile].push_back({tid, e.fileOffset, e.numBytes});
    }
    for (auto &packTracks : tracksByPack) {
        std::stable_sort(packTracks.begin(), packTracks.end(),
                         [](const TrackRef &a, const TrackRef &b) { return a.offset < b.offset; });
    }

    // Build parallel pack work list ordered largest-first to minimize tail latency.
    struct PackJob {
        bool isStream = false;
        size_t packIdx = 0;
        std::string name;
        std::string discPath;
        std::string dstPath;
        uint64_t discSize = 0;
    };
    std::vector<PackJob> packJobs;
    for (size_t i = 0; i < sfxPackNames.size(); ++i) {
        const std::string &name = sfxPackNames[i];
        if (!selectedSfx.count(name))
            continue;
        std::string discPath = "AUDIO/SFX/" + name + "01.PAK";
        uint64_t sz = 0;
        if (!disc.FileSize(discPath, &sz, error))
            return false;
        packJobs.push_back({false, i, name, discPath, PathUtil::SafePathString(sfxDir / PathUtil::PathFromUtf8(name)),
                            sz});
    }
    for (size_t i = 0; i < strmPackNames.size(); ++i) {
        const std::string &name = strmPackNames[i];
        if (!selectedStreams.count(name))
            continue;
        std::string discPath = "AUDIO/STREAMS/" + name + ".PAK";
        uint64_t sz = 0;
        if (!disc.FileSize(discPath, &sz, error))
            return false;
        packJobs.push_back({true, i, name, discPath, PathUtil::SafePathString(strmDir / PathUtil::PathFromUtf8(name)),
                            sz});
    }
    std::stable_sort(packJobs.begin(), packJobs.end(),
                     [](const PackJob &a, const PackJob &b) { return a.discSize > b.discSize; });

    // Compute updated GENRL bank entries even when SFX writing skips GENRL.
    std::vector<LookupEntry> updatedBankEntries = bankEntries;
    std::map<uint32_t, uint32_t> genrlNewSizes;
    const std::string &genrlPackName = sfxPackNames[static_cast<size_t>(genrlPackIdx)];
    if (!selectedSfx.count(genrlPackName)) {
        const std::string genrlDiscPath = "AUDIO/SFX/" + genrlPackName + "01.PAK";
        bool genrlCancelled = false;
        if (!RebuildGenrlPackInternal(disc, nullptr, genrlDiscPath, bankEntries, static_cast<uint8_t>(genrlPackIdx),
                                      nullptr, options.cancel, &updatedBankEntries, &genrlNewSizes, &genrlCancelled,
                                      error)) {
            if (genrlCancelled)
                localSummary.cancelled = true;
            if (summary)
                *summary = localSummary;
            return false;
        }
    }

    std::vector<uint64_t> sfxOutSizes(sfxPackNames.size(), 0);
    std::vector<uint64_t> strmOutSizes(strmPackNames.size(), 0);
    std::vector<uint32_t> strmTrackCounts(strmPackNames.size(), 0);
    std::vector<std::vector<std::pair<uint32_t, LookupEntry>>> strmUpdatedTracks(strmPackNames.size());

    std::mutex readMutex;
    std::mutex stateMutex;
    std::mutex progressMutex;
    std::mutex *effectiveReadMutex = disc.IsThreadSafe() ? nullptr : &readMutex;

    std::atomic<size_t> nextJobIndex{0};
    std::atomic<bool> failed{false};
    std::atomic<uint32_t> completedItems{0};
    std::atomic<uint64_t> bytesWritten{0};
    const uint32_t totalItems = static_cast<uint32_t>(packJobs.size() + 1);
    std::string firstError;
    bool firstWasCancel = false;

    auto reportProgress = [&](const std::string &label) {
        if (!options.onProgress)
            return;
        std::lock_guard<std::mutex> lock(progressMutex);
        Progress p;
        p.completedItems = completedItems.load();
        p.totalItems = totalItems;
        p.bytesWritten = bytesWritten.load();
        p.currentLabel = label;
        options.onProgress(p);
    };

    auto recordFailure = [&](const std::string &msg, bool wasCancel) {
        std::lock_guard<std::mutex> lock(stateMutex);
        if (!failed.exchange(true)) {
            firstError = msg;
            firstWasCancel = wasCancel;
        }
    };

    auto workerFn = [&]() {
        StreamScratch scratch;
        while (!failed.load()) {
            if (options.cancel && options.cancel->load(std::memory_order_relaxed)) {
                recordFailure("cancelled", true);
                return;
            }
            size_t jobIdx = nextJobIndex.fetch_add(1);
            if (jobIdx >= packJobs.size())
                return;

            const PackJob &job = packJobs[jobIdx];
            std::string jobErr;
            bool jobCancelled = false;
            if (!job.isStream) {
                if (job.packIdx == static_cast<size_t>(genrlPackIdx)) {
                    BufferedFileWriter writer;
                    if (!writer.Open(job.dstPath, &jobErr)) {
                        recordFailure(jobErr, false);
                        return;
                    }
                    ByteWriter writeCb = [&writer](const uint8_t *d, size_t n, std::string *e) {
                        return writer.Write(d, n, e);
                    };
                    if (!RebuildGenrlPackInternal(disc, effectiveReadMutex, job.discPath, bankEntries,
                                                  static_cast<uint8_t>(genrlPackIdx), &writeCb, options.cancel,
                                                  &updatedBankEntries, &genrlNewSizes, &jobCancelled, &jobErr)) {
                        recordFailure(jobErr, jobCancelled);
                        return;
                    }
                    if (!writer.Close(&jobErr)) {
                        recordFailure(jobErr, false);
                        return;
                    }
                    if (writer.TotalWritten() > FAT32_MAX_FILE_BYTES) {
                        PathUtil::RemoveFileUtf8(job.dstPath);
                        recordFailure("rebuilt SFX pack " + job.name + " exceeds 4 GiB FAT32 file limit", false);
                        return;
                    }
                    sfxOutSizes[job.packIdx] = writer.TotalWritten();
                    bytesWritten.fetch_add(writer.TotalWritten());
                } else {
                    uint64_t written = 0;
                    if (!CopyDiscFileStreaming(disc, effectiveReadMutex, job.discPath, job.dstPath, options.cancel,
                                               &written, &jobCancelled, &jobErr)) {
                        recordFailure(jobErr, jobCancelled);
                        return;
                    }
                    sfxOutSizes[job.packIdx] = written;
                    bytesWritten.fetch_add(written);
                }
            } else {
                BufferedFileWriter writer;
                if (!writer.Open(job.dstPath, &jobErr)) {
                    recordFailure(jobErr, false);
                    return;
                }
                ByteWriter writeCb = [&writer](const uint8_t *d, size_t n, std::string *e) {
                    return writer.Write(d, n, e);
                };
                const auto &packTracks = tracksByPack[job.packIdx];
                auto &updates = strmUpdatedTracks[job.packIdx];
                updates.reserve(packTracks.size());
                uint64_t prevTrackEnd = 0;
                bool hasPrevTrack = false;
                uint64_t outOffset = 0;
                uint32_t convertedCount = 0;

                for (const auto &tr : packTracks) {
                    if (failed.load())
                        return;
                    if (options.cancel && options.cancel->load(std::memory_order_relaxed)) {
                        recordFailure("cancelled", true);
                        return;
                    }
                    if (hasPrevTrack && static_cast<uint64_t>(tr.offset) < prevTrackEnd) {
                        recordFailure("stream track " + std::to_string(tr.trackId) +
                                          " overlaps previous track in " + job.discPath,
                                      false);
                        return;
                    }
                    if (tr.offset > job.discSize || TRACK_HEADER_BYTES > job.discSize - tr.offset ||
                        tr.size > job.discSize - tr.offset - TRACK_HEADER_BYTES) {
                        recordFailure("stream track " + std::to_string(tr.trackId) + " exceeds " + job.discPath, false);
                        return;
                    }
                    prevTrackEnd = static_cast<uint64_t>(tr.offset) + TRACK_HEADER_BYTES + tr.size;
                    hasPrevTrack = true;
                    if (outOffset > std::numeric_limits<uint32_t>::max()) {
                        recordFailure("converted stream pack " + job.name + " exceeds 32-bit offset range", false);
                        return;
                    }
                    uint32_t payloadBytes = 0;
                    if (!ConvertStreamTrackStreamingInternal(disc, effectiveReadMutex, job.discPath, tr.offset, tr.size,
                                                             writeCb, &scratch, options.cancel, &payloadBytes,
                                                             &jobCancelled, &jobErr)) {
                        recordFailure(jobErr, jobCancelled);
                        return;
                    }
                    const uint64_t nextOffset = outOffset + static_cast<uint64_t>(TRACK_HEADER_BYTES) + payloadBytes;
                    if (nextOffset > static_cast<uint64_t>(std::numeric_limits<int32_t>::max())) {
                        recordFailure("converted stream pack " + job.name + " exceeds signed 32-bit offset range",
                                      false);
                        return;
                    }
                    updates.push_back(
                        {tr.trackId, {static_cast<uint8_t>(job.packIdx), static_cast<uint32_t>(outOffset), payloadBytes}});
                    outOffset = nextOffset;
                    ++convertedCount;
                }

                if (!writer.Close(&jobErr)) {
                    recordFailure(jobErr, false);
                    return;
                }
                if (writer.TotalWritten() > FAT32_MAX_FILE_BYTES) {
                    PathUtil::RemoveFileUtf8(job.dstPath);
                    recordFailure("converted stream pack " + job.name + " exceeds 4 GiB FAT32 file limit", false);
                    return;
                }
                strmOutSizes[job.packIdx] = writer.TotalWritten();
                strmTrackCounts[job.packIdx] = convertedCount;
                bytesWritten.fetch_add(writer.TotalWritten());
            }

            completedItems.fetch_add(1);
            reportProgress((job.isStream ? "audio/streams/" : "audio/sfx/") + job.name);
        }
    };

    if (!packJobs.empty()) {
        unsigned hw = std::max<unsigned>(1u, std::thread::hardware_concurrency());
        unsigned workers = options.jobs ? options.jobs : std::min<unsigned>(4u, hw);
        workers = std::min<unsigned>(workers, static_cast<unsigned>(packJobs.size()));
        if (workers <= 1) {
            workerFn();
        } else {
            std::vector<std::thread> pool;
            pool.reserve(workers);
            for (unsigned t = 0; t < workers; ++t) {
                try {
                    pool.emplace_back(workerFn);
                } catch (const std::exception &ex) {
                    recordFailure(std::string("failed to start audio worker thread: ") + ex.what(), false);
                    break;
                } catch (...) {
                    recordFailure("failed to start audio worker thread", false);
                    break;
                }
            }
            for (auto &th : pool) {
                if (th.joinable())
                    th.join();
            }
        }
    }

    if (failed.load()) {
        localSummary.cancelled = firstWasCancel;
        if (summary)
            *summary = localSummary;
        SetError(error, firstError);
        return false;
    }

    if (options.cancel && options.cancel->load(std::memory_order_relaxed))
        return failCancelled();

    // Merge updated stream track lookup entries and apply the cutscene permutation.
    std::vector<LookupEntry> convertedTrakEntries = trakEntries;
    uint32_t tracksConverted = 0;
    for (size_t p = 0; p < strmPackNames.size(); ++p) {
        if (!selectedStreams.count(strmPackNames[p]))
            continue;
        for (const auto &upd : strmUpdatedTracks[p])
            convertedTrakEntries[upd.first] = upd.second;
        tracksConverted += strmTrackCounts[p];
        localSummary.streamSizes[strmPackNames[p]] = strmOutSizes[p];
    }
    for (size_t p = 0; p < sfxPackNames.size(); ++p) {
        if (selectedSfx.count(sfxPackNames[p]))
            localSummary.sfxSizes[sfxPackNames[p]] = sfxOutSizes[p];
    }

    const bool fullStreams = (selectedStreams.size() == strmPackNames.size());
    const bool partialStreams = options.convertStreams && !fullStreams;

    std::vector<LookupEntry> finalTrakEntries = convertedTrakEntries;
    if (fullStreams) {
        for (const auto &kv : meta.cutscenePermutation) {
            if (kv.first >= finalTrakEntries.size() || kv.second >= convertedTrakEntries.size()) {
                SetError(error, "cutscene permutation index out of TRAKLKUP.DAT bounds");
                return false;
            }
            finalTrakEntries[kv.first] = convertedTrakEntries[kv.second];
        }
    }

    std::map<uint32_t, uint32_t> minSlotSizes;
    for (const auto &spec : GetGenrlReindexSpecs()) {
        auto it = genrlNewSizes.find(spec.bankId);
        if (it != genrlNewSizes.end())
            minSlotSizes[spec.pcSlotIdx] = it->second;
    }

    if (options.cancel && options.cancel->load(std::memory_order_relaxed))
        return failCancelled();

    // Read remaining config inputs and serialize all seven audio/CONFIG/*.dat files.
    std::vector<uint8_t> bankSlotRaw;
    std::vector<uint8_t> eventVolRaw;
    if (!disc.ReadFile("AUDIO/CONFIG/BANKSLOT.DAT", &bankSlotRaw, error))
        return false;
    if (!disc.ReadFile("AUDIO/CONFIG/EVENTVOL.DAT", &eventVolRaw, error))
        return false;

    std::vector<uint8_t> ps2AudioBytes;
    std::vector<uint8_t> bankSlotBytes;
    std::vector<uint8_t> eventVolBytes;
    std::vector<uint8_t> pakFilesBytes;
    std::vector<uint8_t> strmPaksBytes;
    if (!SerializePs2AudioDat(meta.config, &ps2AudioBytes, error))
        return false;
    if (!ConvertBankSlotData(bankSlotRaw.data(), bankSlotRaw.size(), minSlotSizes, &bankSlotBytes, error))
        return false;
    if (!ConvertEventVolData(eventVolRaw.data(), eventVolRaw.size(), &eventVolBytes, error))
        return false;
    if (!SerializePakFilesDat(sfxPackNames, &pakFilesBytes, error))
        return false;
    if (!SerializeStrmPaksDat(strmPackNames, &strmPaksBytes, error))
        return false;
    std::vector<uint8_t> bankLkupBytes = SerializeLookupTable(updatedBankEntries);
    std::vector<uint8_t> trakLkupBytes = SerializeLookupTable(finalTrakEntries);

    const std::pair<const char *, const std::vector<uint8_t> *> configFiles[] = {
        {"BankLkup.dat", &bankLkupBytes}, {"BankSlot.dat", &bankSlotBytes}, {"EventVol.dat", &eventVolBytes},
        {"PakFiles.dat", &pakFilesBytes}, {"StrmPaks.dat", &strmPaksBytes}, {"TrakLkup.dat", &trakLkupBytes},
        {"PS2AUDIO.DAT", &ps2AudioBytes},
    };
    for (const auto &cf : configFiles) {
        if (partialStreams && std::strcmp(cf.first, "TrakLkup.dat") == 0)
            continue;
        if (options.cancel && options.cancel->load(std::memory_order_relaxed))
            return failCancelled();
        if (!WriteWholeFile(PathUtil::SafePathString(cfgDir / cf.first), cf.second->data(), cf.second->size(), error))
            return false;
        localSummary.configSizes[cf.first] = cf.second->size();
        bytesWritten.fetch_add(cf.second->size());
    }

    completedItems.fetch_add(1);
    reportProgress("audio/CONFIG");

    const auto tEnd = std::chrono::steady_clock::now();
    localSummary.bootElf = std::move(meta.bootElf);
    localSummary.cutsceneOverlay = std::move(meta.cutsceneOverlay);
    localSummary.ps2AudioBytes = ps2AudioBytes.size();
    localSummary.scriptNullBank = meta.config.scriptNullBank;
    localSummary.scannerBankBase = meta.config.scannerBankBase;
    localSummary.removedCtxIds = std::move(meta.config.removedCtxIds);
    localSummary.plyRows = meta.config.plyRows;
    localSummary.gfdRows = meta.config.gfdRows;
    localSummary.ctxRows = meta.config.ctxRows;
    localSummary.cutsceneCount = meta.cutsceneCount;
    localSummary.cutscenePermutation = std::move(meta.cutscenePermutation);
    localSummary.genrlExpandedSizes = std::move(genrlNewSizes);
    localSummary.tracksConverted = tracksConverted;
    localSummary.cancelled = false;
    localSummary.seconds = std::chrono::duration<double>(tEnd - tStart).count();

    if (summary)
        *summary = std::move(localSummary);
    return true;
}

}  // namespace Ps2Audio
