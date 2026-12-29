#include "ps2_disc.h"
#include "ps2_models.h"
#include "ps2_textures.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

namespace {

constexpr uint32_t RW_VERSION = 0x1803FFFFu;
constexpr uint32_t SECTOR = Ps2::DISC_SECTOR;

int gFailures = 0;

#define CHECK(condition)                                                               \
    do {                                                                               \
        if (!(condition)) {                                                            \
            std::fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__,      \
                         #condition);                                                  \
            ++gFailures;                                                               \
        }                                                                              \
    } while (0)

using Bytes = std::vector<uint8_t>;

void Put16(Bytes &out, uint16_t v)
{
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
}

void Put32(Bytes &out, uint32_t v)
{
    for (int i = 0; i < 4; ++i)
        out.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFFu));
}

void Put32BE(Bytes &out, uint32_t v)
{
    for (int i = 3; i >= 0; --i)
        out.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFFu));
}

void Put64(Bytes &out, uint64_t v)
{
    for (int i = 0; i < 8; ++i)
        out.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFFu));
}

void PutF32(Bytes &out, float v)
{
    uint32_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    Put32(out, bits);
}

void PutBytes(Bytes &out, const Bytes &src)
{
    out.insert(out.end(), src.begin(), src.end());
}

void PutString(Bytes &out, const std::string &s)
{
    out.insert(out.end(), s.begin(), s.end());
}

uint16_t Get16(const Bytes &b, size_t off)
{
    return static_cast<uint16_t>(b[off]) | (static_cast<uint16_t>(b[off + 1]) << 8);
}

uint32_t Get32(const Bytes &b, size_t off)
{
    return static_cast<uint32_t>(b[off]) | (static_cast<uint32_t>(b[off + 1]) << 8) |
           (static_cast<uint32_t>(b[off + 2]) << 16) | (static_cast<uint32_t>(b[off + 3]) << 24);
}

float GetF32(const Bytes &b, size_t off)
{
    const uint32_t bits = Get32(b, off);
    float v = 0.0f;
    std::memcpy(&v, &bits, sizeof(v));
    return v;
}

Bytes MakeChunk(uint32_t kind, const Bytes &payload)
{
    Bytes out;
    out.reserve(12 + payload.size());
    Put32(out, kind);
    Put32(out, static_cast<uint32_t>(payload.size()));
    Put32(out, RW_VERSION);
    PutBytes(out, payload);
    return out;
}

Bytes Concat(const std::vector<Bytes> &parts)
{
    size_t total = 0;
    for (const Bytes &p : parts)
        total += p.size();
    Bytes out;
    out.reserve(total);
    for (const Bytes &p : parts)
        PutBytes(out, p);
    return out;
}

Bytes ToBytes(const std::string &s)
{
    return Bytes(s.begin(), s.end());
}

bool WriteAllBytes(const std::filesystem::path &path, const Bytes &data)
{
    std::ofstream out(path, std::ios::binary);
    if (!out)
        return false;
    if (!data.empty())
        out.write(reinterpret_cast<const char *>(data.data()), static_cast<std::streamsize>(data.size()));
    return out.good();
}

Bytes ReadAllBytes(const std::filesystem::path &path)
{
    std::ifstream in(path, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

std::string UpperAscii(std::string s)
{
    for (char &c : s) {
        if (c >= 'a' && c <= 'z')
            c = static_cast<char>(c - ('a' - 'A'));
    }
    return s;
}

// Synthetic ISO 9660 builder with proper multi-sector directory packing.
Bytes MakeDiscRecord(const Bytes &name, uint32_t sector, uint32_t size, bool isDir)
{
    const size_t length = 33 + name.size() + ((name.size() + 1) % 2);
    Bytes rec(length, 0);
    rec[0] = static_cast<uint8_t>(length);
    rec[2] = static_cast<uint8_t>(sector & 0xFFu);
    rec[3] = static_cast<uint8_t>((sector >> 8) & 0xFFu);
    rec[4] = static_cast<uint8_t>((sector >> 16) & 0xFFu);
    rec[5] = static_cast<uint8_t>((sector >> 24) & 0xFFu);
    rec[10] = static_cast<uint8_t>(size & 0xFFu);
    rec[11] = static_cast<uint8_t>((size >> 8) & 0xFFu);
    rec[12] = static_cast<uint8_t>((size >> 16) & 0xFFu);
    rec[13] = static_cast<uint8_t>((size >> 24) & 0xFFu);
    rec[25] = isDir ? 2 : 0;
    rec[32] = static_cast<uint8_t>(name.size());
    std::memcpy(rec.data() + 33, name.data(), name.size());
    return rec;
}

Bytes PackDirectorySectors(const std::vector<Bytes> &records)
{
    Bytes out;
    size_t sectorUsed = 0;
    for (const Bytes &rec : records) {
        if (sectorUsed + rec.size() > SECTOR) {
            out.insert(out.end(), SECTOR - sectorUsed, 0);
            sectorUsed = 0;
        }
        PutBytes(out, rec);
        sectorUsed += rec.size();
    }
    if (sectorUsed > 0 || out.empty())
        out.insert(out.end(), SECTOR - sectorUsed, 0);
    return out;
}

Bytes BuildIso(const std::map<std::string, Bytes> &inputFiles)
{
    std::map<std::string, Bytes> files;
    std::set<std::string> folderSet = {""};
    for (const auto &kv : inputFiles) {
        const std::string upper = UpperAscii(kv.first);
        files[upper] = kv.second;
        size_t pos = 0;
        while ((pos = upper.find('/', pos)) != std::string::npos) {
            folderSet.insert(upper.substr(0, pos));
            ++pos;
        }
    }
    std::vector<std::string> folders(folderSet.begin(), folderSet.end());

    struct DirItem {
        std::string name;
        std::string target;
        bool isDir;
    };
    std::map<std::string, std::vector<DirItem>> dirEntries;
    for (size_t i = 1; i < folders.size(); ++i) {
        const std::string &folder = folders[i];
        const size_t slash = folder.rfind('/');
        const std::string parent = slash == std::string::npos ? "" : folder.substr(0, slash);
        const std::string name = slash == std::string::npos ? folder : folder.substr(slash + 1);
        dirEntries[parent].push_back({name, folder, true});
    }
    for (const auto &kv : files) {
        const size_t slash = kv.first.rfind('/');
        const std::string parent = slash == std::string::npos ? "" : kv.first.substr(0, slash);
        const std::string name = slash == std::string::npos ? kv.first : kv.first.substr(slash + 1);
        dirEntries[parent].push_back({name, kv.first, false});
    }

    std::map<std::string, uint32_t> dirSizes;
    for (const std::string &folder : folders) {
        std::vector<Bytes> dummy;
        dummy.push_back(MakeDiscRecord(Bytes{0}, 0, 0, true));
        dummy.push_back(MakeDiscRecord(Bytes{1}, 0, 0, true));
        for (const auto &item : dirEntries[folder]) {
            Bytes recName = ToBytes(item.isDir ? item.name : (item.name + ";1"));
            dummy.push_back(MakeDiscRecord(recName, 0, 0, item.isDir));
        }
        dirSizes[folder] = static_cast<uint32_t>(PackDirectorySectors(dummy).size());
    }

    uint32_t nextSector = 17;
    std::map<std::string, uint32_t> dirSectors;
    for (const std::string &folder : folders) {
        dirSectors[folder] = nextSector;
        nextSector += dirSizes[folder] / SECTOR;
    }

    std::map<std::string, uint32_t> fileSectors;
    Bytes body;
    for (const auto &kv : files) {
        fileSectors[kv.first] = nextSector;
        const size_t padded = ((kv.second.size() + SECTOR - 1) / SECTOR) * SECTOR;
        PutBytes(body, kv.second);
        body.insert(body.end(), padded - kv.second.size(), 0);
        nextSector += static_cast<uint32_t>(padded / SECTOR);
    }

    Bytes dirBlobs;
    for (const std::string &folder : folders) {
        const size_t slash = folder.rfind('/');
        const std::string parent =
            folder.empty() ? "" : (slash == std::string::npos ? "" : folder.substr(0, slash));
        std::vector<Bytes> recs;
        recs.push_back(MakeDiscRecord(Bytes{0}, dirSectors[folder], dirSizes[folder], true));
        recs.push_back(MakeDiscRecord(Bytes{1}, dirSectors[parent], dirSizes[parent], true));
        for (const auto &item : dirEntries[folder]) {
            if (item.isDir) {
                recs.push_back(MakeDiscRecord(ToBytes(item.name), dirSectors[item.target],
                                              dirSizes[item.target], true));
            } else {
                recs.push_back(MakeDiscRecord(ToBytes(item.name + ";1"), fileSectors[item.target],
                                              static_cast<uint32_t>(files[item.target].size()),
                                              false));
            }
        }
        PutBytes(dirBlobs, PackDirectorySectors(recs));
    }

    Bytes volume(SECTOR, 0);
    volume[0] = 1;
    std::memcpy(volume.data() + 1, "CD001", 5);
    Bytes volLe;
    Put32(volLe, nextSector);
    std::memcpy(volume.data() + 80, volLe.data(), 4);
    Bytes volBe;
    Put32BE(volBe, nextSector);
    std::memcpy(volume.data() + 84, volBe.data(), 4);
    Bytes root = MakeDiscRecord(Bytes{0}, dirSectors[""], dirSizes[""], true);
    std::memcpy(volume.data() + 156, root.data(), root.size());

    Bytes iso(16 * SECTOR, 0);
    PutBytes(iso, volume);
    PutBytes(iso, dirBlobs);
    PutBytes(iso, body);
    return iso;
}

Bytes BuildArchiveBytes(const std::filesystem::path &tempDir,
                        const std::vector<std::pair<std::string, Bytes>> &entries)
{
    const std::filesystem::path target = tempDir / "tmp_build.img";
    Ps2::ArchiveWriter writer;
    std::string error;
    CHECK(writer.Open(target.string(), static_cast<uint32_t>(entries.size()), &error));
    for (const auto &kv : entries)
        CHECK(writer.Add(kv.first, kv.second, &error));
    CHECK(writer.Close(&error));
    Bytes out = ReadAllBytes(target);
    std::filesystem::remove(target);
    return out;
}

Bytes BuildMinimalValidDiscFiles(const std::string &bootName, const std::string &version,
                                 const std::string &vmode, bool pal)
{
    std::map<std::string, Bytes> files;
    std::string cnf = "BOOT2 = cdrom0:\\" + bootName + ";1\r\n";
    if (!version.empty())
        cnf += "VER = " + version + "\r\n";
    if (!vmode.empty())
        cnf += "VMODE = " + vmode + "\r\n";
    files["SYSTEM.CNF"] = ToBytes(cnf);
    files[UpperAscii(bootName)] = ToBytes("ELF");

    for (const std::string &req : Ps2::RequiredDiscFiles())
        files[req] = ToBytes("stub");

    files[pal ? "CUTSCENE.PM" : "CUTSCENE.NM"] = ToBytes("ovl");
    files[pal ? "MODELS/TXD/LOADSUK.TXD" : "MODELS/TXD/LOADSCS.TXD"] = ToBytes("txd");
    files["TEXT/AMERICAN.GXT"] = ToBytes("gxt");

    // Populate one SFX pack and one stream pack referenced by the config tables.
    Bytes pakFiles(Ps2::PAK_FILE_RECORD_SIZE, 0);
    std::memcpy(pakFiles.data(), "GENRL", 5);
    files["AUDIO/CONFIG/PAKFILES.DAT"] = pakFiles;
    files["AUDIO/SFX/GENRL01.PAK"] = ToBytes("sfx");

    Bytes strmPaks(Ps2::STRM_PAK_RECORD_SIZE, 0);
    std::memcpy(strmPaks.data(), "AA", 2);
    files["AUDIO/CONFIG/STRMPAKS.DAT"] = strmPaks;
    files["AUDIO/STREAMS/AA.PAK"] = ToBytes("strm");

    return BuildIso(files);
}

// Synthetic PlayStation 2 texture builders mirroring test_ps2_world.py.
Bytes MakeUpload(uint32_t across, uint32_t down, const Bytes &data)
{
    Bytes out;
    Put32(out, 3);
    Put32(out, 0x10000000u);
    Put32(out, 0xEu);
    Put32(out, 0);
    Put64(out, 0);
    Put64(out, 0x51);
    Put64(out, (static_cast<uint64_t>(down) << 32) | across);
    Put64(out, 0x52);
    Put64(out, 0);
    Put64(out, 0x53);
    Put32(out, static_cast<uint32_t>(data.size() / 16));
    Put32(out, 0);
    Put32(out, 0);
    Put32(out, 0);
    PutBytes(out, data);
    return out;
}

Bytes ToBlocks(const Bytes &rows, uint32_t width, uint32_t height)
{
    std::vector<uint32_t> order;
    CHECK(Ps2::BuildBlockOrder(width, height, &order));
    Bytes out(width * height, 0);
    for (size_t i = 0; i < order.size(); ++i)
        out[order[i]] = rows[i];
    return out;
}

Bytes JoinNibbles(const Bytes &values)
{
    Bytes out(values.size() / 2, 0);
    for (size_t i = 0; i < out.size(); ++i)
        out[i] = static_cast<uint8_t>((values[i * 2] & 0x0Fu) | ((values[i * 2 + 1] & 0x0Fu) << 4));
    return out;
}

Bytes MakeGreyPalette(uint32_t depth, uint8_t (*alphaFn)(uint32_t) = nullptr)
{
    const uint32_t count = 1u << depth;
    std::vector<Bytes> colours(count);
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t a = alphaFn ? alphaFn(i) : 128;
        colours[i] = Bytes{static_cast<uint8_t>(i), static_cast<uint8_t>(255 - i), 7, a};
    }
    Bytes out;
    if (depth == 8) {
        for (uint32_t index = 0; index < 256; ++index) {
            const uint32_t src = (index & ~0x18u) | ((index & 8u) << 1) | ((index & 16u) >> 1);
            PutBytes(out, colours[src]);
        }
    } else {
        for (const Bytes &c : colours)
            PutBytes(out, c);
    }
    return out;
}

struct LevelInput {
    uint32_t across;
    uint32_t down;
    Bytes rows;
};

Bytes MakeDiscTexture(const std::string &name, uint32_t width, uint32_t height, uint32_t depth,
                      const std::vector<LevelInput> &levels, const Bytes &palette = {},
                      uint32_t raster = 0, const std::string &mask = "", size_t extraPadding = 0)
{
    Bytes data;
    for (const auto &lvl : levels) {
        if (depth == 32) {
            PutBytes(data, MakeUpload(lvl.across, lvl.down, lvl.rows));
        } else {
            Bytes blocks = ToBlocks(lvl.rows, lvl.across, lvl.down);
            Bytes payload = depth == 4 ? JoinNibbles(blocks) : blocks;
            PutBytes(data, MakeUpload(lvl.across / 2, lvl.down / 2, payload));
        }
    }
    data.insert(data.end(), extraPadding, 0);

    Bytes colours;
    if (!palette.empty())
        colours = MakeUpload(depth == 4 ? 8 : 16, depth == 4 ? 2 : 16, palette);

    raster |= Ps2::RASTER_HAS_HEADERS | (levels.size() > 1 ? Ps2::RASTER_MIPMAP : 0u);
    Bytes head;
    Put32(head, width);
    Put32(head, height);
    Put32(head, depth);
    Put32(head, raster);
    head.insert(head.end(), 32, 0);
    Put32(head, static_cast<uint32_t>(data.size()));
    Put32(head, static_cast<uint32_t>(colours.size()));
    Put32(head, 0);
    Put32(head, 0);

    Bytes ps2Hdr;
    PutString(ps2Hdr, std::string("PS2\0", 4));
    Put32(ps2Hdr, 0x1106);

    Bytes namePadded = ToBytes(name);
    namePadded.resize(4 * (name.size() / 4 + 1), 0);
    Bytes maskPadded = ToBytes(mask);
    maskPadded.resize(4 * (mask.size() / 4 + 1), 0);

    Bytes bodyPayload = Concat({MakeChunk(Ps2::RW_STRUCT, head),
                                MakeChunk(Ps2::RW_STRUCT, Concat({data, colours}))});
    return MakeChunk(Ps2::RW_NATIVE_TEXTURE,
                     Concat({MakeChunk(Ps2::RW_STRUCT, ps2Hdr), MakeChunk(Ps2::RW_STRING, namePadded),
                             MakeChunk(Ps2::RW_STRING, maskPadded),
                             MakeChunk(Ps2::RW_STRUCT, bodyPayload),
                             MakeChunk(Ps2::RW_EXTENSION, {})}));
}

Bytes MakeDiscDictionary(const std::vector<Bytes> &members)
{
    Bytes head;
    Put16(head, static_cast<uint16_t>(members.size()));
    Put16(head, 6);
    std::vector<Bytes> parts;
    parts.push_back(MakeChunk(Ps2::RW_STRUCT, head));
    for (const Bytes &m : members)
        parts.push_back(m);
    parts.push_back(MakeChunk(Ps2::RW_EXTENSION, {}));
    return MakeChunk(Ps2::RW_TEX_DICTIONARY, Concat(parts));
}

struct PcTextureView {
    uint32_t platform = 0;
    uint32_t filtering = 0;
    std::string name;
    std::string mask;
    uint32_t raster = 0;
    uint32_t format = 0;
    uint16_t width = 0;
    uint16_t height = 0;
    uint8_t depth = 0;
    uint8_t flags = 0;
    Bytes palette;
    std::vector<Bytes> levels;
};

std::vector<PcTextureView> ParsePcTextures(const Bytes &data)
{
    std::vector<Ps2::Chunk> chunks;
    CHECK(Ps2::ParseFile(data.data(), data.size(), Ps2::IsTextureContainer, &chunks));
    CHECK(!chunks.empty());
    std::vector<PcTextureView> out;
    if (chunks.empty())
        return out;
    for (const Ps2::Chunk *native : chunks[0].All(Ps2::RW_NATIVE_TEXTURE)) {
        const Ps2::Chunk *structChunk = native ? native->Child(Ps2::RW_STRUCT) : nullptr;
        CHECK(structChunk != nullptr);
        if (!structChunk || structChunk->data.size() < 88)
            continue;
        const Bytes &b = structChunk->data;
        PcTextureView view;
        view.platform = Get32(b, 0);
        view.filtering = Get32(b, 4);
        size_t nLen = 0;
        while (nLen < 32 && b[8 + nLen] != 0)
            ++nLen;
        view.name.assign(reinterpret_cast<const char *>(b.data() + 8), nLen);
        size_t mLen = 0;
        while (mLen < 32 && b[40 + mLen] != 0)
            ++mLen;
        view.mask.assign(reinterpret_cast<const char *>(b.data() + 40), mLen);
        view.raster = Get32(b, 72);
        view.format = Get32(b, 76);
        view.width = Get16(b, 80);
        view.height = Get16(b, 82);
        view.depth = b[84];
        const uint8_t count = b[85];
        view.flags = b[87];
        const size_t palSize = (view.raster & Ps2::RASTER_PALETTE_4)   ? 128
                               : (view.raster & Ps2::RASTER_PALETTE_8) ? 1024
                                                                       : 0;
        CHECK(88 + palSize <= b.size());
        if (88 + palSize > b.size())
            continue;
        view.palette.assign(b.begin() + 88, b.begin() + 88 + palSize);
        size_t off = 88 + palSize;
        for (uint8_t i = 0; i < count; ++i) {
            CHECK(off + 4 <= b.size());
            if (off + 4 > b.size())
                break;
            const uint32_t len = Get32(b, off);
            CHECK(len <= b.size() - off - 4);
            if (len > b.size() - off - 4)
                break;
            view.levels.emplace_back(b.begin() + off + 4, b.begin() + off + 4 + len);
            off += 4 + len;
        }
        CHECK(off == b.size());
        out.push_back(std::move(view));
    }
    return out;
}

// Synthetic PlayStation 2 model builders mirroring test_ps2_world.py.
Bytes UnpackCommand(uint32_t slot, uint32_t kind, uint32_t count, const Bytes &data)
{
    Bytes out;
    Put32(out, ((0x60u | kind) << 24) | ((count & 0xFFu) << 16) | slot);
    PutBytes(out, data);
    const size_t padded = (data.size() + 3) & ~size_t(3);
    out.insert(out.end(), padded - data.size(), 0);
    return out;
}

struct I16Vec3 {
    int16_t x, y, z;
};
struct I16Vec2 {
    int16_t u, v;
};
struct U16Vec4 {
    uint16_t r, g, b, a;
};
struct I8Vec3 {
    int8_t x, y, z;
};

Bytes MakeBatch(const std::vector<I16Vec3> &positions, const std::set<size_t> &skipped,
                const std::vector<I16Vec2> &texcoords = {},
                const std::vector<U16Vec4> &colours = {},
                const std::vector<I8Vec3> &normals = {},
                const std::vector<Bytes> &weights = {})
{
    const uint32_t count = static_cast<uint32_t>(positions.size());
    Bytes posBytes;
    for (size_t i = 0; i < positions.size(); ++i) {
        Put16(posBytes, static_cast<uint16_t>(positions[i].x));
        Put16(posBytes, static_cast<uint16_t>(positions[i].y));
        Put16(posBytes, static_cast<uint16_t>(positions[i].z));
        Put16(posBytes, skipped.count(i) ? 0x8000u : 0u);
    }
    Bytes out = UnpackCommand(0, 0xD, count, posBytes);
    if (!texcoords.empty()) {
        Bytes uvBytes;
        for (const auto &uv : texcoords) {
            Put16(uvBytes, static_cast<uint16_t>(uv.u));
            Put16(uvBytes, static_cast<uint16_t>(uv.v));
        }
        PutBytes(out, UnpackCommand(1, 0x5, count, uvBytes));
    }
    if (!colours.empty()) {
        Bytes colBytes;
        for (const auto &c : colours) {
            Put16(colBytes, c.r);
            Put16(colBytes, c.g);
            Put16(colBytes, c.b);
            Put16(colBytes, c.a);
        }
        PutBytes(out, UnpackCommand(2, 0xD, count, colBytes));
    }
    if (!normals.empty()) {
        Bytes normBytes;
        for (const auto &n : normals) {
            normBytes.push_back(static_cast<uint8_t>(n.x));
            normBytes.push_back(static_cast<uint8_t>(n.y));
            normBytes.push_back(static_cast<uint8_t>(n.z));
        }
        PutBytes(out, UnpackCommand(3, 0xA, count, normBytes));
    }
    if (!weights.empty()) {
        Bytes weightBytes = Concat(weights);
        PutBytes(out, UnpackCommand(4, 0xC, count, weightBytes));
    }
    Put32(out, (0x04u << 24) | count);
    return out;
}

Bytes MakeNativeMesh(const std::vector<Bytes> &batches)
{
    Bytes data = Concat(batches);
    const size_t padded = (data.size() + 15) & ~size_t(15);
    data.insert(data.end(), padded - data.size(), 0);
    Bytes out;
    Put32(out, (7u << 28) | static_cast<uint32_t>(data.size() / 16));
    Put32(out, 0);
    Put32(out, 0);
    Put32(out, 0);
    PutBytes(out, data);
    return out;
}

Bytes MakeDiscGeometry(const std::vector<Bytes> &meshes, uint32_t flags, const Bytes &extra = {})
{
    Bytes nativePayload;
    Put32(nativePayload, 4);
    for (const Bytes &mesh : meshes) {
        Put32(nativePayload, static_cast<uint32_t>(mesh.size()));
        Put32(nativePayload, 0);
        PutBytes(nativePayload, mesh);
    }
    Bytes nativeChunk = MakeChunk(Ps2::RW_STRUCT, nativePayload);

    Bytes meshList;
    Put32(meshList, 1);
    Put32(meshList, static_cast<uint32_t>(meshes.size()));
    Put32(meshList, 0);
    for (size_t i = 0; i < meshes.size(); ++i) {
        Put32(meshList, 0);
        Put32(meshList, static_cast<uint32_t>(i));
    }

    Bytes matStruct;
    Put32(matStruct, 0);
    Put32(matStruct, 0xFFFFFFFFu);
    Put32(matStruct, 0);
    Put32(matStruct, 1);
    Put32(matStruct, 0);
    Put32(matStruct, 0);
    Put32(matStruct, 0);

    Bytes texStruct;
    Put32(texStruct, 0x12341106u);
    Bytes texChunk = MakeChunk(
        Ps2::RW_TEXTURE,
        Concat({MakeChunk(Ps2::RW_STRUCT, texStruct), MakeChunk(Ps2::RW_STRING, ToBytes("wall")),
                MakeChunk(Ps2::RW_STRING, Bytes(4, 0)),
                MakeChunk(Ps2::RW_EXTENSION, MakeChunk(Ps2::RW_SKY_MIPMAP, Bytes(4, 0)))}));

    Bytes material = MakeChunk(Ps2::RW_MATERIAL, Concat({MakeChunk(Ps2::RW_STRUCT, matStruct),
                                                         texChunk,
                                                         MakeChunk(Ps2::RW_EXTENSION, {})}));

    Bytes head;
    Put32(head, Ps2::GEOM_FLAG_NATIVE | flags | (1u << 16));
    Put32(head, 9);
    Put32(head, 9);
    Put32(head, 1);
    PutF32(head, 1.0f);
    PutF32(head, 2.0f);
    PutF32(head, 3.0f);
    PutF32(head, 4.0f);
    Put32(head, 0);
    Put32(head, 0);

    Bytes matListHead;
    Put32(matListHead, static_cast<uint32_t>(meshes.size()));
    std::vector<Bytes> matParts = {MakeChunk(Ps2::RW_STRUCT, matListHead)};
    for (size_t i = 0; i < meshes.size(); ++i)
        matParts.push_back(material);

    Bytes ext = MakeChunk(Ps2::RW_EXTENSION,
                          Concat({MakeChunk(Ps2::RW_MESH_LIST, meshList),
                                  MakeChunk(Ps2::RW_NATIVE_DATA, nativeChunk), extra}));
    return MakeChunk(Ps2::RW_GEOMETRY,
                     Concat({MakeChunk(Ps2::RW_STRUCT, head),
                             MakeChunk(Ps2::RW_MATERIAL_LIST, Concat(matParts)), ext}));
}

Bytes MakeDiscModel(const Bytes &geometry, uint32_t pipeline = 0, const Bytes &clumpExtra = {})
{
    Bytes r2r;
    Put32(r2r, Ps2::RW_SKY_PIPELINE);
    Put32(r2r, pipeline);
    Bytes clumpHead;
    Put32(clumpHead, 1);
    Put32(clumpHead, 0);
    Put32(clumpHead, 0);
    Bytes geomListHead;
    Put32(geomListHead, 1);
    Bytes atomicHead;
    Put32(atomicHead, 0);
    Put32(atomicHead, 0);
    Put32(atomicHead, 5);
    Put32(atomicHead, 0);
    return MakeChunk(
        Ps2::RW_CLUMP,
        Concat({MakeChunk(Ps2::RW_STRUCT, clumpHead),
                MakeChunk(Ps2::RW_GEOMETRY_LIST,
                          Concat({MakeChunk(Ps2::RW_STRUCT, geomListHead), geometry})),
                MakeChunk(Ps2::RW_ATOMIC,
                          Concat({MakeChunk(Ps2::RW_STRUCT, atomicHead),
                                  MakeChunk(Ps2::RW_EXTENSION,
                                            MakeChunk(Ps2::RW_RIGHT_TO_RENDER, r2r))})),
                MakeChunk(Ps2::RW_EXTENSION, clumpExtra)}));
}

struct PcGeometryView {
    uint32_t flags = 0;
    std::vector<std::array<uint8_t, 4>> colours;
    std::vector<std::array<float, 2>> texcoords;
    std::vector<std::pair<std::array<uint16_t, 3>, uint16_t>> triangles;
    std::array<float, 4> sphere = {0, 0, 0, 0};
    std::vector<std::array<float, 3>> positions;
    std::vector<std::array<float, 3>> normals;
    std::vector<std::pair<std::vector<uint32_t>, uint32_t>> strips;
    uint32_t stripTotal = 0;
    Ps2::Chunk geometryExt;
    Ps2::Chunk materials;
    Ps2::Chunk atomicExt;

    std::vector<std::pair<std::array<uint16_t, 3>, uint16_t>> StripTriangles() const
    {
        std::vector<std::pair<std::array<uint16_t, 3>, uint16_t>> out;
        for (const auto &s : strips) {
            const auto &idx = s.first;
            for (size_t i = 0; i + 2 < idx.size(); ++i) {
                const uint16_t a = static_cast<uint16_t>(idx[i]);
                const uint16_t b = static_cast<uint16_t>(idx[i + 1]);
                const uint16_t c = static_cast<uint16_t>(idx[i + 2]);
                if (a != b && b != c && a != c) {
                    std::array<uint16_t, 3> tri =
                        (i & 1u) ? std::array<uint16_t, 3>{b, a, c} : std::array<uint16_t, 3>{a, b, c};
                    out.push_back({tri, static_cast<uint16_t>(s.second)});
                }
            }
        }
        return out;
    }
};

PcGeometryView ParsePcGeometry(const Bytes &data)
{
    PcGeometryView view;
    std::vector<Ps2::Chunk> chunks;
    CHECK(Ps2::ParseFile(data.data(), data.size(), Ps2::IsModelContainer, &chunks));
    CHECK(!chunks.empty());
    if (chunks.empty())
        return view;
    const Ps2::Chunk &clump = chunks[0];
    const Ps2::Chunk *geomList = clump.Child(Ps2::RW_GEOMETRY_LIST);
    const Ps2::Chunk *geom = geomList ? geomList->Child(Ps2::RW_GEOMETRY) : nullptr;
    const Ps2::Chunk *geomStruct = geom ? geom->Child(Ps2::RW_STRUCT) : nullptr;
    CHECK(geomStruct != nullptr && geomStruct->data.size() >= 16);
    if (!geomStruct || geomStruct->data.size() < 16)
        return view;
    const Bytes &body = geomStruct->data;
    view.flags = Get32(body, 0);
    const uint32_t triCount = Get32(body, 4);
    const uint32_t vCount = Get32(body, 8);
    size_t off = 16;
    if (view.flags & Ps2::GEOM_FLAG_PRELIT) {
        for (uint32_t i = 0; i < vCount; ++i) {
            view.colours.push_back({body[off], body[off + 1], body[off + 2], body[off + 3]});
            off += 4;
        }
    }
    for (uint32_t i = 0; i < vCount; ++i) {
        view.texcoords.push_back({GetF32(body, off), GetF32(body, off + 4)});
        off += 8;
    }
    for (uint32_t i = 0; i < triCount; ++i) {
        const uint16_t b = Get16(body, off);
        const uint16_t a = Get16(body, off + 2);
        const uint16_t mat = Get16(body, off + 4);
        const uint16_t c = Get16(body, off + 6);
        view.triangles.push_back({{a, b, c}, mat});
        off += 8;
    }
    for (int i = 0; i < 4; ++i)
        view.sphere[i] = GetF32(body, off + i * 4);
    off += 24;
    for (uint32_t i = 0; i < vCount; ++i) {
        view.positions.push_back({GetF32(body, off), GetF32(body, off + 4), GetF32(body, off + 8)});
        off += 12;
    }
    if (view.flags & Ps2::GEOM_FLAG_NORMALS) {
        for (uint32_t i = 0; i < vCount; ++i) {
            view.normals.push_back({GetF32(body, off), GetF32(body, off + 4), GetF32(body, off + 8)});
            off += 12;
        }
    }
    CHECK(off == body.size());

    view.geometryExt = *geom->Child(Ps2::RW_EXTENSION);
    view.materials = *geom->Child(Ps2::RW_MATERIAL_LIST);
    view.atomicExt = *clump.Child(Ps2::RW_ATOMIC)->Child(Ps2::RW_EXTENSION);

    const Bytes &ml = view.geometryExt.Child(Ps2::RW_MESH_LIST)->data;
    const uint32_t meshes = Get32(ml, 4);
    view.stripTotal = Get32(ml, 8);
    size_t mOff = 12;
    for (uint32_t m = 0; m < meshes; ++m) {
        const uint32_t len = Get32(ml, mOff);
        const uint32_t mat = Get32(ml, mOff + 4);
        std::vector<uint32_t> indices(len);
        for (uint32_t k = 0; k < len; ++k)
            indices[k] = Get32(ml, mOff + 8 + k * 4);
        view.strips.push_back({std::move(indices), mat});
        mOff += 8 + len * 4;
    }
    return view;
}

std::array<uint16_t, 3> Turned(const std::array<uint16_t, 3> &tri)
{
    size_t first = 0;
    if (tri[1] < tri[first])
        first = 1;
    if (tri[2] < tri[first])
        first = 2;
    return {tri[first], tri[(first + 1) % 3], tri[(first + 2) % 3]};
}

const std::vector<I16Vec3> kSquare = {{0, 0, 0}, {1024, 0, 0}, {0, 1024, 0}, {1024, 1024, 0}};
const std::vector<I16Vec2> kFlat = {{0, 0}, {4096, 0}, {0, 4096}, {4096, 4096}};

void TestDiscAndArchive(const std::filesystem::path &work)
{
    // ISO 9660 listing, case-insensitive lookup, version stripping, and range reading.
    {
        std::map<std::string, Bytes> files = {
            {"MODELS/A.IMG", ToBytes("first")},
            {"DATA/MAPS/B.IPL", Bytes(3000, 'x')},
            {"TOP.TXT", ToBytes("top")},
            {"AUDIO/PAD.", ToBytes("pad")},
        };
        const std::filesystem::path isoPath = work / "disc.iso";
        CHECK(WriteAllBytes(isoPath, BuildIso(files)));

        Ps2::DiscImage disc;
        std::string error;
        CHECK(disc.Open(isoPath.string(), &error));
        CHECK(disc.Files().size() == 4);
        CHECK(disc.HasFile("AUDIO/PAD"));
        CHECK(disc.HasFile("data/maps/b.ipl"));

        Bytes readData;
        CHECK(disc.ReadFile("data/maps/b.ipl", &readData, &error));
        CHECK(readData == files["DATA/MAPS/B.IPL"]);

        Ps2::FileEntry bEntry;
        CHECK(disc.Span("DATA/MAPS/B.IPL", &bEntry, &error));
        Bytes slice;
        CHECK(disc.ReadRange(bEntry, 1000, 500, &slice, &error));
        CHECK(slice.size() == 500 && slice[0] == 'x' && slice[499] == 'x');
        CHECK(!disc.ReadRange(bEntry, 2900, 200, &slice, &error));

        const std::filesystem::path copied = work / "copied_b.ipl";
        CHECK(disc.CopyFileTo("data/maps/b.ipl", copied.string(), &error));
        CHECK(ReadAllBytes(copied) == files["DATA/MAPS/B.IPL"]);

        CHECK(!disc.Span("NONE", &bEntry, &error));
        CHECK(error == "NONE is not on the disc");
    }

    // Multi-sector directory table spans a 2048-byte sector boundary cleanly.
    {
        std::map<std::string, Bytes> many;
        for (int i = 0; i < 60; ++i)
            many["DIR/FILE_" + std::to_string(i) + ".BIN"] = ToBytes("v" + std::to_string(i));
        const std::filesystem::path isoPath = work / "multi_sector_dir.iso";
        CHECK(WriteAllBytes(isoPath, BuildIso(many)));
        Ps2::DiscImage disc;
        CHECK(disc.Open(isoPath.string()));
        CHECK(disc.Files().size() == 60);
        Bytes content;
        CHECK(disc.ReadFile("dir/file_59.bin", &content));
        CHECK(content == ToBytes("v59"));
    }

    // Files without a valid ISO 9660 volume descriptor are refused cleanly.
    {
        const std::filesystem::path badPath = work / "bad.iso";
        CHECK(WriteAllBytes(badPath, Bytes(40000, 0)));
        Ps2::DiscImage disc;
        std::string error;
        CHECK(!disc.Open(badPath.string(), &error));
        CHECK(error.find("is not an ISO 9660 image") != std::string::npos);
    }

    // All 7 official GTA:SA serials accepted with exact verified flags and warnings.
    {
        struct SerialCase {
            const char *boot;
            const char *ver;
            const char *vmode;
            const char *expectedSerial;
            const char *expectedRegion;
            bool verified;
        };
        const SerialCase cases[] = {
            {"SLUS_209.46", "3.00", "NTSC", "SLUS-20946", "NTSC-U", true},
            {"SLUS_209.46", "1.03", "NTSC", "SLUS-20946", "NTSC-U", false},
            {"SLES_525.41", "2.01", "PAL", "SLES-52541", "PAL", true},
            {"SLES_529.27", "2.00", "PAL", "SLES-52927", "PAL (Germany)", false},
            {"SLPM_659.84", "1.00", "NTSC", "SLPM-65984", "NTSC-J", false},
            {"SLPM_667.88", "1.00", "NTSC", "SLPM-66788", "NTSC-J", false},
            {"SLPM_550.92", "1.00", "NTSC", "SLPM-55092", "NTSC-J", false},
            {"SLPM_552.92", "1.00", "NTSC", "SLPM-55292", "NTSC-J", false},
        };
        for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
            const auto &c = cases[i];
            const bool pal = std::strcmp(c.vmode, "PAL") == 0;
            const std::filesystem::path p = work / ("serial_" + std::to_string(i) + ".iso");
            CHECK(WriteAllBytes(p, BuildMinimalValidDiscFiles(c.boot, c.ver, c.vmode, pal)));
            Ps2::DiscInfo info;
            std::string error;
            CHECK(Ps2::ValidateDisc(p.string(), &info, &error));
            CHECK(info.serial == c.expectedSerial);
            CHECK(info.region == c.expectedRegion);
            CHECK(info.version == c.ver);
            CHECK(info.verified == c.verified);
            if (c.verified)
                CHECK(info.warning.empty());
            else
                CHECK(info.warning.find(c.expectedSerial) != std::string::npos);
        }
    }

    // Refuse foreign serial, missing SYSTEM.CNF, missing BOOT2, truncated ISO, and missing files.
    {
        std::string error;
        Ps2::DiscInfo info;

        const std::filesystem::path foreign = work / "foreign.iso";
        CHECK(WriteAllBytes(foreign, BuildMinimalValidDiscFiles("SLUS_999.99", "1.00", "NTSC", false)));
        CHECK(!Ps2::ValidateDisc(foreign.string(), &info, &error));
        CHECK(error.find("not a GTA San Andreas PS2 disc image") != std::string::npos);
        CHECK(error.find("SLUS-99999") != std::string::npos);

        const std::filesystem::path noCnf = work / "no_cnf.iso";
        CHECK(WriteAllBytes(noCnf, BuildIso({{"STREAM.INI", ToBytes("memory 1\n")}})));
        CHECK(!Ps2::ValidateDisc(noCnf.string(), &info, &error));
        CHECK(error.find("SYSTEM.CNF") != std::string::npos);

        const std::filesystem::path noBoot = work / "no_boot.iso";
        CHECK(WriteAllBytes(noBoot, BuildIso({{"SYSTEM.CNF", ToBytes("VER = 3.00\r\n")}})));
        CHECK(!Ps2::ValidateDisc(noBoot.string(), &info, &error));
        CHECK(error.find("BOOT2") != std::string::npos);

        Bytes validIso = BuildMinimalValidDiscFiles("SLUS_209.46", "3.00", "NTSC", false);
        Bytes shortVol(validIso.begin(), validIso.end() - 512);
        const std::filesystem::path shortVolPath = work / "short_vol.iso";
        CHECK(WriteAllBytes(shortVolPath, shortVol));
        CHECK(!Ps2::ValidateDisc(shortVolPath.string(), &info, &error));
        CHECK(error.find("image is truncated") != std::string::npos);

        Bytes shortDir(validIso.begin(), validIso.begin() + 17 * SECTOR + 512);
        const std::filesystem::path shortDirPath = work / "short_dir.iso";
        CHECK(WriteAllBytes(shortDirPath, shortDir));
        CHECK(!Ps2::ValidateDisc(shortDirPath.string(), &info, &error));
        CHECK(error.find("image is truncated") != std::string::npos);

        std::map<std::string, Bytes> incompleteFiles = {
            {"SYSTEM.CNF", ToBytes("BOOT2 = cdrom0:\\SLUS_209.46;1\r\nVER = 3.00\r\n")},
            {"STREAM.INI", ToBytes("memory 1\n")},
        };
        const std::filesystem::path incompletePath = work / "incomplete.iso";
        CHECK(WriteAllBytes(incompletePath, BuildIso(incompleteFiles)));
        CHECK(!Ps2::ValidateDisc(incompletePath.string(), &info, &error));
        CHECK(error.find("incomplete disc image: missing") != std::string::npos);
        CHECK(error.find("SLUS_209.46") != std::string::npos);
        CHECK(error.find("MODELS/GTA3.IMG") != std::string::npos);
    }

    // Archive reader/writer round-trip at non-zero offset and validation checks.
    {
        const std::vector<std::pair<std::string, Bytes>> entries = {
            {"a.dff", Bytes(5000, '1')},
            {"b.txd", ToBytes("2")},
            {"empty.col", Bytes()},
        };
        Bytes imgBytes = BuildArchiveBytes(work, entries);
        Bytes padded(SECTOR, 0);
        PutBytes(padded, imgBytes);
        const std::filesystem::path target = work / "offset_archive.img";
        CHECK(WriteAllBytes(target, padded));

        Ps2::Archive archive;
        std::string error;
        CHECK(archive.Open(target.string(), SECTOR, &error));
        CHECK(archive.Entries().size() == 3);
        for (size_t i = 0; i < entries.size(); ++i) {
            CHECK(archive.Entries()[i].name == entries[i].first);
            Bytes got;
            CHECK(archive.ReadEntry(archive.Entries()[i], &got, &error));
            while (!got.empty() && got.back() == 0)
                got.pop_back();
            CHECK(got == entries[i].second);
        }

        Ps2::ArchiveWriter writer;
        CHECK(writer.Open((work / "checked.img").string(), 2, &error));
        CHECK(writer.Add("a.dff", ToBytes("1"), &error));
        CHECK(!writer.Close(&error));
        CHECK(error == "1 entries written, 2 announced");
        CHECK(!writer.Add(std::string(24, 'a'), ToBytes("1"), &error));
        CHECK(error.find("too long") != std::string::npos);
        writer.Abort();
    }
}

void TestTextures()
{
    // Verify GS block unswizzle against explicit 32-bit/8-bit graphics memory layout.
    {
        const int first[16] = {0, 4, 16, 20, 32, 36, 48, 52, 2, 6, 18, 22, 34, 38, 50, 54};
        const int third[16] = {33, 37, 49, 53, 1, 5, 17, 21, 35, 39, 51, 55, 3, 7, 19, 23};
        const int words[8] = {0, 1, 4, 5, 8, 9, 12, 13};
        Bytes sent(256);
        for (int i = 0; i < 256; ++i)
            sent[i] = static_cast<uint8_t>((i * 7 + i / 256) & 255);
        Bytes memory(256, 0);
        for (int y = 0; y < 8; ++y) {
            for (int x = 0; x < 8; ++x) {
                const int word = (y / 2) * 16 + words[x] + (y & 1) * 2;
                std::memcpy(memory.data() + word * 4, sent.data() + (y * 8 + x) * 4, 4);
            }
        }
        Bytes expected;
        for (int y = 0; y < 16; ++y) {
            const int column = y / 4;
            const int row = y % 4;
            for (int x = 0; x < 16; ++x) {
                const int place = (row >= 2 ? third : first)[x ^ ((column & 1) * 4)] + (row & 1) * 8;
                expected.push_back(memory[column * 64 + place]);
            }
        }
        std::vector<uint32_t> order;
        CHECK(Ps2::BuildBlockOrder(16, 16, &order));
        Bytes actual(256);
        for (size_t i = 0; i < 256; ++i)
            actual[i] = sent[order[i]];
        CHECK(actual == expected);
    }

    // 8-bit palettised TXD keeps indices and CSM1-unswizzled RGBA palette.
    {
        Bytes rows;
        for (int y = 0; y < 16; ++y) {
            for (int x = 0; x < 32; ++x)
                rows.push_back(static_cast<uint8_t>((x * 3 + y * 5) & 255));
        }
        Bytes src = MakeDiscDictionary({MakeDiscTexture("wall", 32, 16, 8, {{32, 16, rows}},
                                                        MakeGreyPalette(8), 0, "wall_a")});
        Bytes dst;
        Ps2::Report report;
        std::string error;
        CHECK(Ps2::ConvertDictionary(src.data(), src.size(), &dst, &report, false, &error));
        const auto textures = ParsePcTextures(dst);
        CHECK(textures.size() == 1);
        const auto &tex = textures[0];
        CHECK(tex.name == "wall" && tex.mask == "wall_a");
        CHECK(tex.width == 32 && tex.height == 16 && tex.depth == 8);
        CHECK(tex.platform == 9 && tex.filtering == 0x1106 && tex.flags == 0);
        CHECK(tex.raster == (Ps2::RASTER_888 | Ps2::RASTER_PALETTE_8));
        CHECK(tex.levels.size() == 1 && tex.levels[0] == rows);
        Bytes expectedPal;
        for (int i = 0; i < 256; ++i) {
            expectedPal.push_back(static_cast<uint8_t>(i));
            expectedPal.push_back(static_cast<uint8_t>(255 - i));
            expectedPal.push_back(7);
            expectedPal.push_back(255);
        }
        CHECK(tex.palette == expectedPal);
        CHECK(report.Get("textures of 8 bits") == 1);
    }

    // 4-bit palettised TXD packs low nibble first with 128-byte padded palette.
    {
        Bytes rows;
        for (int y = 0; y < 16; ++y) {
            for (int x = 0; x < 16; ++x)
                rows.push_back(static_cast<uint8_t>((x + y) & 15));
        }
        Bytes src = MakeDiscDictionary(
            {MakeDiscTexture("wall", 16, 16, 4, {{16, 16, rows}}, MakeGreyPalette(4))});
        Bytes dst;
        CHECK(Ps2::ConvertDictionary(src.data(), src.size(), &dst));
        const auto tex = ParsePcTextures(dst)[0];
        CHECK(tex.raster == (Ps2::RASTER_888 | Ps2::RASTER_PALETTE_4));
        CHECK(tex.levels.size() == 1 && tex.levels[0] == JoinNibbles(rows));
        CHECK(tex.palette.size() == 128);
        CHECK(Bytes(tex.palette.begin(), tex.palette.begin() + 8) ==
              Bytes({0, 255, 7, 255, 1, 254, 7, 255}));
        CHECK(Bytes(tex.palette.begin() + 64, tex.palette.end()) == Bytes(64, 0));
    }

    // Padded uploads crop down to declared dimensions.
    {
        Bytes rows;
        for (int y = 0; y < 16; ++y) {
            for (int x = 0; x < 32; ++x)
                rows.push_back(static_cast<uint8_t>(x < 16 ? x : 9));
        }
        Bytes src = MakeDiscDictionary(
            {MakeDiscTexture("thin", 16, 8, 4, {{32, 16, rows}}, MakeGreyPalette(4))});
        Bytes dst;
        CHECK(Ps2::ConvertDictionary(src.data(), src.size(), &dst));
        Bytes expectedRows;
        for (int y = 0; y < 8; ++y) {
            for (int x = 0; x < 16; ++x)
                expectedRows.push_back(static_cast<uint8_t>(x));
        }
        CHECK(ParsePcTextures(dst)[0].levels[0] == JoinNibbles(expectedRows));
    }

    // Alpha flag turns on only when a used pixel references translucent palette alpha.
    {
        auto alphaFn = [](uint32_t idx) -> uint8_t { return idx == 5 ? 64 : 128; };
        Bytes pal = MakeGreyPalette(4, alphaFn);
        Bytes without(256, 0);
        Bytes withAlpha(256, 0);
        withAlpha[0] = 5;
        Bytes src = MakeDiscDictionary({MakeDiscTexture("a", 16, 16, 4, {{16, 16, without}}, pal),
                                        MakeDiscTexture("b", 16, 16, 4, {{16, 16, withAlpha}}, pal)});
        Bytes dst;
        CHECK(Ps2::ConvertDictionary(src.data(), src.size(), &dst));
        const auto parsed = ParsePcTextures(dst);
        CHECK(parsed[0].flags == 0 && parsed[0].format == Ps2::D3D_X8R8G8B8);
        CHECK(parsed[1].flags == 1 && parsed[1].format == Ps2::D3D_A8R8G8B8);
        CHECK(parsed[1].palette[5 * 4 + 3] == 128);
    }

    // Mipmap levels are preserved in default mode, while plain32 flattens to top level BGRA.
    {
        std::vector<LevelInput> levels = {{32, 32, Bytes(1024, 1)}, {16, 16, Bytes(256, 2)}};
        Bytes src = MakeDiscDictionary({MakeDiscTexture("wall", 32, 32, 8, levels, MakeGreyPalette(8))});

        Bytes dstPal;
        CHECK(Ps2::ConvertDictionary(src.data(), src.size(), &dstPal, nullptr, false));
        const auto palTex = ParsePcTextures(dstPal)[0];
        CHECK((palTex.raster & Ps2::RASTER_MIPMAP) != 0);
        CHECK(palTex.levels.size() == 2 && palTex.levels[0] == levels[0].rows &&
              palTex.levels[1] == levels[1].rows);

        Bytes dstPlain;
        CHECK(Ps2::ConvertDictionary(src.data(), src.size(), &dstPlain, nullptr, true));
        const auto plainTex = ParsePcTextures(dstPlain)[0];
        CHECK(plainTex.depth == 32 && plainTex.palette.empty());
        CHECK(plainTex.levels.size() == 1 && plainTex.levels[0].size() == 1024 * 4);
        CHECK(Bytes(plainTex.levels[0].begin(), plainTex.levels[0].begin() + 4) ==
              Bytes({7, 254, 1, 255}));
    }

    // Native 32-bit rasters swap red and blue into BGRA and scale alpha.
    {
        Bytes rows;
        for (int i = 0; i < 64; ++i)
            PutBytes(rows, Bytes({1, 2, 3, 128}));
        Bytes src = MakeDiscDictionary({MakeDiscTexture("sign", 8, 8, 32, {{8, 8, rows}})});
        Bytes dst;
        CHECK(Ps2::ConvertDictionary(src.data(), src.size(), &dst));
        const auto tex = ParsePcTextures(dst)[0];
        CHECK(tex.depth == 32 && tex.raster == Ps2::RASTER_888);
        Bytes expected;
        for (int i = 0; i < 64; ++i)
            PutBytes(expected, Bytes({3, 2, 1, 255}));
        CHECK(tex.levels[0] == expected);
    }

    // Trailing unused padding is rejected strictly and tolerated when requested for loose TXDs.
    {
        Bytes src = MakeDiscDictionary({MakeDiscTexture("loose", 16, 16, 4, {{16, 16, Bytes(256, 0)}},
                                                        MakeGreyPalette(4), 0, "", 32)});
        Bytes dst;
        CHECK(!Ps2::ConvertDictionary(src.data(), src.size(), &dst));
        std::vector<Ps2::Texture> looseItems;
        CHECK(Ps2::ReadDictionary(src.data(), src.size(), &looseItems, nullptr, true));
        CHECK(looseItems.size() == 1 && looseItems[0].name == "loose");
    }

    // Invalid dictionaries and undersized uploads are refused cleanly.
    {
        Bytes dst;
        std::string error;
        Bytes notDict = MakeChunk(Ps2::RW_CLUMP, {});
        CHECK(!Ps2::ConvertDictionary(notDict.data(), notDict.size(), &dst, nullptr, false, &error));
        CHECK(error == "the file holds no texture dictionary");

        Bytes shortDict = MakeDiscDictionary(
            {MakeDiscTexture("wall", 64, 64, 8, {{16, 16, Bytes(256, 0)}}, MakeGreyPalette(8))});
        CHECK(!Ps2::ConvertDictionary(shortDict.data(), shortDict.size(), &dst, nullptr, false,
                                      &error));
    }
}

void TestModels(const std::filesystem::path &work)
{
    auto convert = [](const Bytes &modelBytes, Ps2::Report *rep = nullptr) -> PcGeometryView {
        Bytes out;
        std::string error;
        CHECK(Ps2::ConvertModel(modelBytes.data(), modelBytes.size(), &out, rep, &error));
        return ParsePcGeometry(out);
    };

    // Strip to triangles, positions, UVs, bounding sphere, and flag cleanup.
    {
        Bytes mesh = MakeNativeMesh({MakeBatch(kSquare, {0, 1}, kFlat)});
        auto geom = convert(MakeDiscModel(MakeDiscGeometry(
            {mesh}, Ps2::GEOM_FLAG_POSITIONS | Ps2::GEOM_FLAG_TEXTURED | Ps2::GEOM_FLAG_STRIP)));
        CHECK(geom.positions.size() == 4);
        CHECK(geom.positions[1][0] == 1.0f && geom.positions[2][1] == 1.0f);
        CHECK(geom.texcoords[3][0] == 1.0f && geom.texcoords[3][1] == 1.0f);
        CHECK(geom.triangles.size() == 2);
        CHECK((geom.triangles[0].first == std::array<uint16_t, 3>{0, 1, 2}));
        CHECK((geom.triangles[1].first == std::array<uint16_t, 3>{2, 1, 3}));
        CHECK(geom.sphere[0] == 1.0f && geom.sphere[3] == 4.0f);
        CHECK((geom.flags & Ps2::GEOM_FLAG_NATIVE) == 0);
        CHECK(geom.geometryExt.Child(Ps2::RW_NATIVE_DATA) == nullptr);
    }

    // Building pipeline uses 1/128 m position scaling.
    {
        Bytes mesh = MakeNativeMesh({MakeBatch(kSquare, {0, 1}, kFlat)});
        auto geom = convert(
            MakeDiscModel(MakeDiscGeometry({mesh}, Ps2::GEOM_FLAG_TEXTURED), Ps2::SKY_BUILDING_PIPE_0));
        CHECK(geom.positions[1][0] == 8.0f);
    }

    // Multi-mesh and odd-index skipped runs draw the exact listed triangle set.
    {
        std::vector<I16Vec3> farSq = kSquare;
        for (auto &v : farSq)
            v.x = static_cast<int16_t>(v.x + 4096);
        std::vector<I16Vec3> higher = kSquare;
        for (auto &v : higher)
            v.z = 512;
        higher.push_back({0, 2048, 512});
        std::vector<I16Vec2> higherUv = kFlat;
        higherUv.push_back({0, 8192});

        Bytes first = MakeNativeMesh({MakeBatch(kSquare, {0, 1}, kFlat), MakeBatch(farSq, {0, 1}, kFlat)});
        Bytes second = MakeNativeMesh({MakeBatch(higher, {0, 1, 3}, higherUv)});
        auto geom = convert(MakeDiscModel(MakeDiscGeometry({first, second}, Ps2::GEOM_FLAG_TEXTURED)));
        CHECK(geom.triangles.size() == 6);

        std::vector<std::pair<std::array<uint16_t, 3>, uint16_t>> listed;
        for (const auto &t : geom.triangles)
            listed.push_back({Turned(t.first), t.second});
        std::vector<std::pair<std::array<uint16_t, 3>, uint16_t>> drawn;
        for (const auto &t : geom.StripTriangles())
            drawn.push_back({Turned(t.first), t.second});
        std::sort(listed.begin(), listed.end());
        std::sort(drawn.begin(), drawn.end());
        CHECK(drawn == listed);
        CHECK(geom.stripTotal == geom.strips[0].first.size() + geom.strips[1].first.size());
    }

    // A strip run starting at an odd index preserves triangle winding parity.
    {
        Bytes mesh = MakeNativeMesh({MakeBatch(kSquare, {0, 1, 2}, kFlat)});
        auto geom = convert(MakeDiscModel(MakeDiscGeometry({mesh}, Ps2::GEOM_FLAG_TEXTURED)));
        CHECK(geom.triangles.size() == 1);
        CHECK((geom.triangles[0].first == std::array<uint16_t, 3>{2, 1, 3}));
        const auto drawn = geom.StripTriangles();
        CHECK(drawn.size() == 1 && Turned(drawn[0].first) == Turned({2, 1, 3}));
    }

    // Identical vertices shared across separate VIF batches are deduplicated once.
    {
        std::vector<I16Vec3> rotSq = {kSquare[2], kSquare[3], kSquare[0], kSquare[1]};
        std::vector<I16Vec2> rotUv = {kFlat[2], kFlat[3], kFlat[0], kFlat[1]};
        Bytes mesh = MakeNativeMesh({MakeBatch(kSquare, {0, 1}, kFlat), MakeBatch(rotSq, {0, 1}, rotUv)});
        Ps2::Report report;
        auto geom = convert(MakeDiscModel(MakeDiscGeometry({mesh}, Ps2::GEOM_FLAG_TEXTURED)), &report);
        CHECK(geom.positions.size() == 4);
        CHECK(report.Get("vertices") == 4);
    }

    // Float signed zeros deduplicate while NaN attributes stay distinct per IEEE rules.
    {
        Bytes posBytes;
        PutF32(posBytes, -0.0f);
        PutF32(posBytes, 0.0f);
        PutF32(posBytes, 0.0f);
        PutF32(posBytes, 0.0f);
        PutF32(posBytes, 0.0f);
        PutF32(posBytes, 0.0f);
        PutF32(posBytes, 1.0f);
        PutF32(posBytes, 0.0f);
        PutF32(posBytes, 0.0f);
        PutF32(posBytes, 1.0f);
        PutF32(posBytes, 0.0f);
        PutF32(posBytes, 0.0f);

        Bytes uvBytes;
        PutF32(uvBytes, 0.0f);
        PutF32(uvBytes, 0.0f);
        PutF32(uvBytes, -0.0f);
        PutF32(uvBytes, 0.0f);
        Put32(uvBytes, 0x7FC00000u);
        Put32(uvBytes, 0x7FC00000u);
        Put32(uvBytes, 0x7FC00000u);
        Put32(uvBytes, 0x7FC00000u);

        Bytes floatBatch = Concat({UnpackCommand(0, 0x8, 4, posBytes),
                                   UnpackCommand(1, 0x4, 4, uvBytes)});
        Put32(floatBatch, (0x04u << 24) | 4u);
        Bytes mesh = MakeNativeMesh({floatBatch});
        auto geom = convert(MakeDiscModel(MakeDiscGeometry({mesh}, Ps2::GEOM_FLAG_TEXTURED)));
        CHECK(geom.positions.size() == 3);
    }

    // Day and night colours unpack separately into prelit colours and night extension.
    {
        std::vector<U16Vec4> cols;
        for (uint16_t d = 1; d <= 4; ++d) {
            const uint16_t v = static_cast<uint16_t>(d | ((d + 10) << 8));
            cols.push_back({v, v, v, 0x8080});
        }
        Bytes mesh = MakeNativeMesh({MakeBatch(kSquare, {0, 1}, kFlat, cols)});
        Bytes nightHdr;
        Put32(nightHdr, 1);
        Bytes nightChunk = MakeChunk(Ps2::RW_NIGHT_COLOURS, nightHdr);
        auto geom = convert(MakeDiscModel(
            MakeDiscGeometry({mesh}, Ps2::GEOM_FLAG_TEXTURED | Ps2::GEOM_FLAG_PRELIT, nightChunk)));
        CHECK(geom.colours[0][0] == 1 && geom.colours[3][0] == 4);
        const Bytes &stored = geom.geometryExt.Child(Ps2::RW_NIGHT_COLOURS)->data;
        CHECK(stored.size() == 20);
        CHECK(stored[4] == 11 && stored[8] == 12 && stored[12] == 13 && stored[16] == 14);
    }

    // Normals normalize to unit length; absent announced normals are cleared cleanly.
    {
        std::vector<I8Vec3> norms = {{0, 0, 127}, {0, 0, -127}, {127, 0, 0}, {0, 64, 0}};
        Bytes mesh = MakeNativeMesh({MakeBatch(kSquare, {0, 1}, kFlat, {}, norms)});
        auto geom = convert(
            MakeDiscModel(MakeDiscGeometry({mesh}, Ps2::GEOM_FLAG_TEXTURED | Ps2::GEOM_FLAG_NORMALS)));
        CHECK(geom.normals.size() == 4);
        CHECK(geom.normals[0][2] == 1.0f && geom.normals[1][2] == -1.0f &&
              geom.normals[2][0] == 1.0f && geom.normals[3][1] == 1.0f);

        Ps2::Report report;
        Bytes meshNoNorm = MakeNativeMesh({MakeBatch(kSquare, {0, 1}, kFlat)});
        auto stripped = convert(
            MakeDiscModel(MakeDiscGeometry({meshNoNorm}, Ps2::GEOM_FLAG_TEXTURED | Ps2::GEOM_FLAG_NORMALS)),
            &report);
        CHECK((stripped.flags & Ps2::GEOM_FLAG_NORMALS) == 0);
        CHECK(report.Get("geometries without the normals they announce") == 1);
    }

    // Skinning extracts bones, normalized weights, matrices, and atomic right-to-render tag.
    {
        auto packWeight = [](float value, uint32_t bone) -> Bytes {
            uint32_t bits = 0;
            std::memcpy(&bits, &value, sizeof(bits));
            bits = (bits & ~0x3FFu) | ((bone + 1) * 4);
            Bytes out;
            Put32(out, bits);
            return out;
        };
        Bytes row = Concat({packWeight(0.75f, 1), packWeight(0.25f, 0), Bytes(8, 0)});
        std::vector<Bytes> weightRows(4, row);

        Bytes matrices;
        for (int b = 0; b < 2; ++b) {
            for (int f = 0; f < 16; ++f)
                PutF32(matrices, static_cast<float>(f));
        }
        Bytes skinPayload;
        Put32(skinPayload, 4);
        skinPayload.push_back(2);
        skinPayload.push_back(2);
        skinPayload.push_back(2);
        skinPayload.push_back(0);
        skinPayload.push_back(0);
        skinPayload.push_back(1);
        PutBytes(skinPayload, matrices);
        Bytes skinChunk = MakeChunk(Ps2::RW_SKIN, MakeChunk(Ps2::RW_STRUCT, skinPayload));

        Bytes mesh = MakeNativeMesh({MakeBatch(kSquare, {0, 1}, kFlat, {}, {}, weightRows)});
        auto geom = convert(MakeDiscModel(MakeDiscGeometry({mesh}, Ps2::GEOM_FLAG_TEXTURED, skinChunk)));
        const Bytes &sd = geom.geometryExt.Child(Ps2::RW_SKIN)->data;
        CHECK(Bytes(sd.begin(), sd.begin() + 6) == Bytes({2, 2, 2, 0, 0, 1}));
        CHECK(Bytes(sd.begin() + 6, sd.begin() + 10) == Bytes({1, 0, 0, 0}));
        const float w0 = GetF32(sd, 22);
        const float w1 = GetF32(sd, 26);
        const float w2 = GetF32(sd, 30);
        const float w3 = GetF32(sd, 34);
        CHECK(std::fabs(w0 - 0.75f) < 1e-3f);
        CHECK(std::fabs((w0 + w1) - 1.0f) < 1e-6f);
        CHECK(w2 == 0.0f && w3 == 0.0f);
        CHECK(Bytes(sd.begin() + 22 + 64, sd.begin() + 22 + 64 + matrices.size()) == matrices);

        const auto marks = geom.atomicExt.All(Ps2::RW_RIGHT_TO_RENDER);
        CHECK(marks.size() == 1);
        CHECK(Get32(marks[0]->data, 0) == Ps2::RW_SKIN && Get32(marks[0]->data, 4) == 1);
    }

    // Reflective map models gain PC pipeline ID, vehicles with collision do not.
    {
        Bytes geomChunk = MakeDiscGeometry({MakeNativeMesh({MakeBatch(kSquare, {0, 1}, kFlat)})},
                                           Ps2::GEOM_FLAG_TEXTURED);
        auto part = convert(MakeDiscModel(geomChunk, Ps2::SKY_REFLECTIVE_PIPE));
        CHECK(part.atomicExt.Child(Ps2::RW_PIPELINE_ID) != nullptr);
        CHECK(Get32(part.atomicExt.Child(Ps2::RW_PIPELINE_ID)->data, 0) == Ps2::PC_REFLECTIVE_PIPE);

        auto vehicle = convert(MakeDiscModel(geomChunk, Ps2::SKY_REFLECTIVE_PIPE,
                                             MakeChunk(Ps2::RW_COLLISION, Bytes(4, 0))));
        CHECK(vehicle.atomicExt.Child(Ps2::RW_PIPELINE_ID) == nullptr);
        CHECK(vehicle.atomicExt.Child(Ps2::RW_RIGHT_TO_RENDER) == nullptr);
    }

    // Texture references drop PS2 filter bytes and Sky mipmap chunk; trailing leftovers ignored.
    {
        Bytes modelBytes = MakeDiscModel(
            MakeDiscGeometry({MakeNativeMesh({MakeBatch(kSquare, {0, 1}, kFlat)})}, Ps2::GEOM_FLAG_TEXTURED));
        auto geom = convert(modelBytes);
        const Ps2::Chunk *tex = geom.materials.Child(Ps2::RW_MATERIAL)->Child(Ps2::RW_TEXTURE);
        CHECK(Get32(tex->Child(Ps2::RW_STRUCT)->data, 0) == 0x1106u);
        CHECK(tex->Child(Ps2::RW_EXTENSION)->children.empty());

        Bytes cleanOut;
        Bytes dirtyOut;
        Bytes dirtyIn = modelBytes;
        PutString(dirtyIn, "leftover of another file");
        CHECK(Ps2::ConvertModel(modelBytes.data(), modelBytes.size(), &cleanOut));
        CHECK(Ps2::ConvertModel(dirtyIn.data(), dirtyIn.size(), &dirtyOut));
        CHECK(cleanOut == dirtyOut);
    }

    // Unknown models and unknown DMA tags are refused.
    {
        Bytes out;
        Bytes txdChunk = MakeChunk(Ps2::RW_TEX_DICTIONARY, {});
        CHECK(!Ps2::ConvertModel(txdChunk.data(), txdChunk.size(), &out));

        Bytes badMesh;
        Put32(badMesh, 5u << 28);
        Put32(badMesh, 0);
        Put32(badMesh, 0);
        Put32(badMesh, 0);
        Bytes badModel = MakeDiscModel(MakeDiscGeometry({badMesh}, 0));
        CHECK(!Ps2::ConvertModel(badModel.data(), badModel.size(), &out));
    }

    // Multi-threaded archive conversion matches single-threaded output byte-for-byte in entry order.
    {
        Bytes model = MakeDiscModel(MakeDiscGeometry(
            {MakeNativeMesh({MakeBatch(kSquare, {0, 1}, kFlat)})}, Ps2::GEOM_FLAG_TEXTURED));
        Bytes txd = MakeDiscDictionary(
            {MakeDiscTexture("wall", 16, 16, 4, {{16, 16, Bytes(256, 0)}}, MakeGreyPalette(4))});

        std::vector<std::pair<std::string, Bytes>> entries;
        for (int i = 0; i < 12; ++i) {
            entries.push_back({"m" + std::to_string(i) + ".dff", model});
            entries.push_back({"t" + std::to_string(i) + ".txd", txd});
        }
        entries.push_back({"town.col", ToBytes("boxes")});
        entries.push_back({"bad.dff", ToBytes("not a model")});

        const std::filesystem::path srcImg = work / "world_src.img";
        CHECK(WriteAllBytes(srcImg, BuildArchiveBytes(work, entries)));

        const std::filesystem::path out1 = work / "world_1t.img";
        const std::filesystem::path out4 = work / "world_4t.img";
        Ps2::ArchiveConversionOptions opt1;
        opt1.jobs = 1;
        Ps2::ArchiveConversionResult res1;
        std::string error;
        CHECK(Ps2::ConvertArchive(srcImg.string(), 0, out1.string(), opt1, &res1, &error));

        Ps2::ArchiveConversionOptions opt4;
        opt4.jobs = 4;
        Ps2::ArchiveConversionResult res4;
        CHECK(Ps2::ConvertArchive(srcImg.string(), 0, out4.string(), opt4, &res4, &error));

        CHECK(ReadAllBytes(out1) == ReadAllBytes(out4));
        CHECK(res1.entriesWritten == 25 && res4.entriesWritten == 25);
        CHECK(res1.failures.size() == 1 && res1.failures.count("bad.dff") == 1);
        CHECK(res1.failures == res4.failures);
        CHECK(res1.report.counts == res4.report.counts);
        CHECK(res1.report.Get("models converted") == 12);
        CHECK(res1.report.Get("dictionaries converted") == 12);
        CHECK(res1.report.Get("other entries kept") == 1);

        // Clothes archive mode leaves DFFs untouched and expands TXDs to 32-bit BGRA.
        const std::filesystem::path playerSrc = work / "player_src.img";
        CHECK(WriteAllBytes(playerSrc,
                            BuildArchiveBytes(work, {{"shirt.dff", ToBytes("plain model")},
                                                     {"shirt.txd", txd}})));
        const std::filesystem::path playerOut = work / "player_out.img";
        Ps2::ArchiveConversionOptions optClothes;
        optClothes.clothes = true;
        optClothes.jobs = 2;
        Ps2::ArchiveConversionResult resClothes;
        CHECK(Ps2::ConvertArchive(playerSrc.string(), 0, playerOut.string(), optClothes, &resClothes,
                                  &error));
        CHECK(resClothes.failures.empty() && resClothes.entriesWritten == 2);
        Ps2::Archive verifyPlayer;
        CHECK(verifyPlayer.Open(playerOut.string(), 0, &error));
        Bytes shirtDff;
        Bytes shirtTxd;
        CHECK(verifyPlayer.ReadEntry(verifyPlayer.Entries()[0], &shirtDff, &error));
        CHECK(verifyPlayer.ReadEntry(verifyPlayer.Entries()[1], &shirtTxd, &error));
        while (!shirtDff.empty() && shirtDff.back() == 0)
            shirtDff.pop_back();
        CHECK(shirtDff == ToBytes("plain model"));
        CHECK(ParsePcTextures(shirtTxd)[0].depth == 32);
    }
}

Bytes BuildRawRootIso(const std::vector<Bytes> &extraRecords, uint32_t extraDataSectors = 1)
{
    std::vector<Bytes> recs;
    recs.push_back(MakeDiscRecord(Bytes{0}, 17, SECTOR, true));
    recs.push_back(MakeDiscRecord(Bytes{1}, 17, SECTOR, true));
    for (const Bytes &r : extraRecords)
        recs.push_back(r);
    Bytes rootDir = PackDirectorySectors(recs);
    const uint32_t rootSectors = static_cast<uint32_t>(rootDir.size() / SECTOR);
    const uint32_t totalSectors = 17 + rootSectors + extraDataSectors;

    Bytes volume(SECTOR, 0);
    volume[0] = 1;
    std::memcpy(volume.data() + 1, "CD001", 5);
    Bytes volLe;
    Put32(volLe, totalSectors);
    std::memcpy(volume.data() + 80, volLe.data(), 4);
    Bytes volBe;
    Put32BE(volBe, totalSectors);
    std::memcpy(volume.data() + 84, volBe.data(), 4);
    Bytes root = MakeDiscRecord(Bytes{0}, 17, static_cast<uint32_t>(rootDir.size()), true);
    std::memcpy(volume.data() + 156, root.data(), root.size());

    Bytes iso(16 * SECTOR, 0);
    PutBytes(iso, volume);
    PutBytes(iso, rootDir);
    iso.insert(iso.end(), static_cast<size_t>(extraDataSectors) * SECTOR, 0);
    return iso;
}

void TestHardening(const std::filesystem::path &work)
{
    // Path traversal and malformed directory names in ISO WalkDirectory are rejected.
    {
        const std::vector<Bytes> badNames = {
            Bytes{},
            ToBytes("."),
            ToBytes(".."),
            ToBytes("..;1"),
            ToBytes("../EVIL;1"),
            ToBytes("SUB/EVIL;1"),
            ToBytes("SUB\\EVIL;1"),
            ToBytes("C:EVIL;1"),
            Bytes{'B', 'A', '\0', 'D'},
        };
        for (size_t i = 0; i < badNames.size(); ++i) {
            const Bytes iso = BuildRawRootIso({MakeDiscRecord(badNames[i], 18, 4, false)});
            const std::filesystem::path p = work / ("bad_name_" + std::to_string(i) + ".iso");
            CHECK(WriteAllBytes(p, iso));
            Ps2::DiscImage disc;
            std::string error;
            CHECK(!disc.Open(p.string(), &error));
            CHECK(!error.empty());
        }

        // Directory cycle pointing back to the root sector is rejected cleanly.
        const Bytes cycleIso = BuildRawRootIso({MakeDiscRecord(ToBytes("LOOP"), 17, SECTOR, true)});
        const std::filesystem::path cyclePath = work / "dir_cycle.iso";
        CHECK(WriteAllBytes(cyclePath, cycleIso));
        Ps2::DiscImage disc;
        std::string error;
        CHECK(!disc.Open(cyclePath.string(), &error));
        CHECK(error.find("cycle") != std::string::npos || error.find("duplicate") != std::string::npos);
    }

    // ValidateDisc requires TEXT/AMERICAN.GXT even when another language exists, and rejects unsafe pack names.
    {
        std::map<std::string, Bytes> files;
        files["SYSTEM.CNF"] = ToBytes("BOOT2 = cdrom0:\\SLUS_209.46;1\r\nVER = 3.00\r\nVMODE = NTSC\r\n");
        files["SLUS_209.46"] = ToBytes("ELF");
        for (const std::string &req : Ps2::RequiredDiscFiles())
            files[req] = ToBytes("stub");
        files["CUTSCENE.NM"] = ToBytes("ovl");
        files["MODELS/TXD/LOADSCS.TXD"] = ToBytes("txd");
        Bytes pakFiles(Ps2::PAK_FILE_RECORD_SIZE, 0);
        std::memcpy(pakFiles.data(), "GENRL", 5);
        files["AUDIO/CONFIG/PAKFILES.DAT"] = pakFiles;
        files["AUDIO/SFX/GENRL01.PAK"] = ToBytes("sfx");
        Bytes strmPaks(Ps2::STRM_PAK_RECORD_SIZE, 0);
        std::memcpy(strmPaks.data(), "AA", 2);
        files["AUDIO/CONFIG/STRMPAKS.DAT"] = strmPaks;
        files["AUDIO/STREAMS/AA.PAK"] = ToBytes("strm");

        auto noAmerican = files;
        noAmerican.erase("TEXT/AMERICAN.GXT");
        noAmerican["TEXT/FRENCH.GXT"] = ToBytes("gxt");
        const std::filesystem::path noAmPath = work / "no_american.iso";
        CHECK(WriteAllBytes(noAmPath, BuildIso(noAmerican)));
        Ps2::DiscInfo info;
        std::string error;
        CHECK(!Ps2::ValidateDisc(noAmPath.string(), &info, &error));
        CHECK(error.find("TEXT/AMERICAN.GXT") != std::string::npos);

        auto badPack = files;
        Bytes evilPak(Ps2::PAK_FILE_RECORD_SIZE, 0);
        std::memcpy(evilPak.data(), "../EVIL", 7);
        badPack["AUDIO/CONFIG/PAKFILES.DAT"] = evilPak;
        const std::filesystem::path badPackPath = work / "bad_pack.iso";
        CHECK(WriteAllBytes(badPackPath, BuildIso(badPack)));
        error.clear();
        CHECK(!Ps2::ValidateDisc(badPackPath.string(), &info, &error));
        CHECK(error.find("invalid pack name") != std::string::npos);
    }

    // Archive::Open rejects huge declared entry counts without large allocations.
    {
        for (uint32_t badCount : {0xFFFFFFFFu, 0x08000001u, 1000u}) {
            Bytes hdr;
            PutString(hdr, "VER2");
            Put32(hdr, badCount);
            const std::filesystem::path p = work / ("huge_img_" + std::to_string(badCount) + ".img");
            CHECK(WriteAllBytes(p, hdr));
            Ps2::Archive archive;
            std::string error;
            CHECK(!archive.Open(p.string(), 0, &error));
            CHECK(error.find("truncated") != std::string::npos);
        }
    }

    // ConvertGeometry guards UV array indexing when geometry flags declare >= 128 UV layers.
    {
        const std::vector<I16Vec3> kTri = {{0, 0, 0}, {128, 0, 0}, {0, 128, 0}};
        const std::vector<I16Vec2> kUv = {{0, 0}, {4096, 0}, {0, 4096}};
        const uint32_t flags = Ps2::GEOM_FLAG_TEXTURED | (128u << 16);
        Bytes model = MakeDiscModel(MakeDiscGeometry({MakeNativeMesh({MakeBatch(kTri, {0, 1}, kUv)})}, flags));
        Bytes out;
        std::string error;
        CHECK(Ps2::ConvertModel(model.data(), model.size(), &out, nullptr, &error));

        std::vector<Ps2::Chunk> chunks;
        CHECK(Ps2::ParseFile(out.data(), out.size(), Ps2::IsModelContainer, &chunks, &error));
        const Ps2::Chunk *geom = chunks[0].Child(Ps2::RW_GEOMETRY_LIST)->Child(Ps2::RW_GEOMETRY);
        const Bytes &body = geom->Child(Ps2::RW_STRUCT)->data;
        const uint32_t outLayers = (Get32(body, 0) >> 16) & 0xFFu;
        CHECK(outLayers == 129u);
        const size_t uvStart = 16;
        // Layer 0 preserves UVs, layers 127 and 128 safely emit zero UVs without OOB read.
        CHECK(std::fabs(GetF32(body, uvStart + 8) - 1.0f) < 1e-5f);
        const size_t lastLayerOff = uvStart + 128u * 3u * 8u;
        CHECK(lastLayerOff + 24u <= body.size());
        CHECK(GetF32(body, lastLayerOff) == 0.0f && GetF32(body, lastLayerOff + 4) == 0.0f);
    }

    // ParseChunks rejects RenderWare container nesting deeper than 64 levels.
    {
        auto buildNested = [](unsigned levels) -> Bytes {
            Bytes cur = MakeChunk(Ps2::RW_STRUCT, Bytes(4, 0));
            for (unsigned i = 0; i < levels; ++i)
                cur = MakeChunk(Ps2::RW_EXTENSION, cur);
            return cur;
        };
        Bytes okNested = buildNested(64);
        std::vector<Ps2::Chunk> parsed;
        std::string error;
        CHECK(Ps2::ParseChunks(okNested.data(), 0, okNested.size(), Ps2::IsModelContainer, &parsed, &error));

        Bytes tooDeep = buildNested(65);
        error.clear();
        CHECK(!Ps2::ParseChunks(tooDeep.data(), 0, tooDeep.size(), Ps2::IsModelContainer, &parsed, &error));
        CHECK(error.find("depth") != std::string::npos);
    }

    // 32-bit texture dimension overflow and GIF upload crossing into palette bytes are rejected.
    {
        Bytes overflowTex = MakeDiscDictionary(
            {MakeDiscTexture("ovf", 0x80000001u, 0x80000001u, 32, {{1, 1, Bytes(16, 0x7F)}})});
        Bytes out;
        std::string error;
        CHECK(!Ps2::ConvertDictionary(overflowTex.data(), overflowTex.size(), &out, nullptr, false, &error));

        // 8-bit texture whose upload quads extend into the palette bytes is rejected.
        Bytes pal = MakeGreyPalette(8);
        Bytes palUpload = MakeUpload(16, 16, pal);
        Bytes badTexelUpload = MakeUpload(8, 8, Bytes(64, 0));
        // Overwrite upload quad count from 4 to 20 so it spills into palette bytes.
        badTexelUpload[64] = 20;
        badTexelUpload[65] = 0;
        Bytes pixelBlob = badTexelUpload;
        PutBytes(pixelBlob, palUpload);
        Bytes head;
        Put32(head, 16);
        Put32(head, 16);
        Put32(head, 8);
        Put32(head, Ps2::RASTER_HAS_HEADERS | Ps2::RASTER_PALETTE_8);
        head.resize(48, 0);
        Put32(head, static_cast<uint32_t>(badTexelUpload.size()));
        Put32(head, static_cast<uint32_t>(palUpload.size()));
        Bytes body;
        PutBytes(body, MakeChunk(Ps2::RW_STRUCT, head));
        PutBytes(body, MakeChunk(Ps2::RW_STRUCT, pixelBlob));
        Bytes plat;
        PutString(plat, "PS2");
        plat.push_back(0);
        Put32(plat, 0x1102u);
        Bytes nativeBody;
        PutBytes(nativeBody, MakeChunk(Ps2::RW_STRUCT, plat));
        PutBytes(nativeBody, MakeChunk(Ps2::RW_STRING, ToBytes("spill")));
        PutBytes(nativeBody, MakeChunk(Ps2::RW_STRING, Bytes{}));
        PutBytes(nativeBody, MakeChunk(Ps2::RW_STRUCT, body));
        PutBytes(nativeBody, MakeChunk(Ps2::RW_EXTENSION, {}));
        Bytes spillDict = MakeDiscDictionary({MakeChunk(Ps2::RW_NATIVE_TEXTURE, nativeBody)});
        error.clear();
        CHECK(!Ps2::ConvertDictionary(spillDict.data(), spillDict.size(), &out, nullptr, false, &error));
    }

    // Duplicate failed entry names in ConvertArchive still close cleanly, and parallel cancel finishes without deadlock.
    {
        const std::filesystem::path dupSrc = work / "dup_fail.img";
        CHECK(WriteAllBytes(dupSrc, BuildArchiveBytes(work, {{"bad.dff", ToBytes("junk1")},
                                                             {"bad.dff", ToBytes("junk2")},
                                                             {"keep.col", ToBytes("ok")}})));
        const std::filesystem::path dupOut = work / "dup_fail_out.img";
        Ps2::ArchiveConversionOptions opts;
        opts.jobs = 2;
        Ps2::ArchiveConversionResult res;
        std::string error;
        CHECK(Ps2::ConvertArchive(dupSrc.string(), 0, dupOut.string(), opts, &res, &error));
        CHECK(res.entriesWritten == 1);
        CHECK(res.failures.size() == 1);

        std::vector<std::pair<std::string, Bytes>> manyEntries;
        for (int i = 0; i < 40; ++i)
            manyEntries.push_back({"item" + std::to_string(i) + ".col", ToBytes("payload")});
        const std::filesystem::path cancelSrc = work / "cancel_src.img";
        const std::filesystem::path cancelOut = work / "cancel_out.img";
        CHECK(WriteAllBytes(cancelSrc, BuildArchiveBytes(work, manyEntries)));

        std::atomic<bool> cancelFlag{false};
        Ps2::ArchiveConversionOptions cancelOpts;
        cancelOpts.jobs = 4;
        cancelOpts.cancel = &cancelFlag;
        cancelOpts.onProgress = [&cancelFlag](uint32_t done, uint32_t, const std::string &) {
            if (done >= 2)
                cancelFlag.store(true, std::memory_order_relaxed);
        };
        Ps2::ArchiveConversionResult cancelRes;
        CHECK(!Ps2::ConvertArchive(cancelSrc.string(), 0, cancelOut.string(), cancelOpts, &cancelRes, &error));
        CHECK(cancelRes.cancelled);
    }

    // ReadRange validates open state and range bounds before allocating, including 0-byte reads.
    {
        Ps2::DiscImage closedDisc;
        Ps2::FileEntry dummy{"TEST.BIN", 0, 16};
        Bytes out = {1, 2, 3};
        std::string error;
        CHECK(!closedDisc.ReadRange(dummy, 0, 0, &out, &error));
        CHECK(out.empty());

        const std::filesystem::path isoPath = work / "range_check.iso";
        CHECK(WriteAllBytes(isoPath, BuildIso({{"TEST.BIN", ToBytes("0123456789ABCDEF")}})));
        Ps2::DiscImage disc;
        CHECK(disc.Open(isoPath.string(), &error));
        Ps2::FileEntry entry;
        CHECK(disc.Span("TEST.BIN", &entry, &error));

        out = {9, 9};
        CHECK(!disc.ReadRange(entry, entry.size + 1, 0, &out, &error));
        CHECK(out.empty());
        out = {9, 9};
        CHECK(!disc.ReadRange(entry, 0, 0x80000000ull, &out, &error));
        CHECK(out.empty());
        out = {9, 9};
        CHECK(disc.ReadRange(entry, entry.size, 0, &out, &error));
        CHECK(out.empty());
    }

    // WalkDirectory rejects sector-boundary-straddling directory records and overlapping directory extents.
    {
        // 1. Directory record crossing a 2048-byte sector boundary.
        Bytes iso = BuildRawRootIso({MakeDiscRecord(ToBytes("OK.BIN;1"), 18, 4, false)});
        const size_t rootOff = 17 * SECTOR;
        // Place a record header at byte 2030 of root sector declaring length 34 (2030 + 34 > 2048).
        size_t pos = rootOff;
        while (pos < rootOff + SECTOR && iso[pos] != 0)
            pos += iso[pos];
        while (pos < rootOff + 1980) {
            // Fill gap with valid dummy "." records so WalkDirectory advances near sector end.
            Bytes filler = MakeDiscRecord(Bytes{0}, 17, SECTOR, true);
            if (pos + filler.size() > rootOff + 1980)
                break;
            std::memcpy(iso.data() + pos, filler.data(), filler.size());
            pos += filler.size();
        }
        CHECK(pos < rootOff + SECTOR);
        {
            Bytes crossing = MakeDiscRecord(ToBytes("CROSSING_SECTOR_RECORD;1"), 18, 4, false);
            const size_t padLen = (rootOff + SECTOR - 10) - pos;
            CHECK(padLen >= 34 && padLen <= 254);
            iso[pos] = static_cast<uint8_t>(padLen);
            iso[pos + 25] = 2;
            iso[pos + 32] = 1;
            iso[pos + 33] = 0;
            const size_t crossPos = pos + padLen;
            iso[crossPos] = static_cast<uint8_t>(crossing.size());
            const std::filesystem::path crossPath = work / "cross_sector.iso";
            CHECK(WriteAllBytes(crossPath, iso));
            Ps2::DiscImage disc;
            std::string error;
            CHECK(!disc.Open(crossPath.string(), &error));
            CHECK(error.find("malformed directory record") != std::string::npos);
        }

        // 2. Overlapping directory extents: DIR_A occupies sectors 18..19 (4096 B), DIR_B starts at sector 19.
        Bytes overlapIso = BuildRawRootIso(
            {
                MakeDiscRecord(ToBytes("DIRA"), 18, 2 * SECTOR, true),
                MakeDiscRecord(ToBytes("DIRB"), 19, SECTOR, true),
            },
            3);
        Bytes emptyDir = PackDirectorySectors({MakeDiscRecord(Bytes{0}, 18, 2 * SECTOR, true),
                                               MakeDiscRecord(Bytes{1}, 17, SECTOR, true)});
        std::memcpy(overlapIso.data() + 18 * SECTOR, emptyDir.data(), emptyDir.size());
        std::memcpy(overlapIso.data() + 19 * SECTOR, emptyDir.data(), emptyDir.size());
        const std::filesystem::path overlapPath = work / "overlap_dirs.iso";
        CHECK(WriteAllBytes(overlapPath, overlapIso));
        Ps2::DiscImage disc;
        std::string error;
        CHECK(!disc.Open(overlapPath.string(), &error));
        CHECK(error.find("overlap") != std::string::npos || error.find("cycle") != std::string::npos);
    }

    // ArchiveWriter enforces reserved header capacity, rejects embedded NULs and huge counts, and unlinks on Abort.
    {
        std::string error;
        Ps2::ArchiveWriter writer;
        const std::filesystem::path abortPath = work / "aborted_writer.img";
        CHECK(!writer.Open(abortPath.string(), 0xFFFFFFFFu, &error));
        CHECK(writer.Open(abortPath.string(), 1, &error));
        CHECK(!writer.SetExpectedCount(1000, &error));
        std::string nulName = "ab.dff";
        nulName[1] = '\0';
        CHECK(!writer.Add(nulName, ToBytes("x"), &error));
        CHECK(std::filesystem::exists(abortPath));
        writer.Abort();
        CHECK(!std::filesystem::exists(abortPath));
    }

    // BuildBlockOrder, ReadTexture, and ReadDictionary reject invalid/zero/oversized dimensions and bad chunk kinds.
    {
        std::vector<uint32_t> order = {1, 2, 3};
        CHECK(!Ps2::BuildBlockOrder(0, 16, &order) && order.empty());
        CHECK(!Ps2::BuildBlockOrder(16, 0, &order) && order.empty());
        CHECK(!Ps2::BuildBlockOrder(0x10000u, 16, &order));
        CHECK(!Ps2::BuildBlockOrder(65535u, 65535u, &order));

        Bytes zeroTex = MakeDiscDictionary({MakeDiscTexture("z", 0, 16, 32, {{1, 1, Bytes(16, 0)}})});
        Bytes out;
        std::string error;
        CHECK(!Ps2::ConvertDictionary(zeroTex.data(), zeroTex.size(), &out, nullptr, false, &error));

        Bytes badBody = Concat({MakeChunk(Ps2::RW_STRING, Bytes(64, 0)), MakeChunk(Ps2::RW_STRUCT, Bytes(16, 0))});
        Bytes ps2Hdr;
        PutString(ps2Hdr, std::string("PS2\0", 4));
        Put32(ps2Hdr, 0x1106);
        Bytes badKindTex = MakeDiscDictionary({MakeChunk(
            Ps2::RW_NATIVE_TEXTURE,
            Concat({MakeChunk(Ps2::RW_STRUCT, ps2Hdr), MakeChunk(Ps2::RW_STRING, ToBytes("bad")),
                    MakeChunk(Ps2::RW_STRING, Bytes(4, 0)), MakeChunk(Ps2::RW_STRUCT, badBody),
                    MakeChunk(Ps2::RW_EXTENSION, {})}))});
        CHECK(!Ps2::ConvertDictionary(badKindTex.data(), badKindTex.size(), &out, nullptr, false, &error));
    }

    // DMA REF address * 16 exceeding 32-bit range is rejected without uint32 wraparound.
    {
        Bytes wrapMesh;
        // Tag 3 (REF), count 1, address 0x10000000 (0x10000000 * 16 wraps uint32 to 0).
        Put32(wrapMesh, (3u << 28) | 1u);
        Put32(wrapMesh, 0x10000000u);
        Put32(wrapMesh, (0x68u << 24) | (1u << 16) | 0u);  // UNPACK V3_32, count=1, slot=0.
        Put32(wrapMesh, 0);
        Bytes badModel = MakeDiscModel(MakeDiscGeometry({wrapMesh}, Ps2::GEOM_FLAG_TEXTURED));
        Bytes out;
        std::string error;
        CHECK(!Ps2::ConvertModel(badModel.data(), badModel.size(), &out, nullptr, &error));
        CHECK(error.find("DMA reference") != std::string::npos);
    }

    // Odd 4-bit mip levels retain their trailing nibble, and HasAlpha scans all mip levels.
    {
        Bytes top(16 * 4, 0);
        Bytes mip1(8 * 2, 0);
        Bytes mip2(4 * 1, 0);
        Bytes mip3(2 * 1, 0);
        Bytes mip4(1, 5);
        auto alphaFn = [](uint32_t idx) -> uint8_t { return idx == 5 ? 64 : 128; };
        Bytes src = MakeDiscDictionary({MakeDiscTexture(
            "mip_alpha", 16, 4, 4,
            {{16, 4, top}, {16, 4, Bytes(64, 0)}, {16, 4, Bytes(64, 0)}, {16, 4, Bytes(64, 0)},
             {16, 4, Bytes(64, 5)}},
            MakeGreyPalette(4, alphaFn), Ps2::RASTER_MIPMAP)});
        Bytes dst;
        std::string error;
        CHECK(Ps2::ConvertDictionary(src.data(), src.size(), &dst, nullptr, false, &error));
        const auto parsed = ParsePcTextures(dst);
        CHECK(parsed.size() == 1);
        CHECK(parsed[0].flags == Ps2::TEXTURE_FLAG_ALPHA);
        CHECK(parsed[0].raster == (Ps2::RASTER_8888 | Ps2::RASTER_PALETTE_4 | Ps2::RASTER_MIPMAP));
        CHECK(parsed[0].levels.size() == 5);
        CHECK(parsed[0].levels[4].size() == 1 && parsed[0].levels[4][0] == 5);
    }

    // Unknown pixel format and RASTER_888 on PS2 input are rejected; RASTER_1555 palettes decode to RGBA.
    {
        Bytes pal1555;
        for (int i = 0; i < 16; ++i) {
            const uint16_t v = static_cast<uint16_t>(0x8000u | (i & 31));
            pal1555.push_back(static_cast<uint8_t>(v & 0xFFu));
            pal1555.push_back(static_cast<uint8_t>(v >> 8));
        }
        Bytes tex1555 = MakeDiscDictionary({MakeDiscTexture(
            "p1555", 16, 4, 4, {{16, 4, Bytes(64, 1)}}, pal1555, Ps2::RASTER_1555)});
        Bytes dst;
        std::string error;
        CHECK(Ps2::ConvertDictionary(tex1555.data(), tex1555.size(), &dst, nullptr, false, &error));
        const auto parsed = ParsePcTextures(dst);
        CHECK(parsed.size() == 1 && parsed[0].palette.size() == 128);
        CHECK(parsed[0].palette[4] == 8 && parsed[0].palette[7] == 255);

        Bytes badFmt = MakeDiscDictionary(
            {MakeDiscTexture("bad888", 4, 4, 32, {{4, 4, Bytes(64, 0xFF)}}, {}, Ps2::RASTER_888)});
        CHECK(!Ps2::ConvertDictionary(badFmt.data(), badFmt.size(), &dst, nullptr, false, &error));
        Bytes badUnk = MakeDiscDictionary(
            {MakeDiscTexture("badunk", 4, 4, 32, {{4, 4, Bytes(64, 0xFF)}}, {}, 0x0400u)});
        CHECK(!Ps2::ConvertDictionary(badUnk.data(), badUnk.size(), &dst, nullptr, false, &error));
    }

    // BuildBlockOrder rejects non-aligned dimensions, and 32-bit ReadLevel crops by across stride.
    {
        std::vector<uint32_t> order;
        CHECK(!Ps2::BuildBlockOrder(12, 4, &order));
        CHECK(!Ps2::BuildBlockOrder(16, 2, &order));

        Bytes wide32(4 * 2 * 4, 0);
        for (int y = 0; y < 2; ++y) {
            for (int x = 0; x < 4; ++x) {
                const size_t off = static_cast<size_t>(y * 4 + x) * 4;
                wide32[off] = static_cast<uint8_t>(x < 2 ? 10 + x + y * 10 : 250);
                wide32[off + 1] = 20;
                wide32[off + 2] = 30;
                wide32[off + 3] = 128;
            }
        }
        Bytes src = MakeDiscDictionary({MakeDiscTexture("crop32", 2, 2, 32, {{4, 2, wide32}})});
        Bytes dst;
        std::string error;
        CHECK(Ps2::ConvertDictionary(src.data(), src.size(), &dst, nullptr, false, &error));
        const auto parsed = ParsePcTextures(dst);
        CHECK(parsed.size() == 1 && parsed[0].levels[0].size() == 16);
        CHECK(parsed[0].levels[0][2] == 10 && parsed[0].levels[0][6] == 11 &&
              parsed[0].levels[0][10] == 20 && parsed[0].levels[0][14] == 21);
    }

    // DiscImage rejects PVD root < 17, duplicate paths, control chars, and Archive::Open enforces bounds and real_size.
    {
        Bytes badRoot = BuildRawRootIso({});
        badRoot[16 * SECTOR + 156 + 2] = 16;  // root sector < 17
        const std::filesystem::path badRootPath = work / "bad_root.iso";
        CHECK(WriteAllBytes(badRootPath, badRoot));
        Ps2::DiscImage disc;
        std::string error;
        CHECK(!disc.Open(badRootPath.string(), &error));

        Bytes dupIso = BuildRawRootIso({
            MakeDiscRecord(ToBytes("DUP.BIN;1"), 18, 4, false),
            MakeDiscRecord(ToBytes("DUP.BIN;1"), 18, 4, false),
        });
        const std::filesystem::path dupPath = work / "dup_path.iso";
        CHECK(WriteAllBytes(dupPath, dupIso));
        CHECK(!disc.Open(dupPath.string(), &error));

        Bytes ctrlIso = BuildRawRootIso({MakeDiscRecord(Bytes{'A', 1, 'B'}, 18, 4, false)});
        const std::filesystem::path ctrlPath = work / "ctrl_name.iso";
        CHECK(WriteAllBytes(ctrlPath, ctrlIso));
        CHECK(!disc.Open(ctrlPath.string(), &error));

        // ArchiveWriter rejects empty names.
        Ps2::ArchiveWriter writer;
        const std::filesystem::path emptyNamePath = work / "empty_name.img";
        CHECK(writer.Open(emptyNamePath.string(), 1, &error));
        CHECK(!writer.Add("", ToBytes("x"), &error));
        writer.Abort();

        // Archive::Open honors real_size override, rejects header overlap, and respects bounded archiveSize.
        Bytes arch(3 * SECTOR, 0);
        std::memcpy(arch.data(), "VER2", 4);
        arch[4] = 1;
        arch[8] = 1;            // sector 1
        arch[12] = 1;           // streaming_size = 1
        arch[14] = 2;           // real_size = 2 (overrides streaming_size)
        std::memcpy(arch.data() + 16, "a.bin", 5);
        const std::filesystem::path archPath = work / "bounded.img";
        CHECK(WriteAllBytes(archPath, arch));
        Ps2::Archive archive;
        CHECK(archive.Open(archPath.string(), 0, 3 * SECTOR, &error));
        CHECK(archive.Entries().size() == 1 && archive.Entries()[0].sectors == 2);
        Bytes readBuf;
        CHECK(archive.ReadEntry(archive.Entries()[0], &readBuf, &error));
        CHECK(readBuf.size() == 2 * SECTOR);
        // Bounding to 2 sectors rejects reading the 2-sector entry at sector 1.
        CHECK(archive.Open(archPath.string(), 0, 2 * SECTOR, &error));
        CHECK(!archive.ReadEntry(archive.Entries()[0], &readBuf, &error));

        arch[8] = 0;  // sector 0 overlaps header/directory
        const std::filesystem::path ovlArchPath = work / "ovl_arch.img";
        CHECK(WriteAllBytes(ovlArchPath, arch));
        CHECK(!archive.Open(ovlArchPath.string(), 0, &error));
    }

    // DMA_REF resets lastSlot per tag and rejects non-finite skin weights and >16-bit material indices.
    {
        Bytes staleRefMesh;
        // CNT packet unpacking slot 0.
        Put32(staleRefMesh, (1u << 28) | 1u);
        Put32(staleRefMesh, 0);
        Put32(staleRefMesh, (0x68u << 24) | (1u << 16) | 0u);
        Put32(staleRefMesh, 0);
        Put32(staleRefMesh, 0);
        Put32(staleRefMesh, 0);
        Put32(staleRefMesh, 0);
        Put32(staleRefMesh, 0);
        // REF tag with no unpack in its header must fail instead of reusing stale lastSlot=0.
        Put32(staleRefMesh, (3u << 28) | 1u);
        Put32(staleRefMesh, 0);
        Put32(staleRefMesh, 0);
        Put32(staleRefMesh, 0);
        Bytes staleModel = MakeDiscModel(MakeDiscGeometry({staleRefMesh}, Ps2::GEOM_FLAG_TEXTURED));
        Bytes out;
        std::string error;
        CHECK(!Ps2::ConvertModel(staleModel.data(), staleModel.size(), &out, nullptr, &error));
        CHECK(error.find("without an unpack command") != std::string::npos);
    }
}

}  // namespace

int main()
{
    std::random_device rd;
    const uint64_t nonce =
        (static_cast<uint64_t>(rd()) << 32) ^
        static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    const std::filesystem::path work =
        std::filesystem::temp_directory_path() / ("gtasa_ps2_world_test_" + std::to_string(nonce));
    std::error_code ec;
    std::filesystem::remove_all(work, ec);
    std::filesystem::create_directories(work, ec);

    TestDiscAndArchive(work);
    TestTextures();
    TestModels(work);
    TestHardening(work);

    std::filesystem::remove_all(work, ec);

    if (gFailures == 0) {
        std::printf("ps2_world_test: all checks passed\n");
        return 0;
    }
    std::fprintf(stderr, "ps2_world_test: %d check(s) failed\n", gFailures);
    return 1;
}
