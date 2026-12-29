#include "ps2/ps2_audio.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>
#include <string>
#include <utility>
#include <vector>

namespace {

int gFailures = 0;

#define CHECK(condition)                                                                                               \
    do {                                                                                                               \
        if (!(condition)) {                                                                                            \
            std::fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #condition);                         \
            ++gFailures;                                                                                               \
        }                                                                                                              \
    } while (0)

using Bytes = std::vector<uint8_t>;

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

inline void AppendU16(Bytes &b, uint16_t v)
{
    uint8_t t[2];
    WriteU16(t, v);
    b.insert(b.end(), t, t + 2);
}

inline void AppendI16(Bytes &b, int16_t v)
{
    AppendU16(b, static_cast<uint16_t>(v));
}

inline void AppendU32(Bytes &b, uint32_t v)
{
    uint8_t t[4];
    WriteU32(t, v);
    b.insert(b.end(), t, t + 4);
}

inline void AppendI32(Bytes &b, int32_t v)
{
    AppendU32(b, static_cast<uint32_t>(v));
}

std::string ToUpperAscii(std::string s)
{
    for (char &ch : s) {
        if (ch >= 'a' && ch <= 'z')
            ch = static_cast<char>(ch - ('a' - 'A'));
    }
    return s;
}

Bytes ReadWholeFile(const std::filesystem::path &path)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return {};
    in.seekg(0, std::ios::end);
    std::streamoff sz = in.tellg();
    in.seekg(0, std::ios::beg);
    Bytes out(static_cast<size_t>(sz));
    if (sz > 0)
        in.read(reinterpret_cast<char *>(out.data()), sz);
    return out;
}

// In-memory DiscReader for deterministic synthetic tests.
class MemoryDiscReader final : public Ps2Audio::DiscReader {
public:
    explicit MemoryDiscReader(bool threadSafe = true) : threadSafe_(threadSafe) {}

    void AddFile(const std::string &path, Bytes data) { files_[ToUpperAscii(path)] = std::move(data); }

    bool HasFile(const std::string &path) const override { return files_.count(ToUpperAscii(path)) > 0; }

    bool FileSize(const std::string &path, uint64_t *size, std::string *error = nullptr) const override
    {
        auto it = files_.find(ToUpperAscii(path));
        if (it == files_.end()) {
            if (error)
                *error = "missing file " + path;
            return false;
        }
        *size = it->second.size();
        return true;
    }

    bool ReadFile(const std::string &path, Bytes *out, std::string *error = nullptr) const override
    {
        auto it = files_.find(ToUpperAscii(path));
        if (it == files_.end()) {
            if (error)
                *error = "missing file " + path;
            return false;
        }
        *out = it->second;
        return true;
    }

    bool ReadRange(const std::string &path, uint64_t offset, size_t length, uint8_t *dst,
                   std::string *error = nullptr) const override
    {
        auto it = files_.find(ToUpperAscii(path));
        if (it == files_.end()) {
            if (error)
                *error = "missing file " + path;
            return false;
        }
        if (offset > it->second.size() || length > it->second.size() - offset) {
            if (error)
                *error = "out-of-range read on " + path;
            return false;
        }
        if (length > 0)
            std::memcpy(dst, it->second.data() + offset, length);
        return true;
    }

    bool IsThreadSafe() const override { return threadSafe_; }

private:
    std::map<std::string, Bytes> files_;
    bool threadSafe_ = true;
};

Bytes MakeAdpcmBlock(int shift, int filt, uint8_t flags, const std::array<int, 28> &nibbles)
{
    Bytes blk(16, 0);
    blk[0] = static_cast<uint8_t>(((filt & 0x07) << 4) | (shift & 0x0F));
    blk[1] = flags;
    for (size_t idx = 0; idx < 14; ++idx) {
        uint8_t lo = static_cast<uint8_t>(nibbles[idx * 2] & 0x0F);
        uint8_t hi = static_cast<uint8_t>(nibbles[idx * 2 + 1] & 0x0F);
        blk[2 + idx] = static_cast<uint8_t>(lo | (hi << 4));
    }
    return blk;
}

Bytes MakeTrackHeader(const std::vector<std::pair<int32_t, int32_t>> &beats,
                      const std::vector<Ps2Audio::TrackStreamEntry> &streams, int16_t numStreams)
{
    Bytes buf(Ps2Audio::TRACK_HEADER_BYTES, 0);
    for (size_t i = 0; i < beats.size(); ++i) {
        WriteI32(buf.data() + i * 8, beats[i].first);
        WriteI32(buf.data() + i * 8 + 4, beats[i].second);
    }
    for (size_t i = 0; i < streams.size(); ++i) {
        uint8_t *p = buf.data() + 8000 + i * 8;
        WriteU32(p + 0, streams[i].numBytes);
        WriteU16(p + 4, streams[i].freq);
        WriteI16(p + 6, streams[i].headroom);
    }
    WriteI16(buf.data() + 8064, numStreams);
    return buf;
}

struct SoundTuple {
    Bytes data;
    int32_t loopOff = -1;
    uint16_t freq = 12000;
    int16_t headroom = 0;

    bool operator==(const SoundTuple &o) const
    {
        return data == o.data && loopOff == o.loopOff && freq == o.freq && headroom == o.headroom;
    }
};

std::pair<Bytes, Bytes> MakeSfxBank(const std::vector<SoundTuple> &sounds)
{
    Bytes header(Ps2Audio::BANK_HEADER_BYTES, 0);
    WriteU16(header.data() + 0, static_cast<uint16_t>(sounds.size()));
    WriteU16(header.data() + 2, 0);
    Bytes payload;
    for (size_t idx = 0; idx < sounds.size(); ++idx) {
        uint8_t *p = header.data() + 4 + idx * Ps2Audio::BANK_SOUND_ENTRY_BYTES;
        WriteI32(p + 0, static_cast<int32_t>(payload.size()));
        WriteI32(p + 4, sounds[idx].loopOff);
        WriteU16(p + 8, sounds[idx].freq);
        WriteI16(p + 10, sounds[idx].headroom);
        payload.insert(payload.end(), sounds[idx].data.begin(), sounds[idx].data.end());
    }
    return {header, payload};
}

uint32_t EncodeMipsI(uint32_t op, uint32_t rs, uint32_t rt, uint32_t imm)
{
    return ((op & 0x3Fu) << 26) | ((rs & 31u) << 21) | ((rt & 31u) << 16) | (imm & 0xFFFFu);
}

struct SyntheticElfResult {
    Bytes elf;
    Bytes overlay;
    Bytes genTable;
    std::vector<int16_t> plyVals;
    std::vector<int16_t> gfdVals;
    std::vector<Ps2Audio::SpeechContextRow> ctxRows;
};

SyntheticElfResult BuildSyntheticElfAndOverlay(const std::array<int32_t, Ps2Audio::SCRIPT_BANKS_COUNT> &scriptBanks,
                                               int32_t scriptNullBank, int32_t scannerBase, uint16_t plyRows,
                                               uint16_t gfdRows, uint16_t ctxRows,
                                               const std::vector<Ps2Audio::CutsceneEntry> &cutsceneEntries)
{
    SyntheticElfResult res;
    const uint32_t pOffset = 0x100;
    const uint32_t pVaddr = 0x100000;
    Bytes data(0x400, 0);

    auto align16 = [&data]() {
        size_t rem = data.size() & 15u;
        if (rem)
            data.insert(data.end(), 16u - rem, 0);
    };

    // Place gScriptBanksLookup[30] in loaded data and record its virtual address.
    align16();
    uint32_t sblVa = pVaddr + static_cast<uint32_t>(data.size());
    for (int32_t b : scriptBanks)
        AppendI32(data, b);

    // Place gGenSpeechVoiceToBankLookup followed by 16-byte aligned gGenSpeechLookup.
    align16();
    for (size_t i = 0; i < Ps2Audio::GEN_SPEECH_VOICES; ++i)
        AppendI16(data, static_cast<int16_t>(Ps2Audio::GEN_VOICE_BANK_START + i));
    align16();
    res.genTable.assign(Ps2Audio::GEN_SPEECH_ROWS * Ps2Audio::GEN_SPEECH_VOICES * 2, 255);
    res.genTable[0] = 0;
    res.genTable[1] = 2;
    res.genTable[(10 * Ps2Audio::GEN_SPEECH_VOICES + 5) * 2] = 3;
    res.genTable[(10 * Ps2Audio::GEN_SPEECH_VOICES + 5) * 2 + 1] = 7;
    data.insert(data.end(), res.genTable.begin(), res.genTable.end());

    // Place gPlySpeechVoiceToBankLookup followed by 16-byte aligned gPlySpeechLookup.
    align16();
    for (size_t i = 0; i < Ps2Audio::PLY_SPEECH_VOICES; ++i)
        AppendI16(data, static_cast<int16_t>(Ps2Audio::PLY_VOICE_BANK_START + i));
    align16();
    res.plyVals.assign(static_cast<size_t>(plyRows) * Ps2Audio::PLY_SPEECH_VOICES * 2, -1);
    res.plyVals[0] = 0;
    res.plyVals[1] = 1;
    res.plyVals[(static_cast<size_t>(plyRows - 1) * Ps2Audio::PLY_SPEECH_VOICES + 3) * 2] = 2;
    res.plyVals[(static_cast<size_t>(plyRows - 1) * Ps2Audio::PLY_SPEECH_VOICES + 3) * 2 + 1] = 4;
    for (int16_t v : res.plyVals)
        AppendI16(data, v);

    // Place gGfdSpeechVoiceToBankLookup followed by 16-byte aligned gGfdSpeechLookup.
    align16();
    for (size_t i = 0; i < Ps2Audio::GFD_SPEECH_VOICES; ++i)
        AppendI16(data, static_cast<int16_t>(Ps2Audio::GFD_VOICE_BANK_START + i));
    align16();
    res.gfdVals.assign(static_cast<size_t>(gfdRows) * Ps2Audio::GFD_SPEECH_VOICES * 2, -1);
    res.gfdVals[0] = 0;
    res.gfdVals[1] = 5;
    res.gfdVals[(static_cast<size_t>(gfdRows - 1) * Ps2Audio::GFD_SPEECH_VOICES + 2) * 2] = 1;
    res.gfdVals[(static_cast<size_t>(gfdRows - 1) * Ps2Audio::GFD_SPEECH_VOICES + 2) * 2 + 1] = 3;
    for (int16_t v : res.gfdVals)
        AppendI16(data, v);

    // Place gSpeechContextLookup rows terminated by the -1 sentinel row.
    align16();
    for (uint16_t rowIdx = 0; rowIdx < ctxRows; ++rowIdx) {
        Ps2Audio::SpeechContextRow row{};
        if (rowIdx == 0)
            row = {0, -1, -1, -1, -1, -1, 7000, 0};
        else if (rowIdx == 1)
            row = {1, 10, -1, static_cast<int16_t>(plyRows - 1), -1, static_cast<int16_t>(gfdRows - 1), 7000, 0};
        else
            row = {static_cast<int16_t>(rowIdx), 0, -1, 0, -1, 0, 7000, 0};
        res.ctxRows.push_back(row);
        for (int16_t v : row)
            AppendI16(data, v);
    }
    const int16_t sentinel[8] = {-1, -1, -1, -1, -1, -1, -1, 0};
    for (int16_t v : sentinel)
        AppendI16(data, v);

    // Place cutscene name strings and build the matching overlay table.
    align16();
    res.overlay.assign(0x80, 0);
    for (const auto &entry : cutsceneEntries) {
        uint32_t strVa = pVaddr + static_cast<uint32_t>(data.size());
        data.insert(data.end(), entry.name.begin(), entry.name.end());
        data.push_back(0);
        AppendU32(res.overlay, strVa);
        AppendU32(res.overlay, entry.trackId);
    }
    AppendU32(res.overlay, 0);
    AppendU32(res.overlay, 0);

    // Patch MIPS code for GetBankAndSoundFromScriptSlotAudioEvent and scanner banks.
    uint32_t foldedVa = static_cast<uint32_t>(sblVa - 1800u * 4u);
    uint32_t lo = foldedVa & 0xFFFFu;
    uint32_t hi = ((foldedVa + 0x8000u) >> 16) & 0xFFFFu;
    std::vector<uint32_t> codeWords = {
        EncodeMipsI(0x0A, 3, 1, 1800),
        0,
        0,
        EncodeMipsI(0x0A, 3, 1, 2000),
        EncodeMipsI(0x0F, 0, 2, hi),
        EncodeMipsI(0x09, 2, 2, lo),
        0,
        0,
        EncodeMipsI(0x0D, 0, 2, 0xFFFF),
        0,
        EncodeMipsI(0x09, 0, 2, static_cast<uint32_t>(scriptNullBank)),
        0,
        0,
    };
    for (uint32_t k = 0; k < 6; ++k)
        codeWords.push_back(EncodeMipsI(0x09, 0, 4, static_cast<uint32_t>(scannerBase) + k));
    for (size_t i = 0; i < codeWords.size(); ++i)
        WriteU32(data.data() + i * 4, codeWords[i]);

    // Assemble ELF32 header and single PT_LOAD program header.
    res.elf.assign(pOffset, 0);
    res.elf[0] = 0x7F;
    res.elf[1] = 'E';
    res.elf[2] = 'L';
    res.elf[3] = 'F';
    res.elf[4] = 1;
    res.elf[5] = 1;
    res.elf[6] = 1;
    WriteU16(res.elf.data() + 16, 2);
    WriteU16(res.elf.data() + 18, 8);
    WriteU32(res.elf.data() + 20, 1);
    WriteU32(res.elf.data() + 24, pVaddr);
    WriteU32(res.elf.data() + 28, 52);
    WriteU16(res.elf.data() + 40, 52);
    WriteU16(res.elf.data() + 42, 32);
    WriteU16(res.elf.data() + 44, 1);
    WriteU16(res.elf.data() + 46, 40);

    WriteU32(res.elf.data() + 52, 1);
    WriteU32(res.elf.data() + 56, pOffset);
    WriteU32(res.elf.data() + 60, pVaddr);
    WriteU32(res.elf.data() + 64, pVaddr);
    WriteU32(res.elf.data() + 68, static_cast<uint32_t>(data.size()));
    WriteU32(res.elf.data() + 72, static_cast<uint32_t>(data.size()));
    WriteU32(res.elf.data() + 76, 7);
    WriteU32(res.elf.data() + 80, 16);

    res.elf.insert(res.elf.end(), data.begin(), data.end());
    return res;
}

Bytes MakeChannelBlocks(size_t numBlocks, int seed)
{
    Bytes out;
    out.reserve(numBlocks * 16);
    for (size_t blk = 0; blk < numBlocks; ++blk) {
        std::array<int, 28> nibbles{};
        for (size_t n = 0; n < 28; ++n)
            nibbles[n] = static_cast<int>(((blk * 5 + n + static_cast<size_t>(seed)) % 15) - 7);
        Bytes b = MakeAdpcmBlock(8, static_cast<int>((blk + static_cast<size_t>(seed)) % 5), 2, nibbles);
        out.insert(out.end(), b.begin(), b.end());
    }
    return out;
}

void TestSpuAdpcm()
{
    // Silent block decodes to 28 zero samples.
    auto silent = Ps2Audio::DecodeSpuAdpcm(Ps2Audio::SILENT_ADPCM_BLOCK, Ps2Audio::ADPCM_BLOCK_BYTES);
    CHECK(silent.size() == 28);
    CHECK(std::all_of(silent.begin(), silent.end(), [](int16_t s) { return s == 0; }));

    // Filter 0 shift 12 decodes signed nibbles verbatim without prediction.
    std::array<int, 28> nibbles{};
    for (size_t k = 0; k < 28; ++k)
        nibbles[k] = static_cast<int>(k % 15) - 7;
    Bytes blk0 = MakeAdpcmBlock(12, 0, 0, nibbles);
    auto pcm0 = Ps2Audio::DecodeSpuAdpcm(blk0.data(), blk0.size());
    CHECK(pcm0.size() == 28);
    for (size_t k = 0; k < 28; ++k)
        CHECK(pcm0[k] == nibbles[k]);

    // Shift values above 12 clamp to shift 9 per Sony SPU2 hardware behavior.
    std::array<int, 28> threes{};
    threes.fill(3);
    Bytes blkShift9 = MakeAdpcmBlock(9, 0, 0, threes);
    Bytes blkShift15 = MakeAdpcmBlock(15, 0, 0, threes);
    CHECK(Ps2Audio::DecodeSpuAdpcm(blkShift9.data(), blkShift9.size()) ==
          Ps2Audio::DecodeSpuAdpcm(blkShift15.data(), blkShift15.size()));

    // High gain filter 4 with max nibbles clamps cleanly to int16 bounds.
    std::array<int, 28> clipNibbles{};
    for (size_t i = 0; i < 14; ++i)
        clipNibbles[i] = 7;
    for (size_t i = 14; i < 28; ++i)
        clipNibbles[i] = -8;
    Bytes blkClip = MakeAdpcmBlock(0, 4, 0, clipNibbles);
    auto pcmClip = Ps2Audio::DecodeSpuAdpcm(blkClip.data(), blkClip.size());
    CHECK(*std::max_element(pcmClip.begin(), pcmClip.end()) == 32767);
    CHECK(*std::min_element(pcmClip.begin(), pcmClip.end()) == -32768);

    // Correlation detects exact signal, lag, and sign inversion.
    Bytes blocks;
    for (size_t idx = 0; idx < 24; ++idx) {
        std::array<int, 28> nib{};
        for (size_t n = 0; n < 28; ++n)
            nib[n] = static_cast<int>(((idx * 3 + n) % 13) - 6);
        Bytes b = MakeAdpcmBlock(6, static_cast<int>(idx % 5), 2, nib);
        blocks.insert(blocks.end(), b.begin(), b.end());
    }
    auto pcm = Ps2Audio::DecodeSpuAdpcm(blocks.data(), blocks.size());
    auto [corrZero, lagZero] = Ps2Audio::PcmCorrelation(pcm, pcm, 16);
    CHECK(corrZero > 0.9999);
    CHECK(lagZero == 0);

    std::vector<int16_t> shifted(7, 0);
    shifted.insert(shifted.end(), pcm.begin(), pcm.end() - 7);
    auto [corrShift, lagShift] = Ps2Audio::PcmCorrelation(pcm, shifted, 16);
    CHECK(corrShift > 0.99);
    CHECK(lagShift == 7);

    std::vector<int16_t> inverted(pcm.size());
    for (size_t i = 0; i < pcm.size(); ++i)
        inverted[i] = static_cast<int16_t>(-pcm[i]);
    auto [corrInv, lagInv] = Ps2Audio::PcmCorrelation(pcm, inverted, 0);
    CHECK(corrInv < -0.99);
    CHECK(lagInv == 0);
}

void TestStreamConversion()
{
    std::string err;

    // NumStreams=4 spanning two 64 KiB disc frames (4096 + 20 = 4116 blocks per channel).
    const size_t numBlocks = (Ps2Audio::DISC_CHANNEL_CHUNK / 16) + 20;
    const uint32_t chBytes = static_cast<uint32_t>(numBlocks * 16);
    Bytes leftRaw = MakeChannelBlocks(numBlocks, 1);
    Bytes rightRaw = MakeChannelBlocks(numBlocks, 3);

    Bytes header = MakeTrackHeader(
        {{1200, 1}, {2400, 2}, {3600, 33}},
        {{2048, 750, 0}, {2048, 750, 0}, {chBytes, 24000, 0}, {chBytes, 24000, 0}}, 4);

    Bytes frame0;
    frame0.insert(frame0.end(), Ps2Audio::DISC_EQ_SKIP, 0xAA);
    frame0.insert(frame0.end(), leftRaw.begin(), leftRaw.begin() + Ps2Audio::DISC_CHANNEL_CHUNK);
    frame0.insert(frame0.end(), rightRaw.begin(), rightRaw.begin() + Ps2Audio::DISC_CHANNEL_CHUNK);

    Bytes frame1;
    frame1.insert(frame1.end(), Ps2Audio::DISC_EQ_SKIP, 0xBB);
    frame1.insert(frame1.end(), leftRaw.begin() + Ps2Audio::DISC_CHANNEL_CHUNK, leftRaw.end());
    frame1.insert(frame1.end(), Ps2Audio::DISC_CHANNEL_CHUNK - (leftRaw.size() - Ps2Audio::DISC_CHANNEL_CHUNK), 0);
    frame1.insert(frame1.end(), rightRaw.begin() + Ps2Audio::DISC_CHANNEL_CHUNK, rightRaw.end());
    frame1.insert(frame1.end(), Ps2Audio::DISC_CHANNEL_CHUNK - (rightRaw.size() - Ps2Audio::DISC_CHANNEL_CHUNK), 0);

    Bytes discPayload = frame0;
    discPayload.insert(discPayload.end(), frame1.begin(), frame1.end());

    Bytes converted;
    uint32_t payloadBytes = 0;
    CHECK(Ps2Audio::ConvertStreamTrack(header.data(), header.size(), discPayload.data(), discPayload.size(), &converted,
                                       &payloadBytes, &err));
    CHECK(payloadBytes == 16 + chBytes * 2);
    CHECK(converted.size() == Ps2Audio::TRACK_HEADER_BYTES + payloadBytes);
    CHECK(std::equal(header.begin(), header.end(), converted.begin()));

    // Streaming conversion produces byte-identical output.
    MemoryDiscReader memDisc;
    Bytes fullTrack = header;
    fullTrack.insert(fullTrack.end(), discPayload.begin(), discPayload.end());
    memDisc.AddFile("AUDIO/STREAMS/TEST.PAK", fullTrack);
    Bytes streamedOut;
    uint32_t streamedPayload = 0;
    CHECK(Ps2Audio::ConvertStreamTrackStreaming(
        memDisc, "AUDIO/STREAMS/TEST.PAK", 0, static_cast<uint32_t>(discPayload.size()),
        [&streamedOut](const uint8_t *d, size_t n, std::string *) {
            streamedOut.insert(streamedOut.end(), d, d + n);
            return true;
        },
        &streamedPayload, &err));
    CHECK(streamedPayload == payloadBytes);
    CHECK(streamedOut == converted);

    // Verify P2AD header and independent L/R decoding across the 4096-block seam.
    const uint8_t *p2ad = converted.data() + Ps2Audio::TRACK_HEADER_BYTES;
    CHECK(std::memcmp(p2ad, "P2AD", 4) == 0);
    CHECK(ReadU16(p2ad + 4) == 24000);
    CHECK(ReadU16(p2ad + 6) == 2);
    CHECK(ReadU32(p2ad + 8) == numBlocks * 28);
    CHECK(ReadU32(p2ad + 12) == 16);

    Ps2Audio::DecodedP2adStream decoded;
    CHECK(Ps2Audio::DecodeP2adStream(p2ad, payloadBytes, &decoded, 0, numBlocks, &err));
    CHECK(decoded.pcm.size() == 2);
    CHECK(decoded.pcm[0] == Ps2Audio::DecodeSpuAdpcm(leftRaw.data(), leftRaw.size()));
    CHECK(decoded.pcm[1] == Ps2Audio::DecodeSpuAdpcm(rightRaw.data(), rightRaw.size()));

    // NumStreams=2 uses 0x21000 stride and drops inter-frame and trailing 0x1000 padding.
    const size_t ns2Blocks = (Ps2Audio::DISC_CHANNEL_CHUNK / 16) * 2;
    const uint32_t ns2ChBytes = static_cast<uint32_t>(ns2Blocks * 16);
    Bytes left2 = MakeChannelBlocks(ns2Blocks, 2);
    Bytes right2 = MakeChannelBlocks(ns2Blocks, 4);
    Bytes hdr2 = MakeTrackHeader({{500, 1}, {1000, 2}}, {{ns2ChBytes, 24000, 0}, {ns2ChBytes, 24000, 0}}, 2);

    Bytes pay2;
    pay2.insert(pay2.end(), left2.begin(), left2.begin() + Ps2Audio::DISC_CHANNEL_CHUNK);
    pay2.insert(pay2.end(), right2.begin(), right2.begin() + Ps2Audio::DISC_CHANNEL_CHUNK);
    pay2.insert(pay2.end(), 0x1000, 0);
    pay2.insert(pay2.end(), left2.begin() + Ps2Audio::DISC_CHANNEL_CHUNK, left2.end());
    pay2.insert(pay2.end(), right2.begin() + Ps2Audio::DISC_CHANNEL_CHUNK, right2.end());
    pay2.insert(pay2.end(), 0x1000, 0);
    pay2.insert(pay2.end(), 0x1000, 0);

    Bytes conv2;
    uint32_t pb2 = 0;
    CHECK(Ps2Audio::ConvertStreamTrack(hdr2.data(), hdr2.size(), pay2.data(), pay2.size(), &conv2, &pb2, &err));
    CHECK(pb2 == 16 + ns2ChBytes * 2);
    const uint8_t *p2 = conv2.data() + Ps2Audio::TRACK_HEADER_BYTES;
    CHECK(std::memcmp(p2 + 16, left2.data(), 16) == 0);
    CHECK(std::memcmp(p2 + 32, right2.data(), 16) == 0);
    size_t seamOff = 16 + (Ps2Audio::DISC_CHANNEL_CHUNK / 16) * 32;
    CHECK(std::memcmp(p2 + seamOff, left2.data() + Ps2Audio::DISC_CHANNEL_CHUNK, 16) == 0);
    CHECK(std::memcmp(p2 + seamOff + 16, right2.data() + Ps2Audio::DISC_CHANNEL_CHUNK, 16) == 0);

    // Unequal and unaligned channel lengths truncate to min 16-byte block multiple.
    Bytes lSmall = MakeChannelBlocks(6, 1);
    Bytes rSmall = MakeChannelBlocks(5, 2);
    Bytes hdrSmall = MakeTrackHeader(
        {}, {{static_cast<uint32_t>(lSmall.size()), 24000, 0}, {static_cast<uint32_t>(rSmall.size() - 5), 24000, 0}},
        2);
    Bytes frameSmall = lSmall;
    frameSmall.insert(frameSmall.end(), Ps2Audio::DISC_CHANNEL_CHUNK - lSmall.size(), 0);
    frameSmall.insert(frameSmall.end(), rSmall.begin(), rSmall.end());
    frameSmall.insert(frameSmall.end(), Ps2Audio::DISC_CHANNEL_CHUNK - rSmall.size(), 0);

    Bytes convSmall;
    uint32_t pbSmall = 0;
    CHECK(Ps2Audio::ConvertStreamTrack(hdrSmall.data(), hdrSmall.size(), frameSmall.data(), frameSmall.size(),
                                       &convSmall, &pbSmall, &err));
    CHECK(pbSmall == 16 + 128);
    CHECK(ReadU32(convSmall.data() + Ps2Audio::TRACK_HEADER_BYTES + 8) == 112);

    // Mono NumStreams=1 conversion matches verbatim block copy in both memory and streaming modes.
    Bytes monoRaw = MakeChannelBlocks(4, 5);
    Bytes hdrMono = MakeTrackHeader({}, {{static_cast<uint32_t>(monoRaw.size() + 3), 24000, 0}}, 1);
    Bytes monoDisc = monoRaw;
    monoDisc.insert(monoDisc.end(), 16, 0xCC);
    Bytes convMono;
    uint32_t pbMono = 0;
    CHECK(Ps2Audio::ConvertStreamTrack(hdrMono.data(), hdrMono.size(), monoDisc.data(), monoDisc.size(), &convMono,
                                       &pbMono, &err));
    CHECK(pbMono == 16 + 64);
    CHECK(ReadU16(convMono.data() + Ps2Audio::TRACK_HEADER_BYTES + 6) == 1);
    CHECK(std::memcmp(convMono.data() + Ps2Audio::TRACK_HEADER_BYTES + 16, monoRaw.data(), 64) == 0);
}

void TestBankSlotAndGenrl()
{
    std::string err;

    // Strip PS2 slot 0 (46 -> 45), apply capacity bumps, and recompute SRAM addresses.
    const uint16_t numPs2Slots = 46;
    Bytes raw;
    AppendU16(raw, numPs2Slots);
    uint32_t sram = 20496;
    std::vector<uint32_t> origSizes;
    origSizes.push_back(33792);
    for (uint32_t idx = 0; idx < 45; ++idx)
        origSizes.push_back(10000 + idx * 64);
    for (uint32_t nb : origSizes) {
        Bytes slot(Ps2Audio::BANK_SLOT_BYTES, 0);
        WriteU32(slot.data() + 0, sram);
        WriteU32(slot.data() + 4, nb);
        WriteI16(slot.data() + 16, -1);
        raw.insert(raw.end(), slot.begin(), slot.end());
        sram += nb;
    }
    CHECK(raw.size() == 221722);

    Bytes converted;
    CHECK(Ps2Audio::ConvertBankSlotData(raw.data(), raw.size(), {{0, 125856}, {5, 280592}, {17, 40064}}, &converted,
                                        &err));
    CHECK(converted.size() == 216902);
    CHECK(ReadU16(converted.data()) == 45);

    uint32_t expectedSram = 0;
    for (uint32_t pcIdx = 0; pcIdx < 45; ++pcIdx) {
        const uint8_t *slot = converted.data() + 2 + pcIdx * Ps2Audio::BANK_SLOT_BYTES;
        uint32_t gotSram = ReadU32(slot + 0);
        uint32_t gotNb = ReadU32(slot + 4);
        int16_t gotBank = ReadI16(slot + 16);
        CHECK(gotSram == expectedSram);
        CHECK(gotBank == -1);
        uint32_t expectedNb = origSizes[pcIdx + 1];
        if (pcIdx == 0)
            expectedNb = std::max<uint32_t>(expectedNb, 125856);
        else if (pcIdx == 5)
            expectedNb = std::max<uint32_t>(expectedNb, 280592);
        else if (pcIdx == 17)
            expectedNb = std::max<uint32_t>(expectedNb, 40064);
        CHECK(gotNb == expectedNb);
        expectedSram += gotNb;
    }

    // GENRL banks 59, 74, and 143 re-indexing and BANKLKUP integrity.
    auto taggedSound = [](uint32_t bankId, uint32_t sndIdx) -> SoundTuple {
        Bytes block(16, static_cast<uint8_t>(sndIdx & 0xFFu));
        block[0] = static_cast<uint8_t>((bankId + sndIdx) & 0x7Fu);
        block[1] = 0x02;
        Bytes data = block;
        if (sndIdx % 2 == 1)
            data.insert(data.end(), block.begin(), block.end());
        return {data, (sndIdx % 3 == 0) ? ((data.size() > 16) ? 16 : 0) : -1,
                static_cast<uint16_t>(10000 + sndIdx * 50),
                static_cast<int16_t>((sndIdx * 17) % 1000)};
    };

    std::map<uint32_t, std::vector<SoundTuple>> srcBanks;
    for (uint32_t k = 0; k < 4; ++k)
        srcBanks[58].push_back(taggedSound(58, k));
    for (uint32_t k = 0; k < 26; ++k)
        srcBanks[59].push_back(taggedSound(59, k));
    for (uint32_t k = 0; k < 12; ++k)
        srcBanks[74].push_back(taggedSound(74, k));
    for (uint32_t k = 0; k < 85; ++k)
        srcBanks[143].push_back(taggedSound(143, k));
    for (uint32_t k = 0; k < 3; ++k)
        srcBanks[144].push_back(taggedSound(144, k));

    Bytes packBuf;
    std::vector<Ps2Audio::LookupEntry> bankEntries(150, {0, 0, 0});
    for (const auto &kv : srcBanks) {
        auto [hdr, pay] = MakeSfxBank(kv.second);
        bankEntries[kv.first] = {1, static_cast<uint32_t>(packBuf.size()), static_cast<uint32_t>(pay.size())};
        packBuf.insert(packBuf.end(), hdr.begin(), hdr.end());
        packBuf.insert(packBuf.end(), pay.begin(), pay.end());
    }

    MemoryDiscReader memDisc;
    memDisc.AddFile("AUDIO/SFX/GENRL01.PAK", packBuf);
    Bytes outBytes;
    std::vector<Ps2Audio::LookupEntry> updated;
    std::map<uint32_t, uint32_t> newSizes;
    CHECK(Ps2Audio::RebuildGenrlPack(
        memDisc, "AUDIO/SFX/GENRL01.PAK", bankEntries, 1,
        [&outBytes](const uint8_t *d, size_t n, std::string *) {
            outBytes.insert(outBytes.end(), d, d + n);
            return true;
        },
        &updated, &newSizes, &err));

    uint32_t cursor = 0;
    for (const auto &kv : srcBanks) {
        const auto &e = updated[kv.first];
        CHECK(e.packFile == 1);
        CHECK(e.fileOffset == cursor);
        cursor += static_cast<uint32_t>(Ps2Audio::BANK_HEADER_BYTES) + e.numBytes;
    }
    CHECK(cursor == outBytes.size());

    auto readOutBank = [&](uint32_t bid) -> std::vector<SoundTuple> {
        const auto &e = updated[bid];
        const uint8_t *hdr = outBytes.data() + e.fileOffset;
        const uint8_t *pay = hdr + Ps2Audio::BANK_HEADER_BYTES;
        uint16_t ns = ReadU16(hdr);
        std::vector<SoundTuple> out;
        for (uint16_t k = 0; k < ns; ++k) {
            const uint8_t *m = hdr + 4 + k * Ps2Audio::BANK_SOUND_ENTRY_BYTES;
            int32_t so = ReadI32(m + 0);
            int32_t lp = ReadI32(m + 4);
            uint16_t fr = ReadU16(m + 8);
            int16_t hr = ReadI16(m + 10);
            int32_t eo = (k + 1 < ns) ? ReadI32(hdr + 4 + (k + 1) * Ps2Audio::BANK_SOUND_ENTRY_BYTES)
                                      : static_cast<int32_t>(e.numBytes);
            out.push_back({Bytes(pay + so, pay + eo), lp, fr, hr});
        }
        return out;
    };

    const SoundTuple silentTuple{Bytes(Ps2Audio::SILENT_ADPCM_BLOCK, Ps2Audio::SILENT_ADPCM_BLOCK + 16), -1,
                                 Ps2Audio::SILENT_SOUND_FREQ, 0};

    CHECK(readOutBank(58) == srcBanks[58]);
    CHECK(readOutBank(144) == srcBanks[144]);

    auto out59 = readOutBank(59);
    CHECK(out59.size() == 31);
    for (size_t i = 0; i < 3; ++i)
        CHECK(out59[i] == srcBanks[59][i]);
    CHECK(out59[3] == srcBanks[59][4]);
    for (size_t i = 0; i < 4; ++i)
        CHECK(out59[4 + i] == srcBanks[59][5 + i]);
    for (size_t i = 0; i < 11; ++i)
        CHECK(out59[9 + i] == srcBanks[59][9 + i]);
    for (size_t i = 0; i < 6; ++i)
        CHECK(out59[23 + i] == srcBanks[59][20 + i]);
    CHECK(out59[29] == srcBanks[59][3]);
    CHECK(out59[30] == srcBanks[59][3]);
    for (size_t d : {8u, 20u, 21u, 22u})
        CHECK(out59[d] == silentTuple);
    CHECK(newSizes[59] == updated[59].numBytes);

    auto out74 = readOutBank(74);
    CHECK(out74.size() == 14);
    for (size_t i = 0; i < 12; ++i)
        CHECK(out74[i] == srcBanks[74][i]);
    CHECK(out74[12] == silentTuple);
    CHECK(out74[13] == silentTuple);

    auto out143 = readOutBank(143);
    CHECK(out143.size() == 89);
    for (size_t i = 0; i < 54; ++i)
        CHECK(out143[i] == srcBanks[143][i]);
    for (size_t i = 0; i < 23; ++i)
        CHECK(out143[55 + i] == srcBanks[143][54 + i]);
    for (size_t i = 0; i < 8; ++i)
        CHECK(out143[81 + i] == srcBanks[143][77 + i]);
    for (size_t d : {54u, 78u, 79u, 80u})
        CHECK(out143[d] == silentTuple);
}

void TestElfScannerAndConfig()
{
    std::string err;

    const std::array<int32_t, Ps2Audio::SCRIPT_BANKS_COUNT> scriptBanks = {
        323, 320, 281, 159, 310, 159, 302, 249, 159, 296, 346, 295, 314, 258, 251,
        159, 159, 317, 324, 298, 306, 334, 321, 322, 285, 279, 325, 292, 344, 345,
    };
    const std::vector<Ps2Audio::CutsceneEntry> cutEntries = {
        {"BCESAR2", 626}, {"GARAG1B", 691}, {"GARAG1C", 692},
        {"GARAG3A", 690}, {"TRUTH_1", 757}, {"TRUTH_2", 758},
    };
    auto synth = BuildSyntheticElfAndOverlay(scriptBanks, 159, 357, 107, 116, 354, cutEntries);

    std::vector<Ps2Audio::ElfSegment> segments;
    CHECK(Ps2Audio::ParseElfSegments(synth.elf.data(), synth.elf.size(), &segments, &err));

    std::array<int32_t, Ps2Audio::SCRIPT_BANKS_COUNT> foundBanks{};
    int32_t foundNull = 0;
    CHECK(Ps2Audio::ScanScriptBanksAndNull(synth.elf.data(), synth.elf.size(), segments, &foundBanks, &foundNull, true,
                                           147, 364, &err));
    CHECK(foundBanks == scriptBanks);
    CHECK(foundNull == 159);

    std::vector<uint16_t> bankCounts(710, 20);
    std::vector<uint8_t> bankPacks(710, 1);
    for (size_t bid = 147; bid < 365; ++bid)
        bankPacks[bid] = 3;
    for (size_t k = 0; k < Ps2Audio::SCANNER_BANK_SOUND_COUNTS.size(); ++k)
        bankCounts[357 + k] = Ps2Audio::SCANNER_BANK_SOUND_COUNTS[k];

    int32_t foundScanner = 0;
    CHECK(Ps2Audio::FindScannerBankBase(bankCounts, bankPacks, 3, &foundScanner, synth.elf.data(), synth.elf.size(),
                                        &segments, &err));
    CHECK(foundScanner == 357);

    Ps2Audio::SpeechTables speech;
    CHECK(Ps2Audio::ScanSpeechTables(synth.elf.data(), synth.elf.size(), &speech, &err));
    CHECK(speech.plyRows == 107);
    CHECK(speech.gfdRows == 116);
    CHECK(speech.ctxRows == 354);
    CHECK(speech.genSpeechLookup == synth.genTable);
    CHECK(speech.plySpeechLookup == synth.plyVals);
    CHECK(speech.gfdSpeechLookup == synth.gfdVals);
    CHECK(speech.speechContextLookup == synth.ctxRows);

    // Bounds check passes for valid tables and rejects an out-of-bounds sound index.
    CHECK(Ps2Audio::ValidateSpeechBounds(speech, bankCounts, &err));
    auto badCounts = bankCounts;
    badCounts[Ps2Audio::GEN_VOICE_BANK_START + 5] = 5;
    CHECK(!Ps2Audio::ValidateSpeechBounds(speech, badCounts, &err));

    // Verify PS2AUDIO.DAT exact size (65,814 B) and full round-trip fidelity.
    Ps2Audio::Ps2AudioConfig cfg;
    cfg.flags = Ps2Audio::PS2A_FLAG_SFX_ADPCM | Ps2Audio::PS2A_FLAG_STREAMS_ADPCM;
    cfg.scriptNullBank = foundNull;
    cfg.scannerBankBase = foundScanner;
    cfg.removedCtxIds = {117, 239, 284, 287, 290};
    cfg.scriptBanksLookup = foundBanks;
    cfg.genSpeechLookup = speech.genSpeechLookup;
    cfg.plyRows = speech.plyRows;
    cfg.plySpeechLookup = speech.plySpeechLookup;
    cfg.gfdRows = speech.gfdRows;
    cfg.gfdSpeechLookup = speech.gfdSpeechLookup;
    cfg.ctxRows = speech.ctxRows;
    cfg.speechContextLookup = speech.speechContextLookup;

    Bytes blob;
    CHECK(Ps2Audio::SerializePs2AudioDat(cfg, &blob, &err));
    CHECK(blob.size() == 65814);
    CHECK(std::memcmp(blob.data(), "PS2A", 4) == 0);
    Ps2Audio::Ps2AudioConfig parsed;
    CHECK(Ps2Audio::ParsePs2AudioDat(blob.data(), blob.size(), &parsed, &err));
    CHECK(parsed == cfg);

    // Cutscene table extraction and permutation map.
    std::vector<Ps2Audio::CutsceneEntry> ps2Cuts;
    CHECK(Ps2Audio::ScanCutsceneTable(synth.elf.data(), synth.elf.size(), segments, synth.overlay.data(),
                                      synth.overlay.size(), 1922, &ps2Cuts, &err));
    std::map<std::string, uint32_t> pcMap = {
        {"bcesar2", 626}, {"garag1b", 690}, {"garag1c", 691},
        {"garag3a", 692}, {"truth_1", 758}, {"truth_2", 757},
    };
    std::map<uint32_t, uint32_t> perm;
    CHECK(Ps2Audio::BuildCutscenePermutation(ps2Cuts, pcMap, &perm, &err));
    std::map<uint32_t, uint32_t> expectedPerm = {{690, 691}, {691, 692}, {692, 690}, {757, 758}, {758, 757}};
    CHECK(perm == expectedPerm);

    // SYSTEM.CNF, EVENTVOL.DAT, and pack name tables.
    const std::string cnf = "BOOT2 = cdrom0:\\SLES_525.41;1\r\nVER = 2.01\r\nVMODE = PAL\r\n";
    std::string bootFile;
    CHECK(Ps2Audio::ParseSystemCnfBootFile(reinterpret_cast<const uint8_t *>(cnf.data()), cnf.size(), &bootFile, &err));
    CHECK(bootFile == "SLES_525.41");

    Bytes evIn(46080);
    for (size_t i = 0; i < evIn.size(); ++i)
        evIn[i] = static_cast<uint8_t>(i & 0xFFu);
    Bytes evOut;
    CHECK(Ps2Audio::ConvertEventVolData(evIn.data(), evIn.size(), &evOut, &err));
    CHECK(evOut.size() == 45401);

    const std::vector<std::string> pakNames = {"FEET",   "GENRL",  "PAIN_A", "SCRIPT", "SPC_EA",
                                               "SPC_FA", "SPC_GA", "SPC_NA", "SPC_PA"};
    Bytes pakBlob;
    CHECK(Ps2Audio::SerializePakFilesDat(pakNames, &pakBlob, &err));
    CHECK(pakBlob.size() == 468);
    std::vector<std::string> parsedPakNames;
    CHECK(Ps2Audio::ParsePackNames(pakBlob.data(), pakBlob.size(), Ps2Audio::PAK_FILE_ENTRY_BYTES, &parsedPakNames,
                                   &err));
    CHECK(parsedPakNames == pakNames);

    const std::vector<std::string> strmNames = {"AA", "ADVERTS", "AMBIENCE", "BEATS", "CH", "CO", "CR", "CUTSCENE"};
    Bytes strmBlob;
    CHECK(Ps2Audio::SerializeStrmPaksDat(strmNames, &strmBlob, &err));
    CHECK(strmBlob.size() == 128);
    std::vector<std::string> parsedStrmNames;
    CHECK(Ps2Audio::ParsePackNames(strmBlob.data(), strmBlob.size(), Ps2Audio::STRM_PAK_ENTRY_BYTES, &parsedStrmNames,
                                   &err));
    CHECK(parsedStrmNames == strmNames);

    // DeriveRemovedContextIds with and without explicit candidate IDs.
    std::vector<Ps2Audio::SpeechContextRow> pcCtx = {
        {0, -1, -1, -1, -1, -1, 7000, 0}, {1, 5, -1, 0, -1, -1, 7000, 0},  {2, -1, -1, 1, -1, -1, 2500, 0},
        {3, 6, 1, -1, 2, -1, 7000, 0},    {4, -1, -1, -1, -1, 3, 7000, 0}, {5, 7, 2, -1, 3, -1, 7000, 0},
    };
    std::vector<Ps2Audio::SpeechContextRow> ps2Ctx = {
        {0, -1, -1, -1, -1, -1, 7000, 0},
        {1, 5, -1, 0, -1, -1, 7000, 0},
        {2, 6, 1, -1, 2, -1, 7000, 0},
        {3, 7, 2, -1, 3, -1, 7000, 0},
    };
    std::vector<int16_t> cands = {2, 4};
    std::vector<int16_t> remWithCands;
    std::vector<int16_t> remFallback;
    CHECK(Ps2Audio::DeriveRemovedContextIds(pcCtx, ps2Ctx, &remWithCands, &cands, &err));
    CHECK(remWithCands == cands);
    CHECK(Ps2Audio::DeriveRemovedContextIds(pcCtx, ps2Ctx, &remFallback, nullptr, &err));
    CHECK(remFallback == cands);
}

void TestEndToEndSyntheticConvertAudio()
{
    std::string err;

    const std::array<int32_t, Ps2Audio::SCRIPT_BANKS_COUNT> scriptBanks = {
        323, 320, 281, 159, 310, 159, 302, 249, 159, 296, 346, 295, 314, 258, 251,
        159, 159, 317, 324, 298, 306, 334, 321, 322, 285, 279, 325, 292, 344, 345,
    };
    const std::vector<Ps2Audio::CutsceneEntry> cutEntries = {
        {"BCESAR2", 0}, {"GARAG1B", 2}, {"GARAG1C", 3}, {"GARAG3A", 1},
    };
    auto synth = BuildSyntheticElfAndOverlay(scriptBanks, 159, 357, 107, 116, 354, cutEntries);

    // Build minimal synthetic SFX packs and BANKLKUP.
    const std::vector<std::string> sfxNames = {"FEET",   "GENRL",  "PAIN_A", "SCRIPT", "SPC_EA",
                                               "SPC_FA", "SPC_GA", "SPC_NA", "SPC_PA"};
    std::map<std::string, Bytes> pakBytes;
    std::vector<Ps2Audio::LookupEntry> bankEntries;
    const SoundTuple silentSnd{Bytes(Ps2Audio::SILENT_ADPCM_BLOCK, Ps2Audio::SILENT_ADPCM_BLOCK + 16), -1, 12000, 0};

    for (uint32_t bid = 0; bid < 710; ++bid) {
        uint8_t pidx = 0;
        size_t ns = 1;
        if (bid < 7) {
            pidx = 0;
            ns = 1;
        } else if (bid < 144) {
            pidx = 1;
            ns = (bid == 59) ? 26 : (bid == 74) ? 12 : (bid == 143) ? 85 : 1;
        } else if (bid < 147) {
            pidx = 2;
            ns = 1;
        } else if (bid < 365) {
            pidx = 3;
            ns = (bid >= 357 && bid < 363) ? Ps2Audio::SCANNER_BANK_SOUND_COUNTS[bid - 357] : 1;
        } else if (bid < 411) {
            pidx = 4;
            ns = 1;
        } else if (bid < 429) {
            pidx = 5;
            ns = 10;
        } else if (bid < 638) {
            pidx = 6;
            ns = 10;
        } else if (bid < 690) {
            pidx = 7;
            ns = 1;
        } else {
            pidx = 8;
            ns = 10;
        }
        Bytes &buf = pakBytes[sfxNames[pidx]];
        uint32_t off = static_cast<uint32_t>(buf.size());
        auto [hdr, pay] = MakeSfxBank(std::vector<SoundTuple>(ns, silentSnd));
        buf.insert(buf.end(), hdr.begin(), hdr.end());
        buf.insert(buf.end(), pay.begin(), pay.end());
        bankEntries.push_back({pidx, off, static_cast<uint32_t>(pay.size())});
    }

    // Build 46-slot BANKSLOT.DAT and 45,403-byte EVENTVOL.DAT.
    Bytes bankSlot;
    AppendU16(bankSlot, 46);
    uint32_t sram = 20496;
    for (int i = 0; i < 46; ++i) {
        Bytes slot(Ps2Audio::BANK_SLOT_BYTES, 0);
        WriteU32(slot.data() + 0, sram);
        WriteU32(slot.data() + 4, 2048);
        WriteI16(slot.data() + 16, -1);
        bankSlot.insert(bankSlot.end(), slot.begin(), slot.end());
        sram += 2048;
    }
    Bytes eventVol(45403);
    for (size_t i = 0; i < eventVol.size(); ++i)
        eventVol[i] = static_cast<uint8_t>(i & 0x7Fu);

    // Build 4 synthetic stream tracks in CUTSCENE (NumStreams=4 and NumStreams=2).
    const std::vector<std::string> strmNames = {"CUTSCENE"};
    Bytes cutPak;
    std::vector<Ps2Audio::LookupEntry> trakEntries;
    for (uint32_t tid = 0; tid < 4; ++tid) {
        int16_t ns = (tid == 0) ? 4 : 2;
        std::array<int, 28> lNib{};
        std::array<int, 28> rNib{};
        lNib.fill(static_cast<int>(tid + 1));
        rNib.fill(-static_cast<int>(tid + 1));
        Bytes lBlk = MakeAdpcmBlock(8, 1, 2, lNib);
        lBlk.insert(lBlk.end(), lBlk.begin(), lBlk.end());
        Bytes rBlk = MakeAdpcmBlock(8, 2, 2, rNib);
        rBlk.insert(rBlk.end(), rBlk.begin(), rBlk.end());

        Bytes hdr;
        Bytes frame;
        if (ns == 4) {
            hdr = MakeTrackHeader(
                {{static_cast<int32_t>(100 * (tid + 1)), 1}},
                {{2048, 750, 0},
                 {2048, 750, 0},
                 {static_cast<uint32_t>(lBlk.size()), 24000, 0},
                 {static_cast<uint32_t>(rBlk.size()), 24000, 0}},
                4);
            frame.insert(frame.end(), Ps2Audio::DISC_EQ_SKIP, 0x55);
            frame.insert(frame.end(), lBlk.begin(), lBlk.end());
            frame.insert(frame.end(), Ps2Audio::DISC_CHANNEL_CHUNK - lBlk.size(), 0);
            frame.insert(frame.end(), rBlk.begin(), rBlk.end());
            frame.insert(frame.end(), Ps2Audio::DISC_CHANNEL_CHUNK - rBlk.size(), 0);
        } else {
            hdr = MakeTrackHeader(
                {{static_cast<int32_t>(100 * (tid + 1)), 2}},
                {{static_cast<uint32_t>(lBlk.size()), 24000, 0}, {static_cast<uint32_t>(rBlk.size()), 24000, 0}}, 2);
            frame.insert(frame.end(), lBlk.begin(), lBlk.end());
            frame.insert(frame.end(), Ps2Audio::DISC_CHANNEL_CHUNK - lBlk.size(), 0);
            frame.insert(frame.end(), rBlk.begin(), rBlk.end());
            frame.insert(frame.end(), Ps2Audio::DISC_CHANNEL_CHUNK - rBlk.size(), 0);
            frame.insert(frame.end(), 0x1000, 0);
        }
        trakEntries.push_back({0, static_cast<uint32_t>(cutPak.size()), static_cast<uint32_t>(frame.size())});
        cutPak.insert(cutPak.end(), hdr.begin(), hdr.end());
        cutPak.insert(cutPak.end(), frame.begin(), frame.end());
    }

    Bytes pakFilesDat;
    Bytes strmPaksDat;
    CHECK(Ps2Audio::SerializePakFilesDat(sfxNames, &pakFilesDat, &err));
    CHECK(Ps2Audio::SerializeStrmPaksDat(strmNames, &strmPaksDat, &err));

    // Populate a non-thread-safe DiscReader to exercise both serial and locked-parallel execution.
    MemoryDiscReader memDisc(false);
    const std::string cnf = "BOOT2 = cdrom0:\\SLUS_999.99;1\r\nVER = 3.00\r\n";
    memDisc.AddFile("SYSTEM.CNF", Bytes(cnf.begin(), cnf.end()));
    memDisc.AddFile("SLUS_999.99", synth.elf);
    memDisc.AddFile("CUTSCENE.NM", synth.overlay);
    memDisc.AddFile("AUDIO/CONFIG/PAKFILES.DAT", pakFilesDat);
    memDisc.AddFile("AUDIO/CONFIG/STRMPAKS.DAT", strmPaksDat);
    memDisc.AddFile("AUDIO/CONFIG/BANKLKUP.DAT", Ps2Audio::SerializeLookupTable(bankEntries));
    memDisc.AddFile("AUDIO/CONFIG/BANKSLOT.DAT", bankSlot);
    memDisc.AddFile("AUDIO/CONFIG/TRAKLKUP.DAT", Ps2Audio::SerializeLookupTable(trakEntries));
    memDisc.AddFile("AUDIO/CONFIG/EVENTVOL.DAT", eventVol);
    memDisc.AddFile("AUDIO/STREAMS/CUTSCENE.PAK", cutPak);
    for (const auto &kv : pakBytes)
        memDisc.AddFile("AUDIO/SFX/" + kv.first + "01.PAK", kv.second);

    // Also verify CallbackDiscReader adapter delegates every method cleanly.
    Ps2Audio::CallbackDiscReader cbDisc(
        [&memDisc](const std::string &p) { return memDisc.HasFile(p); },
        [&memDisc](const std::string &p, uint64_t *s, std::string *e) { return memDisc.FileSize(p, s, e); },
        [&memDisc](const std::string &p, Bytes *o, std::string *e) { return memDisc.ReadFile(p, o, e); },
        [&memDisc](const std::string &p, uint64_t off, size_t len, uint8_t *dst, std::string *e) {
            return memDisc.ReadRange(p, off, len, dst, e);
        },
        false);

    const std::map<std::string, uint32_t> synthPcCutMap = {
        {"bcesar2", 0}, {"garag1b", 1}, {"garag1c", 2}, {"garag3a", 3},
    };
    const std::vector<int16_t> emptyCands;

    namespace fs = std::filesystem;
    std::random_device rd;
    const uint64_t nonce =
        (static_cast<uint64_t>(rd()) << 32) ^
        static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    const fs::path tmpRoot = fs::temp_directory_path() / ("gtasa_ps2_audio_test_" + std::to_string(nonce));
    std::error_code ec;
    fs::remove_all(tmpRoot, ec);
    fs::create_directories(tmpRoot, ec);

    // Run full conversion with multiple worker threads and progress callback.
    Ps2Audio::Options opts;
    opts.outputDir = (tmpRoot / "full").string();
    opts.jobs = 4;
    opts.pcSpeechContextRows = &synth.ctxRows;
    opts.pcRemovedContextCandidates = &emptyCands;
    opts.pcCutsceneMap = &synthPcCutMap;
    uint32_t progressEvents = 0;
    opts.onProgress = [&progressEvents](const Ps2Audio::Progress &) { ++progressEvents; };

    Ps2Audio::Summary summary;
    CHECK(Ps2Audio::ConvertAudio(cbDisc, opts, &summary, &err));
    CHECK(progressEvents == 11);
    CHECK(summary.bootElf == "SLUS_999.99");
    CHECK(summary.cutsceneOverlay == "CUTSCENE.NM");
    CHECK(summary.ps2AudioBytes == 65814);
    CHECK(summary.tracksConverted == 4);
    CHECK(summary.scriptNullBank == 159);
    CHECK(summary.scannerBankBase == 357);
    const std::map<uint32_t, uint32_t> expectedPerm = {{1, 2}, {2, 3}, {3, 1}};
    CHECK(summary.cutscenePermutation == expectedPerm);
    CHECK(summary.configSizes.size() == 7);
    CHECK(summary.sfxSizes.size() == 9);
    CHECK(summary.streamSizes.size() == 1);

    const fs::path cfgDir = tmpRoot / "full" / "audio" / "CONFIG";
    CHECK(fs::file_size(cfgDir / "EventVol.dat") == 45401);
    CHECK(fs::file_size(cfgDir / "BankSlot.dat") == 216902);
    CHECK(fs::file_size(cfgDir / "PS2AUDIO.DAT") == 65814);

    // Verify permuted TrakLkup.dat points PC track 1 (GARAG1B) to PS2 track 2's data.
    Bytes outTrakRaw = ReadWholeFile(cfgDir / "TrakLkup.dat");
    std::vector<Ps2Audio::LookupEntry> outTraks;
    CHECK(Ps2Audio::ParseLookupTable(outTrakRaw.data(), outTrakRaw.size(), "TrakLkup.dat", &outTraks, &err));
    CHECK(outTraks.size() == 4);
    Bytes outPak = ReadWholeFile(tmpRoot / "full" / "audio" / "streams" / "CUTSCENE");
    CHECK(outTraks[1].numBytes == 16 + 2 * 32);
    int32_t beatTime = ReadI32(outPak.data() + outTraks[1].fileOffset);
    int32_t beatType = ReadI32(outPak.data() + outTraks[1].fileOffset + 4);
    CHECK(beatTime == 300);
    CHECK(beatType == 2);

    // Skipping SFX writes still computes identical BankLkup.dat and BankSlot.dat.
    Ps2Audio::Options cfgOnlyOpts = opts;
    cfgOnlyOpts.outputDir = (tmpRoot / "cfgonly").string();
    cfgOnlyOpts.convertSfx = false;
    cfgOnlyOpts.convertStreams = false;
    cfgOnlyOpts.onProgress = nullptr;
    Ps2Audio::Summary cfgOnlySummary;
    CHECK(Ps2Audio::ConvertAudio(memDisc, cfgOnlyOpts, &cfgOnlySummary, &err));
    CHECK(cfgOnlySummary.sfxSizes.empty());
    CHECK(cfgOnlySummary.streamSizes.empty());
    CHECK(ReadWholeFile(tmpRoot / "cfgonly" / "audio" / "CONFIG" / "BankLkup.dat") ==
          ReadWholeFile(cfgDir / "BankLkup.dat"));
    CHECK(ReadWholeFile(tmpRoot / "cfgonly" / "audio" / "CONFIG" / "BankSlot.dat") ==
          ReadWholeFile(cfgDir / "BankSlot.dat"));

    // Verify cancellation stops conversion cleanly.
    std::atomic<bool> cancelFlag{true};
    Ps2Audio::Options cancelOpts = cfgOnlyOpts;
    cancelOpts.outputDir = (tmpRoot / "cancelled").string();
    cancelOpts.cancel = &cancelFlag;
    Ps2Audio::Summary cancelSummary;
    CHECK(!Ps2Audio::ConvertAudio(memDisc, cancelOpts, &cancelSummary, &err));
    CHECK(cancelSummary.cancelled);

    fs::remove_all(tmpRoot, ec);
}

void TestBuiltinPcReferenceTables()
{
    CHECK(Ps2Audio::DefaultPcSpeechContextRows().size() == 359);
    const std::vector<int16_t> expectedMuffled = {117, 239, 284, 287, 290};
    CHECK(Ps2Audio::DefaultPcMuffledContextIds() == expectedMuffled);
    const auto &cutMap = Ps2Audio::DefaultPcCutsceneMap();
    CHECK(cutMap.size() == 151);
    CHECK(cutMap.at("bcesar2") == 626);
    CHECK(cutMap.at("garag1b") == 690);
    CHECK(cutMap.at("truth_1") == 758);
    CHECK(cutMap.at("zero_4") == 766);
}

void TestAudioHardening()
{
    std::string err;

    // ParsePackNames rejects traversal, separators, dots, and whitespace while accepting safe names.
    {
        const std::vector<std::string> badNames = {"../EVIL", "A/B", "A\\B", "A:B", "BAD.PAK!", "A B", ""};
        for (const std::string &bad : badNames) {
            Bytes entry(Ps2Audio::PAK_FILE_ENTRY_BYTES, 0);
            std::memcpy(entry.data(), bad.data(), std::min<size_t>(bad.size(), 9));
            std::vector<std::string> parsed;
            CHECK(!Ps2Audio::ParsePackNames(entry.data(), entry.size(), Ps2Audio::PAK_FILE_ENTRY_BYTES, &parsed, &err));
        }

        Bytes goodEntry(Ps2Audio::STRM_PAK_ENTRY_BYTES, 0);
        std::memcpy(goodEntry.data(), "TEST_1-A", 8);
        std::vector<std::string> parsed;
        CHECK(Ps2Audio::ParsePackNames(goodEntry.data(), goodEntry.size(), Ps2Audio::STRM_PAK_ENTRY_BYTES, &parsed,
                                       &err));
        CHECK(parsed.size() == 1 && parsed[0] == "TEST_1-A");

        // Reject case-insensitive duplicate pack names.
        Bytes dupPaks(Ps2Audio::PAK_FILE_ENTRY_BYTES * 2, 0);
        std::memcpy(dupPaks.data(), "GENRL", 5);
        std::memcpy(dupPaks.data() + Ps2Audio::PAK_FILE_ENTRY_BYTES, "genrl", 5);
        CHECK(!Ps2Audio::ParsePackNames(dupPaks.data(), dupPaks.size(), Ps2Audio::PAK_FILE_ENTRY_BYTES, &parsed, &err));
    }

    // ConvertStreamTrack rejects uint32 overflows, invalid sample rates, and truncated payloads before resizing.
    {
        const Bytes tinyPayload(64, 0);
        Bytes outTrack;
        uint32_t outPayloadBytes = 0;

        // Stereo chBytes * 2 + 16 overflows uint32 and totalFrames overflows uint32.
        Bytes hdrOverflowStereo = MakeTrackHeader({}, {{0x80000000u, 24000, 0}, {0x80000000u, 24000, 0}}, 2);
        CHECK(!Ps2Audio::ConvertStreamTrack(hdrOverflowStereo.data(), hdrOverflowStereo.size(), tinyPayload.data(),
                                            tinyPayload.size(), &outTrack, &outPayloadBytes, &err));
        CHECK(outTrack.empty());

        // Mono totalFrames = (0x924924A0 / 16) * 28 > UINT32_MAX.
        Bytes hdrOverflowFrames = MakeTrackHeader({}, {{0x924924A0u, 24000, 0}}, 1);
        CHECK(!Ps2Audio::ConvertStreamTrack(hdrOverflowFrames.data(), hdrOverflowFrames.size(), tinyPayload.data(),
                                            tinyPayload.size(), &outTrack, &outPayloadBytes, &err));
        CHECK(outTrack.empty());

        // Mono payloadBytes = 0xFFFFFFF0 + 16 overflows uint32.
        Bytes hdrOverflowMono = MakeTrackHeader({}, {{0xFFFFFFF0u, 24000, 0}}, 1);
        CHECK(!Ps2Audio::ConvertStreamTrack(hdrOverflowMono.data(), hdrOverflowMono.size(), tinyPayload.data(),
                                            tinyPayload.size(), &outTrack, &outPayloadBytes, &err));
        CHECK(outTrack.empty());

        // Sample rate above 48000 Hz, below 8000 Hz, or equal to 0 is rejected; 0 frames is rejected.
        Bytes hdrBadRate = MakeTrackHeader({}, {{64u, 48001u, 0}}, 1);
        CHECK(!Ps2Audio::ConvertStreamTrack(hdrBadRate.data(), hdrBadRate.size(), tinyPayload.data(),
                                            tinyPayload.size(), &outTrack, &outPayloadBytes, &err));
        Bytes hdrLowRate = MakeTrackHeader({}, {{64u, 4000u, 0}}, 1);
        CHECK(!Ps2Audio::ConvertStreamTrack(hdrLowRate.data(), hdrLowRate.size(), tinyPayload.data(),
                                            tinyPayload.size(), &outTrack, &outPayloadBytes, &err));
        Bytes hdrZeroRate = MakeTrackHeader({}, {{64u, 0u, 0}}, 1);
        CHECK(!Ps2Audio::ConvertStreamTrack(hdrZeroRate.data(), hdrZeroRate.size(), tinyPayload.data(),
                                            tinyPayload.size(), &outTrack, &outPayloadBytes, &err));
        Bytes hdrZeroFrames = MakeTrackHeader({}, {{8u, 24000u, 0}}, 1);
        CHECK(!Ps2Audio::ConvertStreamTrack(hdrZeroFrames.data(), hdrZeroFrames.size(), tinyPayload.data(),
                                            tinyPayload.size(), &outTrack, &outPayloadBytes, &err));

        // Large valid-range length with tiny payload fails before allocating outTrack.
        Bytes hdrTrunc = MakeTrackHeader({}, {{0x01000000u, 24000, 0}}, 1);
        CHECK(!Ps2Audio::ConvertStreamTrack(hdrTrunc.data(), hdrTrunc.size(), tinyPayload.data(), tinyPayload.size(),
                                            &outTrack, &outPayloadBytes, &err));
        CHECK(outTrack.empty());

        // Streaming conversion rejects truncated track before writing any bytes.
        MemoryDiscReader memDisc;
        Bytes trackBlob = hdrTrunc;
        trackBlob.insert(trackBlob.end(), tinyPayload.begin(), tinyPayload.end());
        memDisc.AddFile("AUDIO/STREAMS/TRUNC.PAK", trackBlob);
        size_t bytesWritten = 0;
        CHECK(!Ps2Audio::ConvertStreamTrackStreaming(
            memDisc, "AUDIO/STREAMS/TRUNC.PAK", 0, static_cast<uint32_t>(tinyPayload.size()),
            [&bytesWritten](const uint8_t *, size_t n, std::string *) {
                bytesWritten += n;
                return true;
            },
            &outPayloadBytes, &err));
        CHECK(bytesWritten == 0);
    }

    // PS2AUDIO.DAT capacity invariants reject oversized speech row counts and invalid bank bases.
    {
        Ps2Audio::Ps2AudioConfig cfg;
        cfg.scriptNullBank = 159;
        cfg.scannerBankBase = 357;
        cfg.genSpeechLookup.assign(Ps2Audio::GEN_SPEECH_ROWS * Ps2Audio::GEN_SPEECH_VOICES * 2, 0xFF);
        cfg.plyRows = static_cast<uint16_t>(Ps2Audio::PS2A_PLY_MAX_ROWS + 1);
        cfg.plySpeechLookup.assign(static_cast<size_t>(cfg.plyRows) * Ps2Audio::PLY_SPEECH_VOICES * 2, -1);
        cfg.gfdRows = 1;
        cfg.gfdSpeechLookup.assign(Ps2Audio::GFD_SPEECH_VOICES * 2, -1);
        cfg.ctxRows = 1;
        cfg.speechContextLookup.push_back({0, -1, -1, -1, -1, -1, 7000, 0});

        Bytes blob;
        CHECK(!Ps2Audio::SerializePs2AudioDat(cfg, &blob, &err));

        cfg.plyRows = 1;
        cfg.plySpeechLookup.assign(Ps2Audio::PLY_SPEECH_VOICES * 2, -1);
        cfg.removedCtxIds = {0, 0};
        CHECK(!Ps2Audio::SerializePs2AudioDat(cfg, &blob, &err));

        cfg.removedCtxIds = {0};
        CHECK(Ps2Audio::SerializePs2AudioDat(cfg, &blob, &err));
        // Corrupt ctxRows in header beyond PS2A_CTX_MAX_ROWS and verify ParsePs2AudioDat rejects it.
        WriteU16(blob.data() + 28, static_cast<uint16_t>(Ps2Audio::PS2A_CTX_MAX_ROWS + 1));
        Ps2Audio::Ps2AudioConfig parsed;
        CHECK(!Ps2Audio::ParsePs2AudioDat(blob.data(), blob.size(), &parsed, &err));
    }

    // RebuildGenrlPack rejects bank spans that exceed the pack file size.
    {
        MemoryDiscReader memDisc;
        memDisc.AddFile("AUDIO/SFX/GENRL01.PAK", Bytes(128, 0));
        std::vector<Ps2Audio::LookupEntry> badBanks = {{1, 0, 1024}};
        std::vector<Ps2Audio::LookupEntry> updated;
        std::map<uint32_t, uint32_t> newSizes;
        CHECK(!Ps2Audio::RebuildGenrlPack(
            memDisc, "AUDIO/SFX/GENRL01.PAK", badBanks, 1,
            [](const uint8_t *, size_t, std::string *) { return true; }, &updated, &newSizes, &err));
    }

    // Speech structural validator checks pair sentinels, all 5 columns, pain caps, and raw/translated ID <= 360.
    {
        Ps2Audio::Ps2AudioConfig base;
        base.scriptNullBank = 159;
        base.scannerBankBase = 357;
        base.genSpeechLookup.assign(Ps2Audio::GEN_SPEECH_ROWS * Ps2Audio::GEN_SPEECH_VOICES * 2, 0xFF);
        base.plyRows = 4;
        base.plySpeechLookup.assign(4 * Ps2Audio::PLY_SPEECH_VOICES * 2, -1);
        base.gfdRows = 4;
        base.gfdSpeechLookup.assign(4 * Ps2Audio::GFD_SPEECH_VOICES * 2, -1);
        base.ctxRows = 1;
        base.speechContextLookup = {{0, -1, -1, -1, -1, -1, 7000, 0}};

        Bytes blob;
        CHECK(Ps2Audio::SerializePs2AudioDat(base, &blob, &err));

        // Half-sentinel (-1, 0) in plySpeechLookup rejected.
        auto badPly = base;
        badPly.plySpeechLookup[0] = -1;
        badPly.plySpeechLookup[1] = 0;
        CHECK(!Ps2Audio::SerializePs2AudioDat(badPly, &blob, &err));

        // Out-of-range EMG (>= 34) and GNG (>= 112) columns rejected.
        auto badEmg = base;
        badEmg.speechContextLookup = {{0, -1, 34, -1, -1, -1, 7000, 0}};
        CHECK(!Ps2Audio::SerializePs2AudioDat(badEmg, &blob, &err));

        auto badGng = base;
        badGng.speechContextLookup = {{0, -1, -1, -1, 112, -1, 7000, 0}};
        CHECK(!Ps2Audio::SerializePs2AudioDat(badGng, &blob, &err));

        // Pain row (translated ID 340..358) with column >= 22 rejected.
        auto badPain = base;
        badPain.speechContextLookup = {{340, 22, -1, -1, -1, -1, 7000, 0}};
        CHECK(!Ps2Audio::SerializePs2AudioDat(badPain, &blob, &err));

        // Raw context ID > 360 rejected.
        auto badId = base;
        badId.speechContextLookup = {{361, -1, -1, -1, -1, -1, 7000, 0}};
        CHECK(!Ps2Audio::SerializePs2AudioDat(badId, &blob, &err));
    }

    // ConvertBankSlotData rejects > 60 output slots and SRAM uint32 overflow.
    {
        Bytes tooManySlots;
        AppendU16(tooManySlots, 62);
        tooManySlots.insert(tooManySlots.end(), 62u * Ps2Audio::BANK_SLOT_BYTES, 0);
        Bytes out;
        CHECK(!Ps2Audio::ConvertBankSlotData(tooManySlots.data(), tooManySlots.size(), {}, &out, &err));

        Bytes overflowSlots;
        AppendU16(overflowSlots, 3);
        for (int i = 0; i < 3; ++i) {
            Bytes slot(Ps2Audio::BANK_SLOT_BYTES, 0);
            WriteU32(slot.data() + 4, 0x90000000u);
            overflowSlots.insert(overflowSlots.end(), slot.begin(), slot.end());
        }
        CHECK(!Ps2Audio::ConvertBankSlotData(overflowSlots.data(), overflowSlots.size(), {}, &out, &err));
    }

    // DeriveRemovedContextIds enforces uniqueness, ignores repeatMs, and validates fallback alignment.
    {
        std::vector<Ps2Audio::SpeechContextRow> pcDup = {
            {0, -1, -1, -1, -1, -1, 7000, 0},
            {0, -1, -1, -1, -1, -1, 7000, 0},
        };
        std::vector<Ps2Audio::SpeechContextRow> ps2One = {{0, -1, -1, -1, -1, -1, 7000, 0}};
        std::vector<int16_t> removed;
        CHECK(!Ps2Audio::DeriveRemovedContextIds(pcDup, ps2One, &removed, nullptr, &err));

        // Differing repeatMs (column 6) still aligns cleanly in fallback mode.
        std::vector<Ps2Audio::SpeechContextRow> pcRep = {
            {0, 1, -1, -1, -1, -1, 7000, 0},
            {1, 2, -1, -1, -1, -1, 2500, 0},
            {2, 3, -1, -1, -1, -1, 9000, 0},
        };
        std::vector<Ps2Audio::SpeechContextRow> ps2Rep = {
            {0, 1, -1, -1, -1, -1, 1000, 0},
            {1, 3, -1, -1, -1, -1, 1000, 0},
        };
        CHECK(Ps2Audio::DeriveRemovedContextIds(pcRep, ps2Rep, &removed, nullptr, &err));
        CHECK(removed.size() == 1 && removed[0] == 1);

        // Structurally incompatible fallback is rejected.
        std::vector<Ps2Audio::SpeechContextRow> ps2Mismatch = {
            {0, 99, -1, -1, -1, -1, 7000, 0},
            {1, 88, -1, -1, -1, -1, 7000, 0},
        };
        CHECK(!Ps2Audio::DeriveRemovedContextIds(pcRep, ps2Mismatch, &removed, nullptr, &err));
    }

    // ParseSystemCnfBootFile uses strict key matching and ExtractPs2AudioMetadata honors cancellation.
    {
        std::string boot;
        const std::string badCnf = "FOOBOOT2 = cdrom0:\\SLUS_209.46;1\r\n";
        CHECK(!Ps2Audio::ParseSystemCnfBootFile(reinterpret_cast<const uint8_t *>(badCnf.data()), badCnf.size(), &boot,
                                                &err));

        MemoryDiscReader emptyDisc;
        std::atomic<bool> cancel{true};
        Ps2Audio::AudioMetadata meta;
        CHECK(!Ps2Audio::ExtractPs2AudioMetadata(emptyDisc, &meta,
                                                 Ps2Audio::PS2A_FLAG_SFX_ADPCM | Ps2Audio::PS2A_FLAG_STREAMS_ADPCM,
                                                 nullptr, nullptr, nullptr, &err, &cancel));
        CHECK(err.find("cancelled") != std::string::npos);
    }

    // PS2AUDIO.DAT validation enforces flags, bank ID bounds, speech lookup limits, context columns, and sorted removed IDs.
    {
        Ps2Audio::Ps2AudioConfig baseCfg;
        baseCfg.flags = Ps2Audio::PS2A_FLAG_SFX_ADPCM | Ps2Audio::PS2A_FLAG_STREAMS_ADPCM;
        baseCfg.scriptNullBank = 10;
        baseCfg.scannerBankBase = 20;
        baseCfg.scriptBanksLookup.fill(-1);
        baseCfg.genSpeechLookup.assign(Ps2Audio::GEN_SPEECH_ROWS * Ps2Audio::GEN_SPEECH_VOICES * 2, 255);
        // Retail sentinel (255, 6) stays valid.
        baseCfg.genSpeechLookup[(20 * Ps2Audio::GEN_SPEECH_VOICES + 106) * 2] = 255;
        baseCfg.genSpeechLookup[(20 * Ps2Audio::GEN_SPEECH_VOICES + 106) * 2 + 1] = 6;
        baseCfg.plyRows = 1;
        baseCfg.plySpeechLookup.assign(Ps2Audio::PLY_SPEECH_VOICES * 2, -1);
        baseCfg.gfdRows = 1;
        baseCfg.gfdSpeechLookup.assign(Ps2Audio::GFD_SPEECH_VOICES * 2, -1);
        baseCfg.ctxRows = 1;
        baseCfg.speechContextLookup = {{0, 0, -1, -1, -1, -1, 7000, 0}};

        Bytes dat;
        CHECK(Ps2Audio::SerializePs2AudioDat(baseCfg, &dat, &err));
        Ps2Audio::Ps2AudioConfig parsed;
        CHECK(Ps2Audio::ParsePs2AudioDat(dat.data(), dat.size(), &parsed, &err));

        auto bad = baseCfg;
        bad.flags = 0x04u;
        CHECK(!Ps2Audio::SerializePs2AudioDat(bad, &dat, &err));
        bad = baseCfg;
        bad.scriptNullBank = 32768;
        CHECK(!Ps2Audio::SerializePs2AudioDat(bad, &dat, &err));
        bad = baseCfg;
        bad.scannerBankBase = 32763;
        CHECK(!Ps2Audio::SerializePs2AudioDat(bad, &dat, &err));
        bad = baseCfg;
        bad.scriptBanksLookup[0] = 32768;
        CHECK(!Ps2Audio::SerializePs2AudioDat(bad, &dat, &err));
        bad = baseCfg;
        bad.genSpeechLookup[0] = 0;
        bad.genSpeechLookup[1] = 255;
        CHECK(!Ps2Audio::SerializePs2AudioDat(bad, &dat, &err));
        bad = baseCfg;
        bad.plySpeechLookup[0] = 0;
        bad.plySpeechLookup[1] = 400;
        CHECK(!Ps2Audio::SerializePs2AudioDat(bad, &dat, &err));
        bad = baseCfg;
        bad.gfdSpeechLookup[0] = 0;
        bad.gfdSpeechLookup[1] = 400;
        CHECK(!Ps2Audio::SerializePs2AudioDat(bad, &dat, &err));
        bad = baseCfg;
        bad.speechContextLookup[0][6] = -1;
        CHECK(!Ps2Audio::SerializePs2AudioDat(bad, &dat, &err));
        bad = baseCfg;
        bad.speechContextLookup[0][7] = 2;
        CHECK(!Ps2Audio::SerializePs2AudioDat(bad, &dat, &err));
        bad = baseCfg;
        bad.ctxRows = 3;
        bad.speechContextLookup = {
            {0, -1, -1, -1, -1, -1, 7000, 0},
            {1, -1, -1, -1, -1, -1, 7000, 0},
            {2, -1, -1, -1, -1, -1, 7000, 0},
        };
        bad.removedCtxIds = {2, 1};
        CHECK(!Ps2Audio::SerializePs2AudioDat(bad, &dat, &err));
    }

    // ReindexSfxBank enforces 16-byte alignment, freq > 0, and valid loopOff; ParsePackNames uppercases.
    {
        Bytes hdr(Ps2Audio::BANK_HEADER_BYTES, 0);
        WriteU16(hdr.data(), 1);
        WriteI32(hdr.data() + 4, 0);
        WriteI32(hdr.data() + 8, -1);
        WriteU16(hdr.data() + 12, 22050);
        Bytes outH, outP;
        CHECK(!Ps2Audio::ReindexSfxBank(hdr.data(), hdr.size(), Bytes(15, 0).data(), 15, {0}, 1,
                                        &outH, &outP, &err));
        WriteU16(hdr.data() + 12, 0);
        CHECK(!Ps2Audio::ReindexSfxBank(hdr.data(), hdr.size(), Bytes(16, 0).data(), 16, {0}, 1,
                                        &outH, &outP, &err));
        WriteU16(hdr.data() + 12, 22050);
        WriteI32(hdr.data() + 8, 16);  // loopOff >= sndLen
        CHECK(!Ps2Audio::ReindexSfxBank(hdr.data(), hdr.size(), Bytes(16, 0).data(), 16, {0}, 1,
                                        &outH, &outP, &err));
        WriteI32(hdr.data() + 8, 8);  // loopOff not 16-byte aligned
        CHECK(!Ps2Audio::ReindexSfxBank(hdr.data(), hdr.size(), Bytes(16, 0).data(), 16, {0}, 1,
                                        &outH, &outP, &err));

        Bytes pakTbl(Ps2Audio::PAK_FILE_ENTRY_BYTES, 0);
        std::memcpy(pakTbl.data(), "genrl", 5);
        std::vector<std::string> names;
        CHECK(Ps2Audio::ParsePackNames(pakTbl.data(), pakTbl.size(), Ps2Audio::PAK_FILE_ENTRY_BYTES,
                                       &names, &err));
        CHECK(names.size() == 1 && names[0] == "GENRL");
    }

    // DecodeSpuAdpcm resets predictor state and emits silence on SPU2 terminator blocks.
    {
        Bytes term(32, 0);
        term[0] = 0x00u;
        term[1] = 0x07u;
        std::memset(term.data() + 2, 0x77u, 14);
        auto pcm = Ps2Audio::DecodeSpuAdpcm(term.data(), term.size(), 1, 1234, -567);
        CHECK(pcm.size() == Ps2Audio::ADPCM_BLOCK_SAMPLES);
        bool allZero = true;
        for (int16_t s : pcm) {
            if (s != 0)
                allZero = false;
        }
        CHECK(allZero);
    }
}

}  // namespace

int main()
{
    TestSpuAdpcm();
    TestStreamConversion();
    TestBankSlotAndGenrl();
    TestElfScannerAndConfig();
    TestEndToEndSyntheticConvertAudio();
    TestBuiltinPcReferenceTables();
    TestAudioHardening();

    if (gFailures > 0) {
        std::fprintf(stderr, "ps2_audio_test: %d check(s) failed\n", gFailures);
        return 1;
    }
    std::printf("ps2_audio_test: all checks passed\n");
    return 0;
}
