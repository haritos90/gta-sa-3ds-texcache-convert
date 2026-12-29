#ifndef GTASA_3DS_PS2_AUDIO_H
#define GTASA_3DS_PS2_AUDIO_H

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace Ps2Audio {

// Stream and P2AD format constants.
constexpr size_t P2AD_HEADER_BYTES = 16;
constexpr uint32_t P2AD_CHUNK_BYTES = 16;
constexpr size_t ADPCM_BLOCK_BYTES = 16;
constexpr uint32_t ADPCM_BLOCK_SAMPLES = 28;

constexpr size_t TRACK_HEADER_BYTES = 8068;
constexpr size_t TRACK_BEATS_COUNT = 1000;
constexpr size_t TRACK_STREAMS_COUNT = 8;

// Every PS2 stream track uses a fixed 132 KiB disc interleave stride.
constexpr uint32_t DISC_FRAME_STRIDE = 0x21000;
constexpr uint32_t DISC_EQ_SKIP = 0x1000;
constexpr uint32_t DISC_CHANNEL_CHUNK = 0x10000;

constexpr size_t LOOKUP_ENTRY_BYTES = 12;
constexpr size_t STRM_PAK_ENTRY_BYTES = 16;
constexpr size_t PAK_FILE_ENTRY_BYTES = 52;

constexpr size_t BANK_HEADER_SOUNDS = 400;
constexpr size_t BANK_SOUND_ENTRY_BYTES = 12;
constexpr size_t BANK_HEADER_BYTES = 4 + BANK_HEADER_SOUNDS * BANK_SOUND_ENTRY_BYTES;
constexpr size_t BANK_SLOT_HEADER_BYTES = 20;
constexpr size_t BANK_SLOT_BYTES = BANK_SLOT_HEADER_BYTES + BANK_HEADER_SOUNDS * BANK_SOUND_ENTRY_BYTES;

constexpr size_t EVENT_VOL_SIZE = 45401;

// PS2AUDIO.DAT binary format constants.
constexpr uint32_t PS2A_VERSION = 1;
constexpr uint32_t PS2A_FLAG_SFX_ADPCM = 0x01;
constexpr uint32_t PS2A_FLAG_STREAMS_ADPCM = 0x02;
constexpr size_t PS2A_HEADER_BYTES = 32;
constexpr size_t PS2A_MAX_REMOVED_CTX = 16;

constexpr size_t SCRIPT_BANKS_COUNT = 30;
constexpr size_t GEN_SPEECH_ROWS = 103;
constexpr size_t GEN_SPEECH_VOICES = 209;
constexpr size_t GEN_VOICE_BANK_START = 429;
constexpr size_t PS2A_PLY_MAX_ROWS = 111;
constexpr size_t PLY_SPEECH_VOICES = 20;
constexpr size_t PLY_VOICE_BANK_START = 690;
constexpr size_t PS2A_GFD_MAX_ROWS = 120;
constexpr size_t GFD_SPEECH_VOICES = 18;
constexpr size_t GFD_VOICE_BANK_START = 411;
constexpr size_t PS2A_CTX_MAX_ROWS = 360;
constexpr size_t CTX_COLUMNS = 8;
constexpr uint16_t MAX_STREAM_SAMPLE_RATE = 48000;

constexpr uint16_t SILENT_SOUND_FREQ = 12000;

// Single SPU-ADPCM block with zero nibbles and end flag producing 28 silent samples.
extern const uint8_t SILENT_ADPCM_BLOCK[ADPCM_BLOCK_BYTES];
extern const std::array<uint16_t, 6> SCANNER_BANK_SOUND_COUNTS;

// Abstract disc-file reader decoupling audio conversion from ISO image parsing.
class DiscReader {
public:
    virtual ~DiscReader() = default;

    // Paths use forward slashes relative to disc root and match case-insensitively.
    virtual bool HasFile(const std::string &path) const = 0;
    virtual bool FileSize(const std::string &path, uint64_t *size, std::string *error = nullptr) const = 0;
    virtual bool ReadFile(const std::string &path, std::vector<uint8_t> *out, std::string *error = nullptr) const = 0;
    virtual bool ReadRange(const std::string &path, uint64_t offset, size_t length, uint8_t *dst,
                           std::string *error = nullptr) const = 0;

    // Override to return true when concurrent ReadRange calls from multiple threads are safe.
    virtual bool IsThreadSafe() const { return false; }
};

// Callback adapter for wiring DiscReader directly to lambdas without subclassing.
class CallbackDiscReader final : public DiscReader {
public:
    using HasFileFn = std::function<bool(const std::string &)>;
    using FileSizeFn = std::function<bool(const std::string &, uint64_t *, std::string *)>;
    using ReadFileFn = std::function<bool(const std::string &, std::vector<uint8_t> *, std::string *)>;
    using ReadRangeFn = std::function<bool(const std::string &, uint64_t, size_t, uint8_t *, std::string *)>;

    CallbackDiscReader(HasFileFn hasFile, FileSizeFn fileSize, ReadFileFn readFile, ReadRangeFn readRange,
                       bool threadSafe = false)
        : hasFile_(std::move(hasFile)),
          fileSize_(std::move(fileSize)),
          readFile_(std::move(readFile)),
          readRange_(std::move(readRange)),
          threadSafe_(threadSafe)
    {
    }

    bool HasFile(const std::string &path) const override { return hasFile_ ? hasFile_(path) : false; }

    bool FileSize(const std::string &path, uint64_t *size, std::string *error = nullptr) const override
    {
        return fileSize_ ? fileSize_(path, size, error) : false;
    }

    bool ReadFile(const std::string &path, std::vector<uint8_t> *out, std::string *error = nullptr) const override
    {
        return readFile_ ? readFile_(path, out, error) : false;
    }

    bool ReadRange(const std::string &path, uint64_t offset, size_t length, uint8_t *dst,
                   std::string *error = nullptr) const override
    {
        return readRange_ ? readRange_(path, offset, length, dst, error) : false;
    }

    bool IsThreadSafe() const override { return threadSafe_; }

private:
    HasFileFn hasFile_;
    FileSizeFn fileSize_;
    ReadFileFn readFile_;
    ReadRangeFn readRange_;
    bool threadSafe_ = false;
};

struct ElfSegment {
    uint32_t fileOffset = 0;
    uint32_t vaddr = 0;
    uint32_t fileSize = 0;
};

struct LookupEntry {
    uint8_t packFile = 0;
    uint32_t fileOffset = 0;
    uint32_t numBytes = 0;

    bool operator==(const LookupEntry &other) const
    {
        return packFile == other.packFile && fileOffset == other.fileOffset && numBytes == other.numBytes;
    }
};

struct TrackStreamEntry {
    uint32_t numBytes = 0;
    uint16_t freq = 0;
    int16_t headroom = 0;
};

using SpeechContextRow = std::array<int16_t, CTX_COLUMNS>;

struct SpeechTables {
    std::vector<uint8_t> genSpeechLookup;
    uint16_t plyRows = 0;
    std::vector<int16_t> plySpeechLookup;
    uint16_t gfdRows = 0;
    std::vector<int16_t> gfdSpeechLookup;
    uint16_t ctxRows = 0;
    std::vector<SpeechContextRow> speechContextLookup;
};

struct Ps2AudioConfig {
    uint32_t flags = PS2A_FLAG_SFX_ADPCM | PS2A_FLAG_STREAMS_ADPCM;
    int32_t scriptNullBank = 0;
    int32_t scannerBankBase = 0;
    std::vector<int16_t> removedCtxIds;
    std::array<int32_t, SCRIPT_BANKS_COUNT> scriptBanksLookup{};
    std::vector<uint8_t> genSpeechLookup;
    uint16_t plyRows = 0;
    std::vector<int16_t> plySpeechLookup;
    uint16_t gfdRows = 0;
    std::vector<int16_t> gfdSpeechLookup;
    uint16_t ctxRows = 0;
    std::vector<SpeechContextRow> speechContextLookup;

    bool operator==(const Ps2AudioConfig &other) const;
    bool operator!=(const Ps2AudioConfig &other) const { return !(*this == other); }
};

struct CutsceneEntry {
    std::string name;
    uint32_t trackId = 0;
};

struct DecodedP2adStream {
    uint16_t sampleRate = 0;
    uint16_t channels = 0;
    uint32_t totalFrames = 0;
    uint32_t chunkAdpcmBytes = 0;
    std::vector<std::vector<int16_t>> pcm;
};

struct AudioMetadata {
    std::string bootElf;
    std::string cutsceneOverlay;
    Ps2AudioConfig config;
    std::map<uint32_t, uint32_t> cutscenePermutation;
    size_t cutsceneCount = 0;
    std::vector<uint16_t> bankSoundCounts;
};

struct Progress {
    uint32_t completedItems = 0;
    uint32_t totalItems = 0;
    uint64_t bytesWritten = 0;
    std::string currentLabel;
};

using ProgressCallback = std::function<void(const Progress &)>;
using ByteWriter = std::function<bool(const uint8_t *data, size_t size, std::string *error)>;

struct Options {
    std::string outputDir;
    bool convertSfx = true;
    bool convertStreams = true;
    // Empty filter lists convert every pack of that kind.
    std::vector<std::string> sfxPacks;
    std::vector<std::string> streamPacks;
    uint32_t flags = PS2A_FLAG_SFX_ADPCM | PS2A_FLAG_STREAMS_ADPCM;
    unsigned jobs = 0;
    ProgressCallback onProgress;
    std::atomic<bool> *cancel = nullptr;

    // Optional overrides for PC reference tables; null uses the built-in tables.
    const std::vector<SpeechContextRow> *pcSpeechContextRows = nullptr;
    const std::vector<int16_t> *pcRemovedContextCandidates = nullptr;
    const std::map<std::string, uint32_t> *pcCutsceneMap = nullptr;
};

struct Summary {
    std::string bootElf;
    std::string cutsceneOverlay;
    size_t ps2AudioBytes = 0;
    int32_t scriptNullBank = 0;
    int32_t scannerBankBase = 0;
    std::vector<int16_t> removedCtxIds;
    uint16_t plyRows = 0;
    uint16_t gfdRows = 0;
    uint16_t ctxRows = 0;
    size_t cutsceneCount = 0;
    std::map<uint32_t, uint32_t> cutscenePermutation;
    std::map<uint32_t, uint32_t> genrlExpandedSizes;
    std::map<std::string, uint64_t> configSizes;
    std::map<std::string, uint64_t> sfxSizes;
    std::map<std::string, uint64_t> streamSizes;
    uint32_t tracksConverted = 0;
    bool cancelled = false;
    double seconds = 0.0;
};

// SPU-ADPCM and P2AD decoding helpers.
std::vector<int16_t> DecodeSpuAdpcm(const uint8_t *data, size_t size,
                                    size_t maxBlocks = std::numeric_limits<size_t>::max(), int32_t initialOld = 0,
                                    int32_t initialOlder = 0);

bool DecodeP2adStream(const uint8_t *data, size_t size, DecodedP2adStream *out, size_t startBlock = 0,
                      size_t maxBlocks = std::numeric_limits<size_t>::max(), std::string *error = nullptr);

std::pair<double, int> PcmCorrelation(const std::vector<int16_t> &samplesA, const std::vector<int16_t> &samplesB,
                                      int maxLag = 40, size_t maxPoints = 4000);

// ELF, SYSTEM.CNF, and signature-scanner helpers.
bool ParseSystemCnfBootFile(const uint8_t *data, size_t size, std::string *bootFile, std::string *error = nullptr);

bool ParseElfSegments(const uint8_t *elfData, size_t elfSize, std::vector<ElfSegment> *segments,
                      std::string *error = nullptr);

bool FileOffsetToVa(const std::vector<ElfSegment> &segments, uint32_t fileOffset, uint32_t *vaddr,
                    std::string *error = nullptr);

bool VaToFileOffset(const std::vector<ElfSegment> &segments, uint32_t vaddr, uint32_t *fileOffset);

bool ScanScriptBanksAndNull(const uint8_t *elfData, size_t elfSize, const std::vector<ElfSegment> &segments,
                            std::array<int32_t, SCRIPT_BANKS_COUNT> *scriptBanks, int32_t *scriptNullBank,
                            bool useBankRange = false, int32_t minScriptBank = 0, int32_t maxScriptBank = 0,
                            std::string *error = nullptr);

bool FindScannerBankBase(const std::vector<uint16_t> &bankSoundCounts, const std::vector<uint8_t> &bankPackIds,
                         uint8_t scriptPackId, int32_t *scannerBase, const uint8_t *elfData = nullptr,
                         size_t elfSize = 0, const std::vector<ElfSegment> *segments = nullptr,
                         std::string *error = nullptr);

bool ScanSpeechTables(const uint8_t *elfData, size_t elfSize, SpeechTables *out, std::string *error = nullptr);

bool ValidateSpeechBounds(const SpeechTables &tables, const std::vector<uint16_t> &bankSoundCounts,
                          std::string *error = nullptr);

bool DeriveRemovedContextIds(const std::vector<SpeechContextRow> &pcCtxRows,
                             const std::vector<SpeechContextRow> &ps2CtxRows, std::vector<int16_t> *removedIds,
                             const std::vector<int16_t> *candidateRemovedIds = nullptr, std::string *error = nullptr);

bool ScanCutsceneTable(const uint8_t *elfData, size_t elfSize, const std::vector<ElfSegment> &segments,
                       const uint8_t *overlayData, size_t overlaySize, uint32_t numTracks,
                       std::vector<CutsceneEntry> *entries, std::string *error = nullptr);

bool BuildCutscenePermutation(const std::vector<CutsceneEntry> &ps2Entries,
                              const std::map<std::string, uint32_t> &pcCutsceneMap,
                              std::map<uint32_t, uint32_t> *permutation, std::string *error = nullptr);

// Built-in PC reference tables derived from engine sources.
const std::vector<SpeechContextRow> &DefaultPcSpeechContextRows();
const std::vector<int16_t> &DefaultPcMuffledContextIds();
const std::map<std::string, uint32_t> &DefaultPcCutsceneMap();

// Binary configuration serializers and parsers.
bool SerializePs2AudioDat(const Ps2AudioConfig &config, std::vector<uint8_t> *out, std::string *error = nullptr);
bool ParsePs2AudioDat(const uint8_t *data, size_t size, Ps2AudioConfig *out, std::string *error = nullptr);

bool ConvertBankSlotData(const uint8_t *ps2Data, size_t ps2Size, const std::map<uint32_t, uint32_t> &minSlotSizes,
                         std::vector<uint8_t> *out, std::string *error = nullptr);

bool ConvertEventVolData(const uint8_t *ps2Data, size_t ps2Size, std::vector<uint8_t> *out,
                         std::string *error = nullptr);

bool ParsePackNames(const uint8_t *rawData, size_t rawSize, size_t entrySize, std::vector<std::string> *names,
                    std::string *error = nullptr);

bool SerializePakFilesDat(const std::vector<std::string> &packNames, std::vector<uint8_t> *out,
                          std::string *error = nullptr);

bool SerializeStrmPaksDat(const std::vector<std::string> &packNames, std::vector<uint8_t> *out,
                          std::string *error = nullptr);

bool ParseLookupTable(const uint8_t *rawData, size_t rawSize, const char *label, std::vector<LookupEntry> *entries,
                      std::string *error = nullptr);

std::vector<uint8_t> SerializeLookupTable(const std::vector<LookupEntry> &entries);

// SFX re-indexing and P2AD stream compaction helpers.
// Negative entries in indexMap insert a 16-byte silent SPU-ADPCM block.
bool ReindexSfxBank(const uint8_t *bankHeader, size_t headerSize, const uint8_t *bankPayload, size_t payloadSize,
                    const std::vector<int> &indexMap, int expectedPs2Sounds, std::vector<uint8_t> *outHeader,
                    std::vector<uint8_t> *outPayload, std::string *error = nullptr);

bool RebuildGenrlPack(const DiscReader &disc, const std::string &genrlDiscPath,
                      const std::vector<LookupEntry> &bankEntries, uint8_t genrlPackIdx, const ByteWriter &writer,
                      std::vector<LookupEntry> *updatedEntries, std::map<uint32_t, uint32_t> *newSizes,
                      std::string *error = nullptr);

bool InterleaveStereoAdpcmChunks(const uint8_t *left, const uint8_t *right, size_t numBytes, uint8_t *dst,
                                 std::string *error = nullptr);

bool ParseTrackHeaderStreams(const uint8_t *header, size_t headerSize, int16_t *numStreams,
                             std::array<TrackStreamEntry, TRACK_STREAMS_COUNT> *streams, std::string *error = nullptr);

bool ConvertStreamTrack(const uint8_t *header, size_t headerSize, const uint8_t *discPayload, size_t discPayloadSize,
                        std::vector<uint8_t> *outTrack, uint32_t *outPayloadBytes, std::string *error = nullptr);

bool ConvertStreamTrackStreaming(const DiscReader &disc, const std::string &packDiscPath, uint64_t trackOffset,
                                 uint32_t discPayloadLen, const ByteWriter &writer, uint32_t *outPayloadBytes,
                                 std::string *error = nullptr);

// End-to-end metadata extraction and audio conversion entry points.
bool ExtractPs2AudioMetadata(const DiscReader &disc, AudioMetadata *out,
                             uint32_t flags = PS2A_FLAG_SFX_ADPCM | PS2A_FLAG_STREAMS_ADPCM,
                             const std::vector<SpeechContextRow> *pcSpeechContextRows = nullptr,
                             const std::vector<int16_t> *pcRemovedContextCandidates = nullptr,
                             const std::map<std::string, uint32_t> *pcCutsceneMap = nullptr,
                             std::string *error = nullptr,
                             const std::atomic<bool> *cancel = nullptr);

bool ConvertAudio(const DiscReader &disc, const Options &options, Summary *summary = nullptr,
                  std::string *error = nullptr);

}  // namespace Ps2Audio

#endif
