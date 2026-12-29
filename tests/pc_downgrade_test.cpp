#include "pc_downgrade/jojodiff.h"
#include "pc_downgrade/pc_downgrade.h"
#include "pc_downgrade/zip_reader.h"
#include "utf8_path.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace {

namespace fs = std::filesystem;

int gFailures = 0;

#define CHECK(condition)                                                                                               \
    do {                                                                                                               \
        if (!(condition)) {                                                                                            \
            std::fprintf(stderr, "%s:%d: FAILED: %s\n", __FILE__, __LINE__, #condition);                               \
            gFailures++;                                                                                               \
        }                                                                                                              \
    } while (0)

using Bytes = std::vector<uint8_t>;

Bytes ToBytes(const std::string &s)
{
    return Bytes(s.begin(), s.end());
}

std::string PathStr(const fs::path &p)
{
    return PathUtil::SafePathString(p);
}

std::string ToString(const Bytes &b)
{
    return std::string(b.begin(), b.end());
}

void PutLe16(Bytes &out, uint16_t v)
{
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
}

void PutLe32(Bytes &out, uint32_t v)
{
    for (int i = 0; i < 4; i++)
        out.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFFu));
}

void PutLe64(Bytes &out, uint64_t v)
{
    for (int i = 0; i < 8; i++)
        out.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFFu));
}

class BitWriter {
public:
    void WriteBits(uint32_t value, int bits)
    {
        for (int i = 0; i < bits; i++) {
            cur_ |= static_cast<uint8_t>(((value >> i) & 1u) << bitPos_);
            bitPos_++;
            if (bitPos_ == 8) {
                out_.push_back(cur_);
                cur_ = 0;
                bitPos_ = 0;
            }
        }
    }

    void WriteMsbCode(uint32_t code, int bits)
    {
        for (int i = bits - 1; i >= 0; i--)
            WriteBits((code >> i) & 1u, 1);
    }

    void AlignToByte()
    {
        if (bitPos_ > 0) {
            out_.push_back(cur_);
            cur_ = 0;
            bitPos_ = 0;
        }
    }

    void WriteBytesAligned(const uint8_t *data, size_t len)
    {
        AlignToByte();
        out_.insert(out_.end(), data, data + len);
    }

    Bytes Finish()
    {
        AlignToByte();
        return out_;
    }

private:
    Bytes out_;
    uint8_t cur_ = 0;
    int bitPos_ = 0;
};

void WriteFixedLitLen(BitWriter &bw, uint16_t sym)
{
    if (sym <= 143u) {
        bw.WriteMsbCode(48u + sym, 8);
    } else if (sym <= 255u) {
        bw.WriteMsbCode(400u + (sym - 144u), 9);
    } else if (sym <= 279u) {
        bw.WriteMsbCode(sym - 256u, 7);
    } else {
        bw.WriteMsbCode(192u + (sym - 280u), 8);
    }
}

void WriteFixedDist(BitWriter &bw, uint16_t distSym)
{
    bw.WriteMsbCode(distSym, 5);
}

// Encodes arbitrary bytes using a Fixed Huffman block with optional simple RLE back-references.
Bytes DeflateFixedEncode(const Bytes &data)
{
    BitWriter bw;
    bw.WriteBits(1u, 1);  // BFINAL = 1
    bw.WriteBits(1u, 2);  // BTYPE = 01 (Fixed Huffman)

    size_t i = 0;
    while (i < data.size()) {
        // Emit an LZ77 distance-1 run whenever at least 4 identical consecutive bytes occur.
        if (i > 0 && data[i] == data[i - 1]) {
            size_t run = 1;
            while (i + run < data.size() && data[i + run] == data[i - 1] && run < 10u)
                run++;
            if (run >= 3u) {
                WriteFixedLitLen(bw, static_cast<uint16_t>(257u + (run - 3u)));
                WriteFixedDist(bw, 0u);  // distance = 1
                i += run;
                continue;
            }
        }
        WriteFixedLitLen(bw, data[i]);
        i++;
    }
    WriteFixedLitLen(bw, 256u);  // EOB
    return bw.Finish();
}

struct ZipEntrySpec {
    std::string name;
    Bytes data;
    uint16_t method = ZipReader::METHOD_STORE;
    bool useDataDescriptor = false;
    bool useZip64 = false;
    bool overrideCompressed = false;
    Bytes rawCompressed;
    bool overrideCrc = false;
    uint32_t forcedCrc = 0;
    bool overrideUncompressedSize = false;
    uint64_t forcedUncompressedSize = 0;
    uint16_t extraFlags = 0;
};

Bytes BuildZip(const std::vector<ZipEntrySpec> &specs)
{
    Bytes archive;
    struct WrittenEntry {
        const ZipEntrySpec *spec = nullptr;
        uint32_t crc = 0;
        uint64_t compSize = 0;
        uint64_t uncompSize = 0;
        uint64_t lfhOffset = 0;
        uint16_t flags = 0;
    };

    std::vector<WrittenEntry> written;
    bool anyZip64 = false;

    for (const auto &spec : specs) {
        WrittenEntry we;
        we.spec = &spec;
        we.lfhOffset = archive.size();
        we.crc = spec.overrideCrc ? spec.forcedCrc
                                  : ZipReader::ComputeCrc32(spec.data.data(), spec.data.size());
        we.uncompSize = spec.overrideUncompressedSize ? spec.forcedUncompressedSize : spec.data.size();
        we.flags = spec.extraFlags | (spec.useDataDescriptor ? 0x0008u : 0u);

        Bytes payload;
        if (spec.overrideCompressed) {
            payload = spec.rawCompressed;
        } else if (spec.method == ZipReader::METHOD_DEFLATE) {
            payload = DeflateFixedEncode(spec.data);
        } else {
            payload = spec.data;
        }
        we.compSize = payload.size();
        if (spec.useZip64)
            anyZip64 = true;

        // Local file header
        PutLe32(archive, 0x04034B50u);
        PutLe16(archive, spec.useZip64 ? 45u : 20u);
        PutLe16(archive, we.flags);
        PutLe16(archive, spec.method);
        PutLe16(archive, 0u);
        PutLe16(archive, 0u);
        PutLe32(archive, spec.useDataDescriptor ? 0u : we.crc);
        PutLe32(archive, spec.useDataDescriptor ? 0u : static_cast<uint32_t>(we.compSize));
        PutLe32(archive, spec.useDataDescriptor ? 0u : static_cast<uint32_t>(we.uncompSize));
        PutLe16(archive, static_cast<uint16_t>(spec.name.size()));
        PutLe16(archive, 0u);
        archive.insert(archive.end(), spec.name.begin(), spec.name.end());
        archive.insert(archive.end(), payload.begin(), payload.end());

        if (spec.useDataDescriptor) {
            PutLe32(archive, 0x08074B50u);
            PutLe32(archive, we.crc);
            PutLe32(archive, static_cast<uint32_t>(we.compSize));
            PutLe32(archive, static_cast<uint32_t>(we.uncompSize));
        }
        written.push_back(we);
    }

    uint64_t cdOffset = archive.size();
    for (const auto &we : written) {
        Bytes extra;
        if (we.spec->useZip64) {
            PutLe16(extra, 0x0001u);
            PutLe16(extra, 24u);
            PutLe64(extra, we.uncompSize);
            PutLe64(extra, we.compSize);
            PutLe64(extra, we.lfhOffset);
        }

        PutLe32(archive, 0x02014B50u);
        PutLe16(archive, we.spec->useZip64 ? 45u : 20u);
        PutLe16(archive, we.spec->useZip64 ? 45u : 20u);
        PutLe16(archive, we.flags);
        PutLe16(archive, we.spec->method);
        PutLe16(archive, 0u);
        PutLe16(archive, 0u);
        PutLe32(archive, we.crc);
        PutLe32(archive, we.spec->useZip64 ? 0xFFFFFFFFu : static_cast<uint32_t>(we.compSize));
        PutLe32(archive, we.spec->useZip64 ? 0xFFFFFFFFu : static_cast<uint32_t>(we.uncompSize));
        PutLe16(archive, static_cast<uint16_t>(we.spec->name.size()));
        PutLe16(archive, static_cast<uint16_t>(extra.size()));
        PutLe16(archive, 0u);
        PutLe16(archive, 0u);
        PutLe16(archive, 0u);
        PutLe32(archive, 0u);
        PutLe32(archive, we.spec->useZip64 ? 0xFFFFFFFFu : static_cast<uint32_t>(we.lfhOffset));
        archive.insert(archive.end(), we.spec->name.begin(), we.spec->name.end());
        archive.insert(archive.end(), extra.begin(), extra.end());
    }
    uint64_t cdSize = archive.size() - cdOffset;

    if (anyZip64) {
        uint64_t z64EocdOffset = archive.size();
        PutLe32(archive, 0x06064B50u);
        PutLe64(archive, 44u);
        PutLe16(archive, 45u);
        PutLe16(archive, 45u);
        PutLe32(archive, 0u);
        PutLe32(archive, 0u);
        PutLe64(archive, written.size());
        PutLe64(archive, written.size());
        PutLe64(archive, cdSize);
        PutLe64(archive, cdOffset);

        PutLe32(archive, 0x07064B50u);
        PutLe32(archive, 0u);
        PutLe64(archive, z64EocdOffset);
        PutLe32(archive, 1u);
    }

    // EOCD
    PutLe32(archive, 0x06054B50u);
    PutLe16(archive, 0u);
    PutLe16(archive, 0u);
    PutLe16(archive, anyZip64 ? 0xFFFFu : static_cast<uint16_t>(written.size()));
    PutLe16(archive, anyZip64 ? 0xFFFFu : static_cast<uint16_t>(written.size()));
    PutLe32(archive, anyZip64 ? 0xFFFFFFFFu : static_cast<uint32_t>(cdSize));
    PutLe32(archive, anyZip64 ? 0xFFFFFFFFu : static_cast<uint32_t>(cdOffset));
    PutLe16(archive, 0u);
    return archive;
}

class TempDir {
public:
    explicit TempDir(const std::string &tag)
    {
        static std::atomic<int> counter(0);
        int id = counter.fetch_add(1);
        std::random_device rd;
        const uint64_t nonce =
            (static_cast<uint64_t>(rd()) << 32) ^
            static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
        path_ = fs::temp_directory_path() /
                ("gtasa_pc_downgrade_test_" + tag + "_" + std::to_string(nonce) + "_" + std::to_string(id));
        std::error_code ec;
        fs::remove_all(path_, ec);
        fs::create_directories(path_, ec);
    }

    ~TempDir()
    {
        std::error_code ec;
        fs::remove_all(path_, ec);
    }

    const fs::path &Path() const { return path_; }

private:
    fs::path path_;
};

void WriteFile(const fs::path &root, const std::string &rel, const Bytes &content)
{
    fs::path full = root / fs::path(rel);
    std::error_code ec;
    fs::create_directories(full.parent_path(), ec);
    std::ofstream f(full, std::ios::binary | std::ios::trunc);
    CHECK(f.good());
    if (!content.empty())
        f.write(reinterpret_cast<const char *>(content.data()), static_cast<std::streamsize>(content.size()));
    f.close();
    CHECK(f.good());
}

Bytes ReadFile(const fs::path &path)
{
    std::ifstream f(path, std::ios::binary);
    CHECK(f.good());
    return Bytes((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

std::map<std::string, std::string> SnapshotDir(const fs::path &root)
{
    std::map<std::string, std::string> snap;
    for (const auto &entry : fs::recursive_directory_iterator(root)) {
        if (entry.is_directory())
            continue;
        std::string rel = fs::relative(entry.path(), root).generic_string();
        Bytes data = ReadFile(entry.path());
        snap[rel] = PcDowngrade::Sha256Hex(data.data(), data.size());
    }
    return snap;
}

// --- JojoDiff Helpers ---

Bytes EncodeJojoLen(int64_t n)
{
    if (n >= 1 && n <= 252)
        return {static_cast<uint8_t>(n - 1)};
    if (n >= 253 && n <= 508)
        return {252u, static_cast<uint8_t>(n - 253)};
    if (n >= 0 && n <= 65535) {
        return {253u, static_cast<uint8_t>((n >> 8) & 0xFF), static_cast<uint8_t>(n & 0xFF)};
    }
    if (n >= 0 && n <= static_cast<int64_t>(0xFFFFFFFFu)) {
        return {
            254u,
            static_cast<uint8_t>((n >> 24) & 0xFF),
            static_cast<uint8_t>((n >> 16) & 0xFF),
            static_cast<uint8_t>((n >> 8) & 0xFF),
            static_cast<uint8_t>(n & 0xFF),
        };
    }
    Bytes b(9);
    b[0] = 255u;
    uint64_t u = static_cast<uint64_t>(n);
    for (int i = 0; i < 8; i++)
        b[1 + i] = static_cast<uint8_t>((u >> (56 - 8 * i)) & 0xFFu);
    return b;
}

void AppendOp(Bytes &dst, uint8_t op, int64_t n)
{
    dst.push_back(JojoDiff::OP_ESC);
    dst.push_back(op);
    Bytes enc = EncodeJojoLen(n);
    dst.insert(dst.end(), enc.begin(), enc.end());
}

void AppendEscaped(Bytes &dst, const Bytes &raw)
{
    for (uint8_t b : raw) {
        dst.push_back(b);
        if (b == JojoDiff::OP_ESC)
            dst.push_back(JojoDiff::OP_ESC);
    }
}

Bytes BuildPatchEqlModIns(int64_t eqlPrefix, const Bytes &modBytes, const Bytes &insBytes)
{
    Bytes out;
    if (eqlPrefix > 0)
        AppendOp(out, JojoDiff::OP_EQL, eqlPrefix);
    if (!modBytes.empty()) {
        out.push_back(JojoDiff::OP_ESC);
        out.push_back(JojoDiff::OP_MOD);
        AppendEscaped(out, modBytes);
    }
    if (!insBytes.empty()) {
        out.push_back(JojoDiff::OP_ESC);
        out.push_back(JojoDiff::OP_INS);
        AppendEscaped(out, insBytes);
    }
    return out;
}

// --- Test Suites ---

void TestJojoDiffOpcodesAndErrors()
{
    std::printf("  [TEST] JojoDiff opcodes, escapes, varints, large buffers, errors...\n");

    // 1. All core opcodes + pre-seek reset + trailing ESC at EOF.
    {
        Bytes src = ToBytes("0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ");
        Bytes patch;
        AppendOp(patch, JojoDiff::OP_EQL, 4);
        patch.push_back(JojoDiff::OP_ESC);
        patch.push_back(JojoDiff::OP_INS);
        Bytes ins = ToBytes("+++");
        patch.insert(patch.end(), ins.begin(), ins.end());
        patch.push_back(JojoDiff::OP_ESC);
        patch.push_back(JojoDiff::OP_MOD);
        Bytes mod = ToBytes("abc");
        patch.insert(patch.end(), mod.begin(), mod.end());
        AppendOp(patch, JojoDiff::OP_EQL, 3);
        AppendOp(patch, JojoDiff::OP_DEL, 6);
        AppendOp(patch, JojoDiff::OP_EQL, 3);
        AppendOp(patch, JojoDiff::OP_BKT, 9);
        AppendOp(patch, JojoDiff::OP_EQL, 4);
        patch.push_back(JojoDiff::OP_ESC);  // trailing ESC

        JojoDiff::MemoryRandomReader srcReader(src.data(), src.size());
        int64_t pos = 0;
        std::string err;
        CHECK(srcReader.Seek(12, JojoDiff::SeekOrigin::Start, &pos, &err));
        CHECK(pos == 12);

        JojoDiff::MemoryReader patchReader(patch.data(), patch.size());
        Bytes out;
        JojoDiff::VectorWriter writer(&out);
        CHECK(JojoDiff::Apply(&srcReader, &patchReader, &writer, &err));
        CHECK(ToString(out) == "0123+++abc789GHIABCD");
    }

    // 2. Deferred MOD skip variants: DEL, BKT, BKT == modSkip, INS -> EQL.
    {
        Bytes src = ToBytes("ABCDEFGHIJ");
        Bytes patch = {JojoDiff::OP_ESC, JojoDiff::OP_MOD, 'x', 'y'};
        AppendOp(patch, JojoDiff::OP_DEL, 3);
        AppendOp(patch, JojoDiff::OP_EQL, 5);
        Bytes out;
        std::string err;
        CHECK(JojoDiff::ApplyMemory(src.data(), src.size(), patch.data(), patch.size(), &out, &err));
        CHECK(ToString(out) == "xyFGHIJ");
    }
    {
        Bytes src = ToBytes("ABCDEFGHIJ");
        Bytes patch;
        AppendOp(patch, JojoDiff::OP_EQL, 2);
        patch.insert(patch.end(), {JojoDiff::OP_ESC, JojoDiff::OP_MOD, 'x', 'y', 'z'});
        AppendOp(patch, JojoDiff::OP_BKT, 4);
        AppendOp(patch, JojoDiff::OP_EQL, 3);
        Bytes out;
        std::string err;
        CHECK(JojoDiff::ApplyMemory(src.data(), src.size(), patch.data(), patch.size(), &out, &err));
        CHECK(ToString(out) == "ABxyzBCD");
    }
    {
        Bytes src = ToBytes("ABCDEF");
        Bytes patch = {JojoDiff::OP_ESC, JojoDiff::OP_MOD, '1', '2', '3'};
        AppendOp(patch, JojoDiff::OP_BKT, 3);
        AppendOp(patch, JojoDiff::OP_EQL, 3);
        Bytes out;
        std::string err;
        CHECK(JojoDiff::ApplyMemory(src.data(), src.size(), patch.data(), patch.size(), &out, &err));
        CHECK(ToString(out) == "123ABC");
    }
    {
        Bytes src = ToBytes("ABCDEF");
        Bytes patch = {
            JojoDiff::OP_ESC, JojoDiff::OP_MOD, '1', '2',
            JojoDiff::OP_ESC, JojoDiff::OP_INS, '!', '!',
        };
        AppendOp(patch, JojoDiff::OP_EQL, 4);
        Bytes out;
        std::string err;
        CHECK(JojoDiff::ApplyMemory(src.data(), src.size(), patch.data(), patch.size(), &out, &err));
        CHECK(ToString(out) == "12!!CDEF");
    }

    // 3. Escape sequences in INS, MOD, and non-data modes.
    {
        Bytes src = ToBytes("0123456789");
        Bytes patch = {
            JojoDiff::OP_ESC, JojoDiff::OP_INS,
            JojoDiff::OP_ESC, JojoDiff::OP_ESC,
            JojoDiff::OP_ESC, 0x00u,
            JojoDiff::OP_ESC, 0xA1u,
            JojoDiff::OP_ESC, 0xA8u,
            JojoDiff::OP_ESC, JojoDiff::OP_ESC, JojoDiff::OP_EQL,
        };
        AppendOp(patch, JojoDiff::OP_EQL, 2);
        Bytes out;
        std::string err;
        CHECK(JojoDiff::ApplyMemory(src.data(), src.size(), patch.data(), patch.size(), &out, &err));
        Bytes want = {
            JojoDiff::OP_ESC, JojoDiff::OP_ESC, 0x00u, JojoDiff::OP_ESC, 0xA1u,
            JojoDiff::OP_ESC, 0xA8u, JojoDiff::OP_ESC, JojoDiff::OP_EQL, '0', '1',
        };
        CHECK(out == want);
    }
    {
        Bytes src = ToBytes("0123456789");
        Bytes patch = {
            JojoDiff::OP_ESC, JojoDiff::OP_MOD,
            JojoDiff::OP_ESC, JojoDiff::OP_ESC,
            JojoDiff::OP_ESC, 0x42u,
            'Z',
        };
        AppendOp(patch, JojoDiff::OP_EQL, 3);
        Bytes out;
        std::string err;
        CHECK(JojoDiff::ApplyMemory(src.data(), src.size(), patch.data(), patch.size(), &out, &err));
        Bytes want = {JojoDiff::OP_ESC, JojoDiff::OP_ESC, 0x42u, 'Z', '4', '5', '6'};
        CHECK(out == want);
    }
    {
        Bytes src = ToBytes("0123456789");
        Bytes patch = {'X', 'Y', JojoDiff::OP_ESC, JojoDiff::OP_ESC, JojoDiff::OP_ESC, 0x11u};
        AppendOp(patch, JojoDiff::OP_EQL, 3);
        patch.insert(patch.end(), {'Q', JojoDiff::OP_ESC, JojoDiff::OP_ESC, JojoDiff::OP_ESC, 0x22u});
        AppendOp(patch, JojoDiff::OP_EQL, 2);
        Bytes out;
        std::string err;
        CHECK(JojoDiff::ApplyMemory(src.data(), src.size(), patch.data(), patch.size(), &out, &err));
        CHECK(ToString(out) == "01234");
    }

    // 4. All 5 varint length encodings.
    struct LenCase {
        Bytes raw;
        int64_t want;
    };
    const std::vector<LenCase> lenCases = {
        {{0u}, 1},
        {{251u}, 252},
        {{252u, 0u}, 253},
        {{252u, 255u}, 508},
        {{253u, 0x00u, 0x00u}, 0},
        {{253u, 0x01u, 0xFDu}, 509},
        {{253u, 0xFFu, 0xFFu}, 65535},
        {{254u, 0x00u, 0x01u, 0x02u, 0x03u}, 0x00010203},
        {{254u, 0xFFu, 0xFFu, 0xFFu, 0xFFu}, static_cast<int64_t>(0xFFFFFFFFu)},
        {{255u, 0, 0, 0, 1, 0, 0, 0, 5}, (int64_t(1) << 32) + 5},
        {{255u, 0x7Fu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu},
         std::numeric_limits<int64_t>::max()},
    };
    for (const auto &lc : lenCases) {
        JojoDiff::MemoryReader r(lc.raw.data(), lc.raw.size());
        int64_t got = -1;
        std::string err;
        CHECK(JojoDiff::ReadLength(&r, &got, &err));
        CHECK(got == lc.want);
    }

    // All 5 varint encodings end-to-end via EQL.
    {
        Bytes src(1000);
        for (size_t i = 0; i < src.size(); i++)
            src[i] = static_cast<uint8_t>((i * 31u + 7u) & 0xFFu);
        Bytes patch = {
            JojoDiff::OP_ESC, JojoDiff::OP_EQL, 9u,
            JojoDiff::OP_ESC, JojoDiff::OP_EQL, 252u, static_cast<uint8_t>(300 - 253),
            JojoDiff::OP_ESC, JojoDiff::OP_EQL, 253u, 0x01u, 0xFEu,
            JojoDiff::OP_ESC, JojoDiff::OP_EQL, 254u, 0x00u, 0x00u, 0x00u, 100u,
            JojoDiff::OP_ESC, JojoDiff::OP_EQL, 255u, 0, 0, 0, 0, 0, 0, 0, 80u,
        };
        Bytes out;
        std::string err;
        CHECK(JojoDiff::ApplyMemory(src.data(), src.size(), patch.data(), patch.size(), &out, &err));
        CHECK(out == src);
    }

    // 5. Large EQL spanning multiple 128 KiB I/O buffers.
    {
        const size_t totalSize = 300u * 1024u + 137u;
        Bytes src(totalSize);
        for (size_t i = 0; i < totalSize; i++)
            src[i] = static_cast<uint8_t>((i * 131u + i / 257u) & 0xFFu);
        const int64_t firstChunk = 150 * 1024;
        const int64_t modLen = 16;
        const int64_t delLen = 32;
        const int64_t tailLen = static_cast<int64_t>(totalSize) - firstChunk - modLen - delLen;
        Bytes modBytes = ToBytes("MODIFIED_16BYTES");

        Bytes patch;
        AppendOp(patch, JojoDiff::OP_EQL, firstChunk);
        patch.push_back(JojoDiff::OP_ESC);
        patch.push_back(JojoDiff::OP_MOD);
        patch.insert(patch.end(), modBytes.begin(), modBytes.end());
        AppendOp(patch, JojoDiff::OP_DEL, delLen);
        AppendOp(patch, JojoDiff::OP_EQL, tailLen);

        Bytes out;
        std::string err;
        CHECK(JojoDiff::ApplyMemory(src.data(), src.size(), patch.data(), patch.size(), &out, &err));

        Bytes want;
        want.insert(want.end(), src.begin(), src.begin() + firstChunk);
        want.insert(want.end(), modBytes.begin(), modBytes.end());
        want.insert(want.end(), src.begin() + firstChunk + modLen + delLen, src.end());
        CHECK(out == want);
    }

    // 6. Error handling: null streams, truncation, overflow, negative seeks.
    {
        Bytes src = ToBytes("0123456789");
        JojoDiff::MemoryRandomReader sr(src.data(), src.size());
        JojoDiff::MemoryReader pr(nullptr, 0);
        Bytes out;
        JojoDiff::VectorWriter w(&out);
        std::string err;
        CHECK(!JojoDiff::Apply(nullptr, &pr, &w, &err));
        CHECK(!JojoDiff::Apply(&sr, nullptr, &w, &err));
        CHECK(!JojoDiff::Apply(&sr, &pr, nullptr, &err));

        const std::vector<Bytes> truncated = {
            {JojoDiff::OP_ESC, JojoDiff::OP_EQL},
            {JojoDiff::OP_ESC, JojoDiff::OP_DEL, 252u},
            {JojoDiff::OP_ESC, JojoDiff::OP_EQL, 253u},
            {JojoDiff::OP_ESC, JojoDiff::OP_EQL, 253u, 0x01u},
            {JojoDiff::OP_ESC, JojoDiff::OP_BKT, 254u, 0x00u, 0x01u},
            {JojoDiff::OP_ESC, JojoDiff::OP_EQL, 255u, 0, 0, 0, 1, 2},
        };
        for (const Bytes &p : truncated) {
            CHECK(!JojoDiff::ApplyMemory(src.data(), src.size(), p.data(), p.size(), &out, &err));
        }

        // uint64 > INT64_MAX
        Bytes ovf64 = {JojoDiff::OP_ESC, JojoDiff::OP_EQL, 255u, 0x80u, 0, 0, 0, 0, 0, 0, 0};
        CHECK(!JojoDiff::ApplyMemory(src.data(), src.size(), ovf64.data(), ovf64.size(), &out, &err));

        // source truncated during EQL
        Bytes tooLong;
        AppendOp(tooLong, JojoDiff::OP_EQL, static_cast<int64_t>(src.size() + 5));
        CHECK(!JojoDiff::ApplyMemory(src.data(), src.size(), tooLong.data(), tooLong.size(), &out, &err));

        // negative seek on BKT
        Bytes negBkt;
        AppendOp(negBkt, JojoDiff::OP_BKT, 5);
        CHECK(!JojoDiff::ApplyMemory(src.data(), src.size(), negBkt.data(), negBkt.size(), &out, &err));

        // negative seek on MOD + BKT
        Bytes negModBkt;
        AppendOp(negModBkt, JojoDiff::OP_EQL, 2);
        negModBkt.insert(negModBkt.end(), {JojoDiff::OP_ESC, JojoDiff::OP_MOD, 'x', 'y'});
        AppendOp(negModBkt, JojoDiff::OP_BKT, 5);
        CHECK(!JojoDiff::ApplyMemory(src.data(), src.size(), negModBkt.data(), negModBkt.size(), &out, &err));

        // DEL int64 overflow
        Bytes delOvf = {
            JojoDiff::OP_ESC, JojoDiff::OP_MOD, 'a',
            JojoDiff::OP_ESC, JojoDiff::OP_DEL, 255u,
            0x7Fu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu,
        };
        CHECK(!JojoDiff::ApplyMemory(src.data(), src.size(), delOvf.data(), delOvf.size(), &out, &err));
    }
}

void TestZipReaderAndDeflate()
{
    std::printf("  [TEST] ZIP reader, CRC-32, Stored/Fixed/Dynamic Deflate, ZIP64, errors...\n");

    // 1. Standard IEEE CRC-32 vectors.
    CHECK(ZipReader::ComputeCrc32(nullptr, 0) == 0x00000000u);
    const char *crcVec = "123456789";
    CHECK(ZipReader::ComputeCrc32(reinterpret_cast<const uint8_t *>(crcVec), 9u) == 0xCBF43926u);
    uint32_t incCrc = ZipReader::UpdateCrc32(0u, reinterpret_cast<const uint8_t *>(crcVec), 4u);
    incCrc = ZipReader::UpdateCrc32(incCrc, reinterpret_cast<const uint8_t *>(crcVec + 4), 5u);
    CHECK(incCrc == 0xCBF43926u);

    // 2. Real zlib level-9 dynamic Huffman (BTYPE=2) bitstream test vector.
    Bytes dynWant;
    for (int i = 0; i < 40; i++) {
        char line[128];
        std::snprintf(line, sizeof(line), "section_%02d: gta_sa_3ds_pc_1_0_manifest_entry_alpha_beta_gamma\n", i);
        dynWant.insert(dynWant.end(), line, line + std::strlen(line));
        if (i % 3 == 0) {
            for (int j = 0; j < 19; j++)
                dynWant.push_back(static_cast<uint8_t>((i * 17 + j * 13) & 0xFF));
        }
    }
    static const uint8_t ZLIB_DYNAMIC_STREAM[] = {
        0xa5, 0x94, 0x27, 0x4c, 0x04, 0x41, 0x14, 0x86, 0x29, 0x8e, 0x2e, 0xa9, 0x09, 0x86, 0xe6, 0x76,
        0x66, 0xee, 0x16, 0x0e, 0x41, 0x95, 0x54, 0x49, 0x4b, 0x26, 0xc3, 0xdd, 0xde, 0xde, 0x26, 0xec,
        0x72, 0xdc, 0x2e, 0x24, 0x18, 0xaa, 0xa4, 0x49, 0xaa, 0xa4, 0x4a, 0xaa, 0xa4, 0x4a, 0xaa, 0xa4,
        0x4a, 0xaa, 0xa4, 0x49, 0x8a, 0xb9, 0x11, 0x23, 0xdf, 0xf3, 0xef, 0xff, 0xf2, 0x8b, 0xef, 0x7f,
        0xae, 0x11, 0xf4, 0xac, 0x5e, 0x87, 0x6b, 0x5a, 0x65, 0xa1, 0xe9, 0x09, 0xee, 0x0a, 0xce, 0x42,
        0x2e, 0x8f, 0x06, 0x39, 0xe1, 0x1a, 0xb7, 0x85, 0x63, 0x85, 0x0d, 0xd7, 0xe3, 0x86, 0xe3, 0xc5,
        0x06, 0xb9, 0xe8, 0x89, 0x46, 0x04, 0xef, 0x36, 0xfe, 0xef, 0x4c, 0x61, 0xdb, 0x22, 0x25, 0x21,
        0x3d, 0xb7, 0xc4, 0x57, 0xdb, 0xdc, 0x19, 0xe9, 0x1f, 0x9b, 0x59, 0xda, 0xd8, 0x3b, 0xb9, 0x7a,
        0x78, 0x73, 0xe3, 0x40, 0x02, 0x01, 0xca, 0x34, 0x45, 0xa5, 0x19, 0x24, 0xcd, 0x6a, 0x9a, 0x3a,
        0x4c, 0x6f, 0x74, 0x7a, 0x71, 0x7d, 0xf7, 0xf8, 0xf2, 0xfe, 0xf5, 0x3b, 0x39, 0xab, 0x40, 0x02,
        0x7d, 0xa8, 0x3a, 0x7e, 0x54, 0x5a, 0x87, 0xa4, 0xc3, 0xee, 0xc8, 0xd4, 0xc2, 0xda, 0xce, 0xd1,
        0xc5, 0xdd, 0xcb, 0x57, 0x52, 0x66, 0x7e, 0x99, 0x5e, 0xdf, 0x2a, 0x81, 0xe5, 0xa8, 0x3a, 0x15,
        0xa8, 0x74, 0x00, 0x92, 0x9e, 0x5f, 0xdd, 0x3e, 0x3c, 0xbf, 0x7d, 0xfe, 0x4c, 0xcc, 0xc8, 0x2b,
        0xf5, 0xd7, 0xb5, 0x74, 0x59, 0x03, 0xe3, 0x71, 0x20, 0xd1, 0x30, 0x75, 0x08, 0x4a, 0x52, 0x02,
        0x92, 0xf4, 0xec, 0xe6, 0xe9, 0x43, 0xd9, 0x8d, 0x04, 0x32, 0x54, 0x1d, 0x94, 0xa4, 0x04, 0x24,
        0xe9, 0x6f, 0x5a, 0x4e, 0xb1, 0xb2, 0x1b, 0x09, 0xd4, 0x51, 0x75, 0x50, 0x92, 0x12, 0x90, 0xa4,
        0xb4, 0xba, 0xb1, 0x5d, 0xd9, 0x8d, 0x04, 0x06, 0x30, 0x75, 0x28, 0x4a, 0x52, 0x0a, 0x92, 0xd4,
        0x88, 0x0d, 0x4f, 0x2a, 0xbb, 0x91, 0x40, 0xd4, 0x73, 0xa5, 0x28, 0x49, 0x29, 0x48, 0xd2, 0xb9,
        0x95, 0xad, 0x03, 0x65, 0x37, 0x12, 0x88, 0x7a, 0xae, 0x14, 0x25, 0x29, 0x05, 0x49, 0x7a, 0x7a,
        0xfd, 0xf8, 0xae, 0xec, 0x46, 0x02, 0x51, 0xcf, 0x95, 0xa2, 0x24, 0x65, 0x20, 0x49, 0x7f, 0x52,
        0xb3, 0x8b, 0x94, 0xdd, 0x48, 0x20, 0xea, 0xb9, 0x32, 0x94, 0xa4, 0x0c, 0x24, 0x29, 0xa9, 0x6a,
        0x68, 0x53, 0x76, 0x23, 0x81, 0xa8, 0xe7, 0xca, 0x50, 0x92, 0x32, 0x90, 0xa4, 0xa1, 0xbe, 0xa1,
        0x09, 0x65, 0x37, 0x12, 0x88, 0x7a, 0xae, 0x0c, 0x25, 0x29, 0x03, 0x49, 0x3a, 0xbb, 0xbc, 0xb9,
        0xaf, 0xec, 0xe6, 0x0f,
    };
    {
        Bytes inflated;
        std::string err;
        CHECK(ZipReader::InflateRaw(ZLIB_DYNAMIC_STREAM, sizeof(ZLIB_DYNAMIC_STREAM), &inflated, &err));
        CHECK(inflated == dynWant);
        CHECK(ZipReader::ComputeCrc32(inflated.data(), inflated.size()) == 0x35A9640Fu);
    }

    // 3. Multi-block deflate stream: Fixed Huffman -> Stored block -> Dynamic block (long 10-bit code + empty dist).
    {
        BitWriter bw;
        // Block 1: non-final Fixed Huffman emitting "ABC" + match(dist=3, len=6) -> "ABCABCABC".
        bw.WriteBits(0u, 1);  // BFINAL = 0
        bw.WriteBits(1u, 2);  // BTYPE = 01
        WriteFixedLitLen(bw, 'A');
        WriteFixedLitLen(bw, 'B');
        WriteFixedLitLen(bw, 'C');
        WriteFixedLitLen(bw, 260u);  // len = 6
        WriteFixedDist(bw, 2u);      // dist = 3 (overlapping periodic copy)
        WriteFixedLitLen(bw, 256u);  // EOB

        // Block 2: non-final Stored block emitting "|STORED|" (tests bitBuf_ draining across block boundary).
        bw.WriteBits(0u, 1);  // BFINAL = 0
        bw.WriteBits(0u, 2);  // BTYPE = 00
        Bytes storedChunk = ToBytes("|STORED|");
        uint8_t lenHdr[4] = {
            static_cast<uint8_t>(storedChunk.size()), 0u,
            static_cast<uint8_t>(~storedChunk.size()), 0xFFu,
        };
        bw.WriteBytesAligned(lenHdr, 4u);
        bw.WriteBytesAligned(storedChunk.data(), storedChunk.size());

        // Block 3: final Dynamic Huffman with 10-bit canonical codes (tests slow path >9 bits) and empty dist table.
        // Assign lengths: '0'=1, '1'=2, '2'=3, '3'=4, '4'=5, '5'=6, '6'=7, '7'=8, '8'=9, '9'=10, EOB(256)=10.
        // Kraft sum: 1/2 + 1/4 + ... + 1/512 + 1/1024 + 1/1024 = 1 (exact complete tree!).
        bw.WriteBits(1u, 1);   // BFINAL = 1
        bw.WriteBits(2u, 2);   // BTYPE = 10
        bw.WriteBits(0u, 5);   // HLIT = 257 (symbols 0..256)
        bw.WriteBits(0u, 5);   // HDIST = 1 (1 distance code with length 0 -> empty distance tree)
        bw.WriteBits(15u, 4);  // HCLEN = 19
        // Code-length alphabet order: 16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15
        // Assign 4-bit code length to 16 symbols (0..10, 17, 18, plus unused 11, 12, 13 -> 16*1/16 = 1 complete!).
        static const uint8_t CL_ORDER[19] = {
            16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15,
        };
        uint8_t clLens[19] = {};
        for (int s = 0; s <= 13; s++)
            clLens[s] = 4;
        clLens[17] = 4;
        clLens[18] = 4;
        for (int i = 0; i < 19; i++)
            bw.WriteBits(clLens[CL_ORDER[i]], 3);
        // Canonical 4-bit codes for clLens: symbols 0..13 -> codes 0..13, sym 17 -> code 14, sym 18 -> code 15.
        auto writeCL = [&](int sym) {
            uint32_t code = (sym <= 13) ? static_cast<uint32_t>(sym) : (sym == 17 ? 14u : 15u);
            bw.WriteMsbCode(code, 4);
        };
        // Emit 48 zeros (symbols 0..47) using sym 18 (11 + 37 = 48).
        writeCL(18);
        bw.WriteBits(37u, 7);
        // Emit lengths 1..10 for ASCII '0'..'9' (symbols 48..57).
        for (int k = 1; k <= 10; k++)
            writeCL(k);
        // Emit 198 zeros (symbols 58..255): 138 (11+127) + 60 (11+49).
        writeCL(18);
        bw.WriteBits(127u, 7);
        writeCL(18);
        bw.WriteBits(49u, 7);
        // Emit length 10 for EOB (symbol 256).
        writeCL(10);
        // Emit length 0 for the 1 distance code.
        writeCL(0);
        // Canonical codes for '0'..'9', EOB:
        // len 1: '0' = 0
        // len 2: '1' = 10
        // len k (1..9): ('0'+k-1) = ((1 << k) - 2)
        // len 10: '9' = 0b1111111110 (1022), EOB = 0b1111111111 (1023)
        bw.WriteMsbCode(0u, 1);      // '0'
        bw.WriteMsbCode(1022u, 10);  // '9' (10-bit code!)
        bw.WriteMsbCode(2u, 2);      // '1'
        bw.WriteMsbCode(1022u, 10);  // '9'
        bw.WriteMsbCode(1023u, 10);  // EOB (10-bit code!)

        Bytes stream = bw.Finish();
        Bytes inflated;
        std::string err;
        CHECK(ZipReader::InflateRaw(stream.data(), stream.size(), &inflated, &err));
        CHECK(ToString(inflated) == "ABCABCABC|STORED|0919");
    }

    // 4. Full ZIP archive: Stored, Fixed Deflate, Dynamic Deflate, Data Descriptor, ZIP64, nested dirs,
    //    large >64 KiB entry (sliding window wraparound), and concurrent threaded reads!
    Bytes largePayload(80u * 1024u);
    for (size_t i = 0; i < largePayload.size(); i++) {
        // Mix repeated runs and varied bytes across 32 KiB window boundary.
        largePayload[i] = (i % 17 < 6) ? static_cast<uint8_t>('R') : static_cast<uint8_t>((i * 29u + 3u) & 0xFFu);
    }

    Bytes zipBytes = BuildZip({
        {"dir/", {}, ZipReader::METHOD_STORE, false, false, false, {}, false, 0, false, 0, 0},
        {"dir/stored.txt", ToBytes("Hello stored ZIP entry!"), ZipReader::METHOD_STORE, false, false, false,
         {}, false, 0, false, 0, 0},
        {"dir\\nested\\fixed.bin", ToBytes("AAAAAAAAABBBBBBBBBFixedDeflate1234567890"),
         ZipReader::METHOD_DEFLATE, true, false, false, {}, false, 0, false, 0, 0},
        {"dyn/zlib_dynamic.dat", dynWant, ZipReader::METHOD_DEFLATE, false, true, true,
         Bytes(ZLIB_DYNAMIC_STREAM, ZLIB_DYNAMIC_STREAM + sizeof(ZLIB_DYNAMIC_STREAM)), false, 0, false, 0, 0},
        {"large/window_wrap.bin", largePayload, ZipReader::METHOD_DEFLATE, true, true, false, {}, false, 0,
         false, 0, 0},
        {"empty.dat", {}, ZipReader::METHOD_STORE, false, false, false, {}, false, 0, false, 0, 0},
    });

    TempDir tmp("zip");
    fs::path zipPath = tmp.Path() / "test.zip";
    WriteFile(tmp.Path(), "test.zip", zipBytes);

    ZipReader::Archive archive;
    std::string err;
    CHECK(archive.OpenFile(PathStr(zipPath), &err));
    CHECK(archive.IsOpen());
    CHECK(archive.Entries().size() == 6u);
    CHECK(archive.Entries()[0].isDirectory);
    CHECK(!archive.Entries()[1].isDirectory);

    // Test tiny 7-byte streaming reads on dynamic Huffman entry.
    {
        auto stream = archive.OpenEntry(3u, &err);
        CHECK(stream != nullptr);
        Bytes collected;
        uint8_t chunk[7];
        for (;;) {
            size_t got = 0;
            CHECK(stream->Read(chunk, sizeof(chunk), &got, &err));
            if (got == 0)
                break;
            collected.insert(collected.end(), chunk, chunk + got);
        }
        CHECK(collected == dynWant);
    }

    // Test concurrent reading across 8 threads.
    {
        std::atomic<int> threadErrors(0);
        std::vector<std::thread> threads;
        for (int t = 0; t < 8; t++) {
            threads.emplace_back([&, t]() {
                for (int iter = 0; iter < 4; iter++) {
                    std::string localErr;
                    Bytes out;
                    size_t idx = (t + iter) % 2 == 0 ? 3u : 4u;
                    if (!archive.ReadEntry(idx, &out, &localErr)) {
                        threadErrors++;
                        return;
                    }
                    const Bytes &expected = (idx == 3u) ? dynWant : largePayload;
                    if (out != expected) {
                        threadErrors++;
                        return;
                    }
                }
            });
        }
        for (auto &th : threads)
            th.join();
        CHECK(threadErrors.load() == 0);
    }

    // 5. Corrupt/invalid archive & deflate error cases.
    {
        // Bad CRC-32 on stored entry.
        Bytes badCrcStore = BuildZip({
            {"a.bin", ToBytes("payload"), ZipReader::METHOD_STORE, false, false, false, {}, true, 0xDEADBEEFu,
             false, 0, 0},
        });
        ZipReader::Archive a;
        CHECK(a.OpenMemory(badCrcStore.data(), badCrcStore.size(), &err));
        Bytes out;
        CHECK(!a.ReadEntry(0u, &out, &err));
    }
    {
        // Bad CRC-32 on deflated entry.
        Bytes badCrcDeflate = BuildZip({
            {"a.bin", ToBytes("payload_deflated_test"), ZipReader::METHOD_DEFLATE, false, false, false, {},
             true, 0x12345678u, false, 0, 0},
        });
        ZipReader::Archive a;
        CHECK(a.OpenMemory(badCrcDeflate.data(), badCrcDeflate.size(), &err));
        Bytes out;
        CHECK(!a.ReadEntry(0u, &out, &err));
    }
    {
        // Unsupported compression method (99).
        Bytes badMethod = BuildZip({
            {"a.bin", ToBytes("payload"), 99u, false, false, false, {}, false, 0, false, 0, 0},
        });
        ZipReader::Archive a;
        CHECK(a.OpenMemory(badMethod.data(), badMethod.size(), &err));
        Bytes out;
        CHECK(!a.ReadEntry(0u, &out, &err));
    }
    {
        // Encrypted entry flag (bit 0).
        Bytes encZip = BuildZip({
            {"a.bin", ToBytes("payload"), ZipReader::METHOD_STORE, false, false, false, {}, false, 0, false,
             0, 0x0001u},
        });
        ZipReader::Archive a;
        CHECK(a.OpenMemory(encZip.data(), encZip.size(), &err));
        Bytes out;
        CHECK(!a.ReadEntry(0u, &out, &err));
    }
    {
        // Not a ZIP / truncated archive.
        Bytes junk = ToBytes("NOT A ZIP ARCHIVE");
        ZipReader::Archive a;
        CHECK(!a.OpenMemory(junk.data(), junk.size(), &err));

        // Corrupted LFH signature.
        Bytes corruptLfh = BuildZip({
            {"a.bin", ToBytes("hello"), ZipReader::METHOD_STORE, false, false, false, {}, false, 0, false, 0,
             0},
        });
        corruptLfh[0] ^= 0xFFu;
        CHECK(a.OpenMemory(corruptLfh.data(), corruptLfh.size(), &err));
        Bytes out;
        CHECK(!a.ReadEntry(0u, &out, &err));
    }
    {
        // Corrupt raw deflate streams: invalid btype=3, bad stored LEN^NLEN, distance > history.
        Bytes out;
        uint8_t badType3[] = {0x07u};  // BFINAL=1, BTYPE=3
        CHECK(!ZipReader::InflateRaw(badType3, sizeof(badType3), &out, &err));

        uint8_t badStored[] = {0x01u, 0x05u, 0x00u, 0x00u, 0x00u};  // LEN=5, NLEN=0
        CHECK(!ZipReader::InflateRaw(badStored, sizeof(badStored), &out, &err));

        BitWriter badDistBw;
        badDistBw.WriteBits(1u, 1);
        badDistBw.WriteBits(1u, 2);
        WriteFixedLitLen(badDistBw, 'A');
        WriteFixedLitLen(badDistBw, 257u);  // len=3
        WriteFixedDist(badDistBw, 4u);      // dist=5 > history(1)
        WriteFixedLitLen(badDistBw, 256u);
        Bytes badDist = badDistBw.Finish();
        CHECK(!ZipReader::InflateRaw(badDist.data(), badDist.size(), &out, &err));
    }
}

void TestMd5AndSha256Vectors()
{
    std::printf("  [TEST] MD5 & SHA-256 standard test vectors...\n");

    // RFC 1321 MD5 test vectors.
    CHECK(PcDowngrade::Md5Hex("") == "d41d8cd98f00b204e9800998ecf8427e");
    CHECK(PcDowngrade::Md5Hex("a") == "0cc175b9c0f1b6a831c399e269772661");
    CHECK(PcDowngrade::Md5Hex("abc") == "900150983cd24fb0d6963f7d28e17f72");
    CHECK(PcDowngrade::Md5Hex("message digest") == "f96b697d7cb7938d525a2f31aaf161d0");
    CHECK(PcDowngrade::Md5Hex("abcdefghijklmnopqrstuvwxyz") == "c3fcd3d76192e4007dfb496cca67e13b");
    CHECK(PcDowngrade::Md5Hex("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789") ==
          "d174ab98d277d9f5a5611c2c9f419d9f");
    CHECK(PcDowngrade::Md5Hex(
              "12345678901234567890123456789012345678901234567890123456789012345678901234567890") ==
          "57edf4a22be3c955ac49da2e2107b67a");

    // NIST FIPS 180-4 SHA-256 test vectors.
    CHECK(PcDowngrade::Sha256Hex("") ==
          "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    CHECK(PcDowngrade::Sha256Hex("abc") ==
          "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    CHECK(PcDowngrade::Sha256Hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq") ==
          "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    CHECK(PcDowngrade::Sha256Hex(std::string(1000000u, 'a')) ==
          "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");

    // Streaming incremental update check across block boundaries (55, 56, 63, 64, 65 bytes).
    std::string msg = "The quick brown fox jumps over the lazy dog and crosses 64-byte boundaries cleanly!";
    PcDowngrade::Md5Hasher md5;
    PcDowngrade::Sha256Hasher sha;
    for (size_t i = 0; i < msg.size(); i += 7u) {
        size_t take = std::min<size_t>(7u, msg.size() - i);
        md5.Update(reinterpret_cast<const uint8_t *>(msg.data() + i), take);
        sha.Update(reinterpret_cast<const uint8_t *>(msg.data() + i), take);
    }
    CHECK(md5.FinalHex() == PcDowngrade::Md5Hex(msg));
    CHECK(sha.FinalHex() == PcDowngrade::Sha256Hex(msg));
}

struct SyntheticFixture {
    PcDowngrade::Manifest manifest;
    Bytes exe10US;
    Bytes exe10EU;
    Bytes exeSteam;
    Bytes exeRGL;
    Bytes exe20;
    Bytes exe101;
    Bytes altTrakLkup;
    std::map<std::string, Bytes> srcData;
    std::map<std::string, Bytes> targetData;
    std::map<std::string, Bytes> patches;
};

SyntheticFixture MakeSyntheticFixture()
{
    SyntheticFixture f;
    f.exe10US = ToBytes("MZ-PC-1.0-US-EXECUTABLE-PAYLOAD");
    f.exe10EU = ToBytes("MZ-PC-1.0-EU-EXECUTABLE-PAYLOAD");
    f.exeSteam = ToBytes("MZ-STEAM-NEWSTEAM-R2-EXECUTABLE");
    f.exeRGL = ToBytes("MZ-ROCKSTAR-GAMES-LAUNCHER-EXE");
    f.exe20 = ToBytes("MZ-RETAIL-2.0-EXECUTABLE-PAYLOAD");
    f.exe101 = ToBytes("MZ-RETAIL-1.01-EXECUTABLE-PAYLOAD");

    Bytes trakSrc = ToBytes("TRAK-HEADER-RGL-V2-DATA");
    Bytes trakDst = ToBytes("TRAK-HEADER-100-PATCHED-OK");
    f.altTrakLkup = ToBytes("TRAK-HEADER-RETAIL-DISC-100");

    Bytes mainSrc = ToBytes("SCM-PREFIX-RGL-SCRIPT-BODY");
    Bytes mainDst = ToBytes("SCM-PREFIX-100-VERIFIED-BODY-EXT");

    Bytes gta3Src = ToBytes("IMG-PREFIX-VER2-ARCHIVE");
    Bytes gta3Dst = ToBytes("IMG-PREFIX-V100-ARCHIVE-TAIL");

    f.patches["audio/CONFIG/TrakLkup.dat"] =
        BuildPatchEqlModIns(12, ToBytes("100-PATCHED"), ToBytes("-OK"));
    f.patches["data/script/main.scm"] =
        BuildPatchEqlModIns(11, ToBytes("100-VERIFIED-BO"), ToBytes("DY-EXT"));
    f.patches["models/gta3.img"] =
        BuildPatchEqlModIns(11, ToBytes("V100-ARCHIVE"), ToBytes("-TAIL"));

    f.manifest.targetExeMd5 = PcDowngrade::Md5Hex(f.exe10US.data(), f.exe10US.size());
    f.manifest.mainScmPath = "data/script/main.scm";
    f.manifest.exeEditions = {
        {PcDowngrade::Md5Hex(f.exe10US.data(), f.exe10US.size()), PcDowngrade::Edition10},
        {PcDowngrade::Md5Hex(f.exe10EU.data(), f.exe10EU.size()), PcDowngrade::Edition10},
        {PcDowngrade::Md5Hex(f.exeSteam.data(), f.exeSteam.size()), PcDowngrade::EditionSteam},
        {PcDowngrade::Md5Hex(f.exeRGL.data(), f.exeRGL.size()), PcDowngrade::EditionRGL},
        {PcDowngrade::Md5Hex(f.exe20.data(), f.exe20.size()), PcDowngrade::Edition20},
        {PcDowngrade::Md5Hex(f.exe101.data(), f.exe101.size()), PcDowngrade::Edition101},
    };
    f.manifest.patchFiles = {
        {
            "audio/CONFIG/TrakLkup.dat",
            PcDowngrade::Md5Hex(trakDst.data(), trakDst.size()),
            {PcDowngrade::Md5Hex(f.altTrakLkup.data(), f.altTrakLkup.size())},
            "",
            false,
        },
        {
            "data/script/main.scm",
            PcDowngrade::Md5Hex(mainDst.data(), mainDst.size()),
            {},
            PcDowngrade::Sha256Hex(mainDst.data(), mainDst.size()),
            true,
        },
        {
            "models/gta3.img",
            PcDowngrade::Md5Hex(gta3Dst.data(), gta3Dst.size()),
            {},
            "",
            true,
        },
    };
    f.srcData = {
        {"audio/CONFIG/TrakLkup.dat", trakSrc},
        {"data/script/main.scm", mainSrc},
        {"models/gta3.img", gta3Src},
    };
    f.targetData = {
        {"audio/CONFIG/TrakLkup.dat", trakDst},
        {"data/script/main.scm", mainDst},
        {"models/gta3.img", gta3Dst},
    };
    return f;
}

Bytes BuildPatchArchiveZip(const SyntheticFixture &fix, const std::string &prefix, bool nestedExeZip,
                           bool omitAudioPatches = false)
{
    Bytes gameJpp;
    if (nestedExeZip) {
        gameJpp = BuildZip({
            {"inner/", {}, ZipReader::METHOD_STORE, false, false, false, {}, false, 0, false, 0, 0},
            {"inner/game.jpp", fix.exe10US, ZipReader::METHOD_DEFLATE, false, false, false, {}, false, 0,
             false, 0, 0},
        });
    } else {
        gameJpp = fix.exe10US;
    }

    std::vector<ZipEntrySpec> entries;
    entries.push_back({prefix + "game.jpp", gameJpp, ZipReader::METHOD_DEFLATE, false, false, false, {},
                       false, 0, false, 0, 0});
    for (const auto &kv : fix.patches) {
        if (omitAudioPatches && kv.first.rfind("audio/", 0) == 0)
            continue;
        entries.push_back({prefix + kv.first + ".jpp", kv.second, ZipReader::METHOD_DEFLATE, true, false,
                           false, {}, false, 0, false, 0, 0});
    }
    return BuildZip(entries);
}

void TestDefaultManifestAndFilters()
{
    std::printf("  [TEST] Default manifest contents and path filters...\n");

    PcDowngrade::Manifest m = PcDowngrade::DefaultManifest();
    CHECK(m.targetExeMd5 == "170b3a9108687b26da2d8901c6948a18");
    CHECK(m.patchFiles.size() == 15u);
    CHECK(m.exeEditions.size() == 10u);

    CHECK(m.exeEditions["170b3a9108687b26da2d8901c6948a18"] == PcDowngrade::Edition10);
    CHECK(m.exeEditions["e7697a085336f974a4a6102a51223960"] == PcDowngrade::Edition10);
    CHECK(m.exeEditions["91a9f6611addfb46682b56f9e247db84"] == PcDowngrade::Edition10);
    CHECK(m.exeEditions["9369501599574d19ac93de41547c4ec1"] == PcDowngrade::Edition10);
    CHECK(m.exeEditions["5bfd4dd83989a8264de4b8e771f237fd"] == PcDowngrade::EditionSteam);
    CHECK(m.exeEditions["6687a315558935b3fc80cdbff04437a4"] == PcDowngrade::EditionRGL);
    CHECK(m.exeEditions["bf25c28e9f6c13bd2d9e28f151899373"] == PcDowngrade::Edition20);
    CHECK(m.exeEditions["4e99d762f44b1d5e7652dfa7e73d6b6f"] == PcDowngrade::Edition20);
    CHECK(m.exeEditions["a2929a61e4d63dd3c15749b2b7ed74ae"] == PcDowngrade::Edition101);
    CHECK(m.exeEditions["25405921d1c47747fd01fd0bfe0a05ae"] == PcDowngrade::Edition101);

    int v2Count = 0;
    const PcDowngrade::PatchFile *trak = nullptr;
    for (const auto &pf : m.patchFiles) {
        if (pf.v2Patch)
            v2Count++;
        if (pf.path == "audio/CONFIG/TrakLkup.dat")
            trak = &pf;
    }
    CHECK(v2Count == 5);
    CHECK(trak != nullptr);
    if (trak) {
        CHECK(trak->MatchesPatched("78c9a387cd645327f40db34cddb4f54e", ""));
        CHECK(!trak->MatchesPatched("528e75d663b8bae072a01351081a2145", ""));
        CHECK(trak->MatchesVerify("528e75d663b8bae072a01351081a2145", ""));
    }

    CHECK(PcDowngrade::IsBackupFile("models/gta3.img.jpb"));
    CHECK(PcDowngrade::IsBackupFile("main.scm.BAK"));
    CHECK(PcDowngrade::IsBackupFile("stream.ini~"));
    CHECK(!PcDowngrade::IsBackupFile("stream.ini"));
    CHECK(PcDowngrade::IsRGLExtra("index.bin"));
    CHECK(PcDowngrade::IsRGLExtra("MTLX.DLL"));
    CHECK(PcDowngrade::IsGameExecutable("GTA_SA.EXE"));
    CHECK(PcDowngrade::IsGameExecutable("gta-sa.exe"));
    CHECK(!PcDowngrade::IsGameExecutable("models/gta_sa.exe"));

    CHECK(PcDowngrade::ShouldInclude("audio/CONFIG/TrakLkup.dat", true));
    CHECK(PcDowngrade::ShouldInclude("stream.ini", true));
    CHECK(PcDowngrade::ShouldInclude("gta3.ini", true));
    CHECK(!PcDowngrade::ShouldInclude("gta_sa.exe", true));
    CHECK(!PcDowngrade::ShouldInclude("data/helper.dll", true));
    CHECK(!PcDowngrade::ShouldInclude("movies/GTAtitles.mpg", true));
    CHECK(!PcDowngrade::ShouldInclude("ReadMe.txt", true));
    CHECK(PcDowngrade::ShouldInclude("movies/GTAtitles.mpg", false));
    CHECK(!PcDowngrade::ShouldInclude("MTLX.dll", false));
    CHECK(PcDowngrade::ShouldDescendDir("models", true));
    CHECK(!PcDowngrade::ShouldDescendDir("movies", true));
    CHECK(PcDowngrade::ShouldDescendDir("movies", false));
}

void TestEditionDetection()
{
    std::printf("  [TEST] Edition detection (all 7 Edition states)...\n");

    SyntheticFixture fix = MakeSyntheticFixture();
    auto runCase = [&](const std::string &tag, PcDowngrade::Edition want,
                       const std::function<void(const fs::path &)> &setup) {
        TempDir tmp("ed_" + tag);
        setup(tmp.Path());
        PcDowngrade::EditionResult res;
        std::string err;
        CHECK(PcDowngrade::DetectEdition(PathStr(tmp.Path()), &res, &err, 2, &fix.manifest));
        if (res.edition != want) {
            std::fprintf(stderr, "edition case %s: got %s (%s), want %s\n", tag.c_str(),
                         PcDowngrade::EditionName(res.edition), res.detail.c_str(),
                         PcDowngrade::EditionName(want));
            gFailures++;
        }
    };

    runCase("rgl", PcDowngrade::EditionRGL,
            [&](const fs::path &d) { WriteFile(d, "gta_sa.exe", fix.exeRGL); });
    runCase("steam_dash", PcDowngrade::EditionSteam,
            [&](const fs::path &d) { WriteFile(d, "gta-sa.exe", fix.exeSteam); });
    runCase("steam_under", PcDowngrade::EditionSteam,
            [&](const fs::path &d) { WriteFile(d, "gta_sa.exe", fix.exeSteam); });
    runCase("retail20", PcDowngrade::Edition20,
            [&](const fs::path &d) { WriteFile(d, "gta_sa.exe", fix.exe20); });
    runCase("retail101", PcDowngrade::Edition101,
            [&](const fs::path &d) { WriteFile(d, "gta_sa.exe", fix.exe101); });
    runCase("pc10_us", PcDowngrade::Edition10,
            [&](const fs::path &d) { WriteFile(d, "gta_sa.exe", fix.exe10US); });
    runCase("pc10_eu_upper", PcDowngrade::Edition10,
            [&](const fs::path &d) { WriteFile(d, "GTA_SA.EXE", fix.exe10EU); });
    runCase("data_only_10", PcDowngrade::Edition10, [&](const fs::path &d) {
        WriteFile(d, "data/script/main.scm", fix.targetData["data/script/main.scm"]);
    });
    runCase("data_only_unpatched", PcDowngrade::EditionDataOnly, [&](const fs::path &d) {
        for (const auto &kv : fix.srcData)
            WriteFile(d, kv.first, kv.second);
    });
    runCase("data_only_partial_10_rejected", PcDowngrade::EditionUnknown, [&](const fs::path &d) {
        WriteFile(d, "audio/CONFIG/TrakLkup.dat", fix.targetData["audio/CONFIG/TrakLkup.dat"]);
        WriteFile(d, "data/script/main.scm", fix.srcData["data/script/main.scm"]);
        WriteFile(d, "models/gta3.img", fix.srcData["models/gta3.img"]);
    });
    runCase("data_only_missing_rejected", PcDowngrade::EditionUnknown, [&](const fs::path &d) {
        WriteFile(d, "data/script/main.scm", fix.srcData["data/script/main.scm"]);
        WriteFile(d, "models/gta3.img", fix.srcData["models/gta3.img"]);
    });
    runCase("unknown_exe_no_fallback", PcDowngrade::EditionUnknown, [&](const fs::path &d) {
        WriteFile(d, "gta_sa.exe", ToBytes("UNKNOWN-EXE-BINARY"));
        for (const auto &kv : fix.srcData)
            WriteFile(d, kv.first, kv.second);
    });
}

void TestValidateDirsAndProviders()
{
    std::printf("  [TEST] Directory validation and ZIP/directory patch providers...\n");

    TempDir tmp("dirs");
    fs::path src = tmp.Path() / "game";
    fs::create_directories(src);
    std::string err;

    CHECK(!PcDowngrade::ValidateDirs(PathStr(src), PathStr(src), &err));
    CHECK(!PcDowngrade::ValidateDirs(PathStr(src), PathStr(src / "out"), &err));
    CHECK(!PcDowngrade::ValidateDirs(PathStr(src), PathStr(src / "a" / "b" / "out"), &err));

    std::error_code symEc;
    fs::path link = tmp.Path() / "game-link";
    fs::create_directory_symlink(src, link, symEc);
    if (!symEc) {
        CHECK(!PcDowngrade::ValidateDirs(PathStr(src), PathStr(link), &err));
        CHECK(!PcDowngrade::ValidateDirs(PathStr(src), PathStr(link / "out"), &err));
    }
    CHECK(PcDowngrade::ValidateDirs(PathStr(src), PathStr(tmp.Path() / "game-1.0"), &err));

    // Patch provider layouts: ZIP layouts + SHA-256 verification + extracted directory layouts.
    SyntheticFixture fix = MakeSyntheticFixture();
    const std::vector<std::string> prefixes = {
        "JPD/files/patches/",
        "files/patches/",
        "patches/",
        "",
        "JPD\\files\\patches\\",
    };
    for (size_t i = 0; i < prefixes.size(); i++) {
        bool nested = (i + 1u < prefixes.size());
        Bytes z = BuildPatchArchiveZip(fix, prefixes[i], nested);
        std::string sha = PcDowngrade::Sha256Hex(z.data(), z.size());
        fs::path zPath = tmp.Path() / ("layout_" + std::to_string(i) + ".zip");
        WriteFile(tmp.Path(), PathStr(zPath.filename()), z);

        PcDowngrade::PatchSourceOptions opts;
        opts.path = PathStr(zPath);
        opts.expectedSha256 = sha;
        auto provider = PcDowngrade::OpenPatchProvider(opts, &err);
        CHECK(provider != nullptr);
        if (provider) {
            auto r = provider->OpenPatch("AUDIO\\config\\traklkup.dat", &err);
            CHECK(r != nullptr);
            CHECK(provider->OpenPatch("../escape.dat", &err) == nullptr);
            auto exeR = provider->OpenExecutable(&err);
            CHECK(exeR != nullptr);
            if (exeR) {
                Bytes got;
                uint8_t buf[64];
                for (;;) {
                    size_t n = 0;
                    CHECK(exeR->Read(buf, sizeof(buf), &n, &err));
                    if (n == 0)
                        break;
                    got.insert(got.end(), buf, buf + n);
                }
                CHECK(got == fix.exe10US);
            }
        }

        // Wrong SHA-256 rejected.
        opts.expectedSha256 = std::string(64u, '0');
        CHECK(PcDowngrade::OpenPatchProvider(opts, &err) == nullptr);
    }

    // Default cache path discovery via cacheDir.
    {
        fs::path cacheDir = tmp.Path() / "cache";
        Bytes z = BuildPatchArchiveZip(fix, "JPD/files/patches/", true);
        WriteFile(cacheDir, PcDowngrade::DEFAULT_PATCHES_FILE, z);
        PcDowngrade::PatchSourceOptions opts;
        opts.cacheDir = PathStr(cacheDir);
        opts.expectedSha256 = PcDowngrade::Sha256Hex(z.data(), z.size());
        auto provider = PcDowngrade::OpenPatchProvider(opts, &err);
        CHECK(provider != nullptr);
    }

    // Extracted patches directory provider.
    {
        fs::path dirRoot = tmp.Path() / "extracted";
        for (const auto &kv : fix.patches)
            WriteFile(dirRoot / "JPD" / "files" / "patches", kv.first + ".jpp", kv.second);
        WriteFile(dirRoot / "JPD" / "files" / "patches", "Game.JPP", fix.exe10US);

        PcDowngrade::PatchSourceOptions opts;
        opts.path = PathStr(dirRoot);
        auto provider = PcDowngrade::OpenPatchProvider(opts, &err);
        CHECK(provider != nullptr);
        if (provider) {
            CHECK(provider->OpenPatch("audio/config/traklkup.dat", &err) != nullptr);
            CHECK(provider->OpenExecutable(&err) != nullptr);
        }
    }
}

void TestEndToEndNonDestructiveDowngrade()
{
    std::printf("  [TEST] End-to-end non-destructive downgrade (RGL, 3DS, Steam, 2.0, 1.01, DataOnly, 1.0)...\n");

    SyntheticFixture fix = MakeSyntheticFixture();
    TempDir tmp("e2e");

    Bytes zipBytes = BuildPatchArchiveZip(fix, "JPD/files/patches/", true);
    WriteFile(tmp.Path(), "JPD_WithPatches.zip", zipBytes);
    std::string err;
    auto zipProvider = PcDowngrade::OpenZipPatchProvider(
        PathStr(tmp.Path() / "JPD_WithPatches.zip"),
        PcDowngrade::Sha256Hex(zipBytes.data(), zipBytes.size()), &err);
    CHECK(zipProvider != nullptr);

    // 1. Full RGL downgrade -> non-destructive check + verify!
    {
        fs::path srcDir = tmp.Path() / "rgl_src";
        fs::path outDir = tmp.Path() / "rgl_out";

        WriteFile(srcDir, "gta_sa.exe", fix.exeRGL);
        for (const auto &kv : fix.srcData)
            WriteFile(srcDir, kv.first, kv.second);
        WriteFile(srcDir, "text/american.gxt", ToBytes("GXT-DATA"));
        WriteFile(srcDir, "stream.ini", ToBytes("memory 13500"));
        WriteFile(srcDir, "movies/GTAtitles.mpg", ToBytes("MPEG-INTRO"));
        WriteFile(srcDir, "eax.dll", ToBytes("EAX-DLL"));
        // Excluded extras and backups.
        WriteFile(srcDir, "index.bin", ToBytes("RGL-INDEX"));
        WriteFile(srcDir, "MTLX.dll", ToBytes("RGL-MTLX"));
        WriteFile(srcDir, "models/gta3.img.jpb", ToBytes("BACKUP-JPB"));
        WriteFile(srcDir, "data/script/main.scm.bak", ToBytes("BACKUP-BAK"));
        WriteFile(srcDir, "stream.ini.orig", ToBytes("BACKUP-ORIG"));
        WriteFile(srcDir, "stream.ini.old", ToBytes("BACKUP-OLD"));
        WriteFile(srcDir, "stream.ini~", ToBytes("BACKUP-TILDE"));

        auto beforeSrc = SnapshotDir(srcDir);

        std::vector<std::string> logs;
        PcDowngrade::Options opts;
        opts.sourceDir = PathStr(srcDir);
        opts.outputDir = PathStr(outDir);
        opts.for3DS = false;
        opts.jobs = 4;
        opts.provider = zipProvider.get();
        opts.manifest = &fix.manifest;
        opts.log = [&](const std::string &line) { logs.push_back(line); };

        PcDowngrade::Result res;
        CHECK(PcDowngrade::Run(opts, &res, &err));
        CHECK(res.edition == PcDowngrade::EditionRGL);
        CHECK(res.patchedFiles == 3);
        CHECK(res.exeReplaced);
        CHECK(res.skippedFiles == 7);
        CHECK(!logs.empty());

        // Source folder must remain 100% untouched.
        CHECK(SnapshotDir(srcDir) == beforeSrc);

        auto outSnap = SnapshotDir(outDir);
        for (const auto &kv : fix.targetData) {
            CHECK(outSnap[kv.first] == PcDowngrade::Sha256Hex(kv.second.data(), kv.second.size()));
        }
        CHECK(outSnap["gta_sa.exe"] == PcDowngrade::Sha256Hex(fix.exe10US.data(), fix.exe10US.size()));
        CHECK(outSnap.count("gta-sa.exe") == 0u);
        CHECK(outSnap.count("text/american.gxt") == 1u);
        CHECK(outSnap.count("stream.ini") == 1u);
        CHECK(outSnap.count("movies/GTAtitles.mpg") == 1u);
        CHECK(outSnap.count("eax.dll") == 1u);
        CHECK(outSnap.count("index.bin") == 0u);
        CHECK(outSnap.count("MTLX.dll") == 0u);
        CHECK(outSnap.count("models/gta3.img.jpb") == 0u);
        CHECK(outSnap.count("stream.ini~") == 0u);

        PcDowngrade::VerifyResult vres;
        CHECK(PcDowngrade::Verify(PathStr(outDir), false, &vres, &err, 2, &fix.manifest));
        CHECK(vres.OK());
        CHECK(vres.passed == 4);
    }

    // 2. 3DS filter mode (/3ds/gtasa/ preparation).
    {
        fs::path srcDir = tmp.Path() / "3ds_src";
        fs::path outDir = tmp.Path() / "3ds_out";

        WriteFile(srcDir, "gta_sa.exe", fix.exeRGL);
        for (const auto &kv : fix.srcData)
            WriteFile(srcDir, kv.first, kv.second);
        WriteFile(srcDir, "anim/cuts.img", ToBytes("ANIM-DATA"));
        WriteFile(srcDir, "text/american.gxt", ToBytes("GXT-DATA"));
        WriteFile(srcDir, "stream.ini", ToBytes("memory 13500"));
        WriteFile(srcDir, "gta3.ini", ToBytes("CONFIG"));
        WriteFile(srcDir, "movies/GTAtitles.mpg", ToBytes("MOVIE"));
        WriteFile(srcDir, "vorbis.dll", ToBytes("DLL"));
        WriteFile(srcDir, "data/helper.dll", ToBytes("NESTED-DLL"));
        WriteFile(srcDir, "models/tool.exe", ToBytes("NESTED-EXE"));
        WriteFile(srcDir, "ReadMe.txt", ToBytes("README"));
        WriteFile(srcDir, "audio/CONFIG/TrakLkup.dat.jpb", ToBytes("BACKUP"));

        auto beforeSrc = SnapshotDir(srcDir);

        PcDowngrade::Options opts;
        opts.sourceDir = PathStr(srcDir);
        opts.outputDir = PathStr(outDir);
        opts.for3DS = true;
        opts.jobs = 3;
        opts.provider = zipProvider.get();
        opts.manifest = &fix.manifest;

        PcDowngrade::Result res;
        CHECK(PcDowngrade::Run(opts, &res, &err));
        CHECK(!res.exeReplaced);
        CHECK(res.patchedFiles == 3);
        CHECK(SnapshotDir(srcDir) == beforeSrc);

        auto outSnap = SnapshotDir(outDir);
        CHECK(outSnap.count("audio/CONFIG/TrakLkup.dat") == 1u);
        CHECK(outSnap.count("data/script/main.scm") == 1u);
        CHECK(outSnap.count("models/gta3.img") == 1u);
        CHECK(outSnap.count("anim/cuts.img") == 1u);
        CHECK(outSnap.count("text/american.gxt") == 1u);
        CHECK(outSnap.count("stream.ini") == 1u);
        CHECK(outSnap.count("gta3.ini") == 1u);
        CHECK(outSnap.count("gta_sa.exe") == 0u);
        CHECK(outSnap.count("movies/GTAtitles.mpg") == 0u);
        CHECK(outSnap.count("vorbis.dll") == 0u);
        CHECK(outSnap.count("data/helper.dll") == 0u);
        CHECK(outSnap.count("models/tool.exe") == 0u);
        CHECK(outSnap.count("ReadMe.txt") == 0u);

        PcDowngrade::VerifyResult vres;
        CHECK(PcDowngrade::Verify(PathStr(outDir), true, &vres, &err, 2, &fix.manifest));
        CHECK(vres.OK());
        CHECK(vres.passed == 3);
    }

    // 3. Steam writes both gta_sa.exe and gta-sa.exe.
    {
        fs::path srcDir = tmp.Path() / "steam_src";
        fs::path outDir = tmp.Path() / "steam_out";
        WriteFile(srcDir, "gta-sa.exe", fix.exeSteam);
        for (const auto &kv : fix.srcData)
            WriteFile(srcDir, kv.first, kv.second);

        PcDowngrade::Options opts;
        opts.sourceDir = PathStr(srcDir);
        opts.outputDir = PathStr(outDir);
        opts.jobs = 2;
        opts.provider = zipProvider.get();
        opts.manifest = &fix.manifest;

        PcDowngrade::Result res;
        CHECK(PcDowngrade::Run(opts, &res, &err));
        CHECK(res.edition == PcDowngrade::EditionSteam);
        CHECK(res.exeReplaced);
        CHECK(ReadFile(outDir / "gta_sa.exe") == fix.exe10US);
        CHECK(ReadFile(outDir / "gta-sa.exe") == fix.exe10US);
    }

    // 4. Retail 2.0 patches only V2Patch files (omitting audio patches from provider proves they are not requested).
    {
        Bytes v2Zip = BuildPatchArchiveZip(fix, "patches/", false, true);
        auto v2Provider = PcDowngrade::OpenMemoryZipPatchProvider(v2Zip.data(), v2Zip.size(), &err);
        CHECK(v2Provider != nullptr);

        fs::path srcDir = tmp.Path() / "v2_src";
        fs::path outDir = tmp.Path() / "v2_out";
        WriteFile(srcDir, "gta_sa.exe", fix.exe20);
        WriteFile(srcDir, "audio/CONFIG/TrakLkup.dat", fix.altTrakLkup);
        WriteFile(srcDir, "data/script/main.scm", fix.srcData["data/script/main.scm"]);
        WriteFile(srcDir, "models/gta3.img", fix.srcData["models/gta3.img"]);

        PcDowngrade::Options opts;
        opts.sourceDir = PathStr(srcDir);
        opts.outputDir = PathStr(outDir);
        opts.jobs = 2;
        opts.provider = v2Provider.get();
        opts.manifest = &fix.manifest;

        PcDowngrade::Result res;
        CHECK(PcDowngrade::Run(opts, &res, &err));
        CHECK(res.edition == PcDowngrade::Edition20);
        CHECK(res.patchedFiles == 2);

        PcDowngrade::VerifyResult vres;
        CHECK(PcDowngrade::Verify(PathStr(outDir), false, &vres, &err, 2, &fix.manifest));
        CHECK(vres.OK());
    }

    // 5. Retail 1.01 needs no provider in 3DS mode, and DataOnly patches all files.
    {
        fs::path srcDir = tmp.Path() / "v101_src";
        fs::path out3DS = tmp.Path() / "v101_3ds";
        WriteFile(srcDir, "gta_sa.exe", fix.exe101);
        WriteFile(srcDir, "audio/CONFIG/TrakLkup.dat", fix.altTrakLkup);
        WriteFile(srcDir, "data/script/main.scm", fix.targetData["data/script/main.scm"]);
        WriteFile(srcDir, "models/gta3.img", fix.targetData["models/gta3.img"]);

        PcDowngrade::Options opts;
        opts.sourceDir = PathStr(srcDir);
        opts.outputDir = PathStr(out3DS);
        opts.for3DS = true;
        opts.jobs = 2;
        opts.provider = nullptr;
        opts.manifest = &fix.manifest;

        PcDowngrade::Result res;
        CHECK(PcDowngrade::Run(opts, &res, &err));
        CHECK(res.edition == PcDowngrade::Edition101);
        CHECK(res.patchedFiles == 0);
        CHECK(!res.exeReplaced);
    }
    {
        fs::path srcDir = tmp.Path() / "dataonly_src";
        fs::path outDir = tmp.Path() / "dataonly_out";
        for (const auto &kv : fix.srcData)
            WriteFile(srcDir, kv.first, kv.second);

        PcDowngrade::Options opts;
        opts.sourceDir = PathStr(srcDir);
        opts.outputDir = PathStr(outDir);
        opts.for3DS = true;
        opts.jobs = 2;
        opts.provider = zipProvider.get();
        opts.manifest = &fix.manifest;

        PcDowngrade::Result res;
        CHECK(PcDowngrade::Run(opts, &res, &err));
        CHECK(res.edition == PcDowngrade::EditionDataOnly);
        CHECK(res.patchedFiles == 3);
        CHECK(!res.exeReplaced);

        PcDowngrade::VerifyResult vres;
        CHECK(PcDowngrade::Verify(PathStr(outDir), true, &vres, &err, 2, &fix.manifest));
        CHECK(vres.OK());
    }

    // 6. Edition10 copies cleanly without provider and verifies manifest digests.
    {
        fs::path srcDir = tmp.Path() / "v10_src";
        fs::path outDir = tmp.Path() / "v10_out";
        WriteFile(srcDir, "gta_sa.exe", fix.exe10EU);
        WriteFile(srcDir, "audio/CONFIG/TrakLkup.dat", fix.altTrakLkup);
        WriteFile(srcDir, "data/script/main.scm", fix.targetData["data/script/main.scm"]);
        WriteFile(srcDir, "models/gta3.img", fix.targetData["models/gta3.img"]);
        WriteFile(srcDir, "stream.ini", ToBytes("memory 13500"));

        PcDowngrade::Options opts;
        opts.sourceDir = PathStr(srcDir);
        opts.outputDir = PathStr(outDir);
        opts.jobs = 2;
        opts.provider = nullptr;
        opts.manifest = &fix.manifest;

        PcDowngrade::Result res;
        CHECK(PcDowngrade::Run(opts, &res, &err));
        CHECK(res.edition == PcDowngrade::Edition10);
        CHECK(res.patchedFiles == 0);
        CHECK(!res.exeReplaced);

        PcDowngrade::VerifyResult vres;
        CHECK(PcDowngrade::Verify(PathStr(outDir), false, &vres, &err, 2, &fix.manifest));
        CHECK(vres.OK());
    }

    // 7. Corrupt patch output is rejected and removed from output directory.
    {
        SyntheticFixture badFix = fix;
        badFix.patches["data/script/main.scm"] = BuildPatchEqlModIns(0, {}, ToBytes("WRONG-OUTPUT"));
        Bytes badZip = BuildPatchArchiveZip(badFix, "JPD/files/patches/", false);
        auto badProvider = PcDowngrade::OpenMemoryZipPatchProvider(badZip.data(), badZip.size(), &err);
        CHECK(badProvider != nullptr);

        fs::path srcDir = tmp.Path() / "bad_src";
        fs::path outDir = tmp.Path() / "bad_out";
        WriteFile(srcDir, "gta_sa.exe", fix.exeRGL);
        for (const auto &kv : fix.srcData)
            WriteFile(srcDir, kv.first, kv.second);

        PcDowngrade::Options opts;
        opts.sourceDir = PathStr(srcDir);
        opts.outputDir = PathStr(outDir);
        opts.jobs = 2;
        opts.provider = badProvider.get();
        opts.manifest = &fix.manifest;

        PcDowngrade::Result res;
        CHECK(!PcDowngrade::Run(opts, &res, &err));
        CHECK(err.find("data/script/main.scm") != std::string::npos);
        CHECK(!fs::exists(outDir / "data" / "script" / "main.scm"));
    }

    // 8. Verify reports OK, Mismatch, and Missing cleanly.
    {
        fs::path vDir = tmp.Path() / "verify_mixed";
        WriteFile(vDir, "gta_sa.exe", fix.exe10US);
        WriteFile(vDir, "audio/config/traklkup.dat", fix.altTrakLkup);
        WriteFile(vDir, "data/script/main.scm", ToBytes("CORRUPTED-MAIN-SCM"));

        PcDowngrade::VerifyResult vres;
        CHECK(PcDowngrade::Verify(PathStr(vDir), false, &vres, &err, 2, &fix.manifest));
        CHECK(!vres.OK());
        CHECK(vres.passed == 2);
        CHECK(vres.failed == 1);
        CHECK(vres.missing == 1);

        std::map<std::string, PcDowngrade::FileCheckStatus> statusMap;
        for (const auto &c : vres.checks)
            statusMap[c.path] = c.status;
        CHECK(statusMap["gta_sa.exe"] == PcDowngrade::FileCheckStatus::OK);
        CHECK(statusMap["audio/CONFIG/TrakLkup.dat"] == PcDowngrade::FileCheckStatus::OK);
        CHECK(statusMap["data/script/main.scm"] == PcDowngrade::FileCheckStatus::Mismatch);
        CHECK(statusMap["models/gta3.img"] == PcDowngrade::FileCheckStatus::Missing);
    }
}

void TestJojoDiffSeekAndReadBounds()
{
    const Bytes data = ToBytes("0123456789ABCDEF");
    JojoDiff::MemoryRandomReader reader(data.data(), data.size());
    std::string err;
    int64_t pos = 0;

    // INT64_MIN negative seek fails cleanly without signed overflow UB.
    const int64_t kMinI64 = std::numeric_limits<int64_t>::min();
    CHECK(!reader.Seek(kMinI64, JojoDiff::SeekOrigin::Start, &pos, &err));
    CHECK(!reader.Seek(kMinI64, JojoDiff::SeekOrigin::Current, &pos, &err));
    CHECK(!reader.Seek(kMinI64, JojoDiff::SeekOrigin::End, &pos, &err));

    // Reading with maxBytes = SIZE_MAX clamps safely to remaining bytes.
    uint8_t out[32] = {};
    size_t got = 0;
    CHECK(reader.Read(out, std::numeric_limits<size_t>::max(), &got, &err));
    CHECK(got == data.size());
    CHECK(std::memcmp(out, data.data(), data.size()) == 0);

#ifndef _WIN32
    // FileRandomReader rejects directories cleanly on POSIX.
    TempDir dirTmp("jojo_dir");
    JojoDiff::FileRandomReader dirReader;
    CHECK(!dirReader.Open(PathStr(dirTmp.Path()), &err));
#endif
}

void TestHardeningAndSymlinkProtection()
{
    std::printf("  [TEST] Symlink protection, ZIP caps/ZIP64, cancel, and Edition20/101 verify...\n");
    SyntheticFixture fix = MakeSyntheticFixture();
    TempDir tmp("hardening");
    std::string err;

    // 1. ZipReader move OpenMemory, maxOutputBytes cap, cancel flag, and ZIP64 locator checks.
    {
        Bytes big(4096, 'A');
        Bytes z = BuildZip({
            {"big.bin", big, ZipReader::METHOD_DEFLATE, false, false, false, {}, false, 0, false, 0, 0},
        });
        ZipReader::Archive a;
        Bytes zCopy = z;
        CHECK(a.OpenMemory(std::move(zCopy), &err));
        Bytes out;
        CHECK(!a.ReadEntry(0u, &out, &err, 1024u));
        CHECK(out.empty());

        std::atomic<bool> cancel{true};
        CHECK(!a.ReadEntry(0u, &out, &err, 0u, &cancel));
        CHECK(err.find("cancelled") != std::string::npos);

        CHECK(a.ReadEntry(0u, &out, &err, 4096u));
        CHECK(out == big);

        // InflateRaw maxOutputBytes cap.
        Bytes deflated = DeflateFixedEncode(big);
        CHECK(!ZipReader::InflateRaw(deflated.data(), deflated.size(), &out, &err, 512u));
        CHECK(out.empty());
        CHECK(ZipReader::InflateRaw(deflated.data(), deflated.size(), &out, &err, 4096u));
        CHECK(out == big);

        // Corrupted ZIP64 locator (totalDisks != 1) is rejected.
        Bytes z64 = BuildZip({
            {"z64.bin", ToBytes("zip64-payload"), ZipReader::METHOD_STORE, false, true, false, {}, false, 0, false, 0,
             0},
        });
        const uint8_t locSig[4] = {0x50u, 0x4Bu, 0x06u, 0x07u};
        auto locIt = std::search(z64.begin(), z64.end(), locSig, locSig + 4);
        CHECK(locIt != z64.end());
        if (locIt != z64.end() && static_cast<size_t>(z64.end() - locIt) >= 20u) {
            size_t locPos = static_cast<size_t>(locIt - z64.begin());
            z64[locPos + 16] = 2u;  // totalDisks = 2 (multi-disk unsupported).
            ZipReader::Archive bad64;
            CHECK(!bad64.OpenMemory(z64.data(), z64.size(), &err));
        }

        // OpenPatch rejects drive letters and embedded NULs.
        Bytes pZip = BuildPatchArchiveZip(fix, "patches/", false);
        auto prov = PcDowngrade::OpenMemoryZipPatchProvider(pZip.data(), pZip.size(), &err);
        CHECK(prov != nullptr);
        if (prov) {
            CHECK(prov->OpenPatch("C:/windows/system.ini", &err) == nullptr);
            std::string nulQuery = "data/script/main.scm";
            nulQuery[4] = '\0';
            CHECK(prov->OpenPatch(nulQuery, &err) == nullptr);
        }
    }

    // 2. OpenPatchProvider honors cancel flag.
    {
        Bytes z = BuildPatchArchiveZip(fix, "patches/", false);
        WriteFile(tmp.Path(), "cancel_patches.zip", z);
        std::atomic<bool> cancel{true};
        PcDowngrade::PatchSourceOptions pOpts;
        pOpts.path = PathStr(tmp.Path() / "cancel_patches.zip");
        pOpts.expectedSha256 = PcDowngrade::Sha256Hex(z.data(), z.size());
        pOpts.cancel = &cancel;
        auto prov = PcDowngrade::OpenPatchProvider(pOpts, &err);
        CHECK(prov == nullptr);
        CHECK(err.find("cancelled") != std::string::npos);
    }

    // 3. Edition20 and Edition101 verify unpatched copied manifest files against PC 1.0 digests.
    {
        Bytes v2Zip = BuildPatchArchiveZip(fix, "patches/", false, true);
        auto v2Provider = PcDowngrade::OpenMemoryZipPatchProvider(v2Zip.data(), v2Zip.size(), &err);
        CHECK(v2Provider != nullptr);

        fs::path srcDir = tmp.Path() / "v2_corrupt_src";
        fs::path outDir = tmp.Path() / "v2_corrupt_out";
        WriteFile(srcDir, "gta_sa.exe", fix.exe20);
        WriteFile(srcDir, "audio/CONFIG/TrakLkup.dat", ToBytes("CORRUPTED-TRAKLKUP"));
        WriteFile(srcDir, "data/script/main.scm", fix.srcData["data/script/main.scm"]);
        WriteFile(srcDir, "models/gta3.img", fix.srcData["models/gta3.img"]);

        PcDowngrade::Options opts;
        opts.sourceDir = PathStr(srcDir);
        opts.outputDir = PathStr(outDir);
        opts.jobs = 2;
        opts.provider = v2Provider.get();
        opts.manifest = &fix.manifest;
        PcDowngrade::Result res;
        CHECK(!PcDowngrade::Run(opts, &res, &err));
        CHECK(!fs::exists(outDir / "audio" / "CONFIG" / "TrakLkup.dat"));

        fs::path src101 = tmp.Path() / "v101_corrupt_src";
        fs::path out101 = tmp.Path() / "v101_corrupt_out";
        WriteFile(src101, "gta_sa.exe", fix.exe101);
        WriteFile(src101, "audio/CONFIG/TrakLkup.dat", fix.altTrakLkup);
        WriteFile(src101, "data/script/main.scm", ToBytes("CORRUPTED-101-SCM"));
        WriteFile(src101, "models/gta3.img", fix.targetData["models/gta3.img"]);

        PcDowngrade::Options opts101;
        opts101.sourceDir = PathStr(src101);
        opts101.outputDir = PathStr(out101);
        opts101.for3DS = true;
        opts101.jobs = 2;
        opts101.manifest = &fix.manifest;
        CHECK(!PcDowngrade::Run(opts101, &res, &err));
        CHECK(!fs::exists(out101 / "data" / "script" / "main.scm"));
    }

#ifndef _WIN32
    // 4. Symlink output subdirectory, target file, .tmp file, and dangling symlink are refused without touching source.
    {
        fs::path srcDir = tmp.Path() / "sym_src";
        WriteFile(srcDir, "gta_sa.exe", fix.exe10EU);
        WriteFile(srcDir, "audio/CONFIG/TrakLkup.dat", fix.altTrakLkup);
        WriteFile(srcDir, "data/script/main.scm", fix.targetData["data/script/main.scm"]);
        WriteFile(srcDir, "models/gta3.img", fix.targetData["models/gta3.img"]);
        WriteFile(srcDir, "stream.ini", ToBytes("memory 13500"));
        const auto beforeSrc = SnapshotDir(srcDir);

        // 4a. Dangling symlink (with and without trailing separator) at outputDir rejected by ValidateDirs.
        fs::path dangling = tmp.Path() / "dangling_out";
        std::error_code symEc;
        fs::create_symlink(tmp.Path() / "does_not_exist_target", dangling, symEc);
        if (!symEc) {
            CHECK(!PcDowngrade::ValidateDirs(PathStr(srcDir), PathStr(dangling), &err));
            CHECK(!PcDowngrade::ValidateDirs(PathStr(srcDir), PathStr(dangling) + "/", &err));
        }

        // 4a-live. Live directory symlink with trailing slash rejected by ValidateDirs.
        fs::path liveTarget = tmp.Path() / "live_target";
        fs::create_directories(liveTarget);
        fs::path liveLink = tmp.Path() / "live_link";
        fs::create_directory_symlink(liveTarget, liveLink, symEc);
        if (!symEc) {
            CHECK(!PcDowngrade::ValidateDirs(PathStr(srcDir), PathStr(liveLink), &err));
            CHECK(!PcDowngrade::ValidateDirs(PathStr(srcDir), PathStr(liveLink) + "/", &err));
        }

        // 4e. Stale regular .tmp file does not block downgrade output creation.
        {
            fs::path outStale = tmp.Path() / "out_stale_tmp";
            fs::create_directories(outStale);
            WriteFile(outStale, "stream.ini.tmp", ToBytes("STALE"));
            PcDowngrade::Options opts;
            opts.sourceDir = PathStr(srcDir);
            opts.outputDir = PathStr(outStale);
            opts.for3DS = true;
            opts.jobs = 2;
            opts.manifest = &fix.manifest;
            PcDowngrade::Result res;
            CHECK(PcDowngrade::Run(opts, &res, &err));
            CHECK(ReadFile(outStale / "stream.ini") == ToBytes("memory 13500"));
        }

        // 4b. Symlink subdirectory inside existing outputDir pointing back into srcDir is refused.
        fs::path outSubSym = tmp.Path() / "out_sub_sym";
        fs::create_directories(outSubSym);
        fs::create_directory_symlink(srcDir / "data", outSubSym / "data", symEc);
        if (!symEc) {
            PcDowngrade::Options opts;
            opts.sourceDir = PathStr(srcDir);
            opts.outputDir = PathStr(outSubSym);
            opts.for3DS = true;
            opts.jobs = 2;
            opts.manifest = &fix.manifest;
            PcDowngrade::Result res;
            CHECK(!PcDowngrade::Run(opts, &res, &err));
            CHECK(SnapshotDir(srcDir) == beforeSrc);
        }

        // 4c. Symlink target file inside existing outputDir is refused without overwriting victim.
        fs::path victim = tmp.Path() / "victim.txt";
        WriteFile(tmp.Path(), "victim.txt", ToBytes("VICTIM-UNTOUCHED"));
        fs::path outFileSym = tmp.Path() / "out_file_sym";
        fs::create_directories(outFileSym);
        fs::create_symlink(victim, outFileSym / "stream.ini", symEc);
        if (!symEc) {
            PcDowngrade::Options opts;
            opts.sourceDir = PathStr(srcDir);
            opts.outputDir = PathStr(outFileSym);
            opts.for3DS = true;
            opts.jobs = 2;
            opts.manifest = &fix.manifest;
            PcDowngrade::Result res;
            CHECK(!PcDowngrade::Run(opts, &res, &err));
            CHECK(ReadFile(victim) == ToBytes("VICTIM-UNTOUCHED"));
            CHECK(SnapshotDir(srcDir) == beforeSrc);
        }

        // 4d. Symlink .tmp file inside existing outputDir is refused without overwriting victim.
        fs::path outTmpSym = tmp.Path() / "out_tmp_sym";
        fs::create_directories(outTmpSym);
        fs::create_symlink(victim, outTmpSym / "stream.ini.tmp", symEc);
        if (!symEc) {
            PcDowngrade::Options opts;
            opts.sourceDir = PathStr(srcDir);
            opts.outputDir = PathStr(outTmpSym);
            opts.for3DS = true;
            opts.jobs = 2;
            opts.manifest = &fix.manifest;
            PcDowngrade::Result res;
            CHECK(!PcDowngrade::Run(opts, &res, &err));
            CHECK(ReadFile(victim) == ToBytes("VICTIM-UNTOUCHED"));
            CHECK(SnapshotDir(srcDir) == beforeSrc);
        }
    }
#endif
}

}  // namespace

int main()
{
    std::printf("Running pc_downgrade C++17 unit tests...\n");
    TestJojoDiffOpcodesAndErrors();
    TestJojoDiffSeekAndReadBounds();
    TestZipReaderAndDeflate();
    TestMd5AndSha256Vectors();
    TestDefaultManifestAndFilters();
    TestEditionDetection();
    TestValidateDirsAndProviders();
    TestEndToEndNonDestructiveDowngrade();
    TestHardeningAndSymlinkProtection();

    if (gFailures == 0) {
        std::printf("ALL pc_downgrade TESTS PASSED (0 failures)\n");
        return 0;
    }
    std::fprintf(stderr, "pc_downgrade TESTS FAILED: %d failure(s)\n", gFailures);
    return 1;
}
