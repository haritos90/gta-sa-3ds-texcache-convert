#include "pc_downgrade/pc_downgrade.h"
#include "ps2/ps2_audio.h"
#include "ps2/ps2_disc.h"
#include "ps2/ps2_loose.h"
#include "ps2/ps2_models.h"
#include "ps2/ps2_pipeline.h"
#include "ps2/ps2_texts.h"
#include "ps2/ps2_textures.h"
#include "texcache.h"
#include "texcache_host.h"
#include "texcache_ui.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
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
#include <utility>
#include <vector>

namespace {

namespace fs = std::filesystem;

constexpr uint32_t RW_VERSION = 0x1803FFFFu;
constexpr uint32_t SECTOR = Ps2::DISC_SECTOR;

int gFailures = 0;

#define CHECK(condition)                                                                                               \
    do {                                                                                                               \
        if (!(condition)) {                                                                                            \
            std::fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #condition);                         \
            ++gFailures;                                                                                               \
        }                                                                                                              \
    } while (0)

using Bytes = std::vector<uint8_t>;

void Put16(Bytes &out, uint16_t v)
{
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
}

void PutI16(Bytes &out, int16_t v)
{
    Put16(out, static_cast<uint16_t>(v));
}

void Put32(Bytes &out, uint32_t v)
{
    for (int i = 0; i < 4; ++i)
        out.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFFu));
}

void PutI32(Bytes &out, int32_t v)
{
    Put32(out, static_cast<uint32_t>(v));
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

void WriteU16(uint8_t *p, uint16_t v)
{
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
}

void WriteI16(uint8_t *p, int16_t v)
{
    WriteU16(p, static_cast<uint16_t>(v));
}

void WriteU32(uint8_t *p, uint32_t v)
{
    for (int i = 0; i < 4; ++i)
        p[i] = static_cast<uint8_t>((v >> (8 * i)) & 0xFFu);
}

void WriteI32(uint8_t *p, int32_t v)
{
    WriteU32(p, static_cast<uint32_t>(v));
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

Bytes ToBytes(const std::string &s)
{
    return Bytes(s.begin(), s.end());
}

std::string UpperAscii(std::string s)
{
    for (char &c : s) {
        if (c >= 'a' && c <= 'z')
            c = static_cast<char>(c - ('a' - 'A'));
    }
    return s;
}

bool WriteAllBytes(const fs::path &path, const Bytes &data)
{
    std::error_code ec;
    if (!path.parent_path().empty())
        fs::create_directories(path.parent_path(), ec);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out)
        return false;
    if (!data.empty())
        out.write(reinterpret_cast<const char *>(data.data()), static_cast<std::streamsize>(data.size()));
    return out.good();
}

std::string ReadAllText(const fs::path &path)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return {};
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

Bytes ReadAllBytes(const fs::path &path)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return {};
    return Bytes(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

class TempDir {
public:
    explicit TempDir(const std::string &tag)
    {
        static std::atomic<int> counter(0);
        std::random_device rd;
        const uint64_t nonce =
            (static_cast<uint64_t>(rd()) << 32) ^
            static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
        path_ = fs::temp_directory_path() /
                ("gtasa_ps2_pipeline_test_" + tag + "_" + std::to_string(nonce) + "_" +
                 std::to_string(counter.fetch_add(1)));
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

// --- Synthetic ISO 9660 Builder ---

Bytes MakeDiscRecord(const Bytes &name, uint32_t sector, uint32_t size, bool isDir)
{
    const size_t length = 33 + name.size() + ((name.size() + 1) % 2);
    Bytes rec(length, 0);
    rec[0] = static_cast<uint8_t>(length);
    WriteU32(rec.data() + 2, sector);
    WriteU32(rec.data() + 10, size);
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

// --- Synthetic PS2 RenderWare Builders ---

Bytes MakeRwChunk(uint32_t kind, const Bytes &payload)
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
    Bytes out;
    for (const Bytes &p : parts)
        PutBytes(out, p);
    return out;
}

Bytes MakeUpload(uint32_t across, uint32_t down, const Bytes &payload)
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
    Put32(out, static_cast<uint32_t>(payload.size() / 16));
    Put32(out, 0);
    Put32(out, 0);
    Put32(out, 0);
    PutBytes(out, payload);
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

Bytes MakePalette(uint32_t depth, uint8_t alpha = 128)
{
    const uint32_t count = 1u << depth;
    std::vector<Bytes> colours(count);
    for (uint32_t i = 0; i < count; ++i)
        colours[i] = Bytes{static_cast<uint8_t>(i * 7), static_cast<uint8_t>(255 - i * 3), 64, alpha};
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

Bytes MakePs2Texture(const std::string &name, uint32_t width, uint32_t height, uint32_t depth,
                     const Bytes &rows, const Bytes &palette = {})
{
    Bytes texels;
    if (depth == 32) {
        texels = MakeUpload(width, height, rows);
    } else {
        Bytes blocks = ToBlocks(rows, width, height);
        texels = MakeUpload(width / 2, height / 2, depth == 4 ? JoinNibbles(blocks) : blocks);
    }
    Bytes colours;
    if (!palette.empty())
        colours = MakeUpload(depth == 4 ? 8 : 16, depth == 4 ? 2 : 16, palette);

    Bytes head;
    Put32(head, width);
    Put32(head, height);
    Put32(head, depth);
    Put32(head, Ps2::RASTER_HAS_HEADERS);
    head.insert(head.end(), 32, 0);
    Put32(head, static_cast<uint32_t>(texels.size()));
    Put32(head, static_cast<uint32_t>(colours.size()));
    Put32(head, 0);
    Put32(head, 0);

    Bytes ps2Hdr = {'P', 'S', '2', '\0'};
    Put32(ps2Hdr, 0x1106);

    Bytes namePadded = ToBytes(name);
    namePadded.resize(4 * (name.size() / 4 + 1), 0);
    Bytes maskPadded(4, 0);

    Bytes body = Concat({MakeRwChunk(Ps2::RW_STRUCT, head),
                         MakeRwChunk(Ps2::RW_STRUCT, Concat({texels, colours}))});
    return MakeRwChunk(Ps2::RW_NATIVE_TEXTURE,
                       Concat({MakeRwChunk(Ps2::RW_STRUCT, ps2Hdr),
                               MakeRwChunk(Ps2::RW_STRING, namePadded),
                               MakeRwChunk(Ps2::RW_STRING, maskPadded),
                               MakeRwChunk(Ps2::RW_STRUCT, body),
                               MakeRwChunk(Ps2::RW_EXTENSION, {})}));
}

Bytes MakePs2Dictionary(const std::vector<Bytes> &members)
{
    Bytes head;
    Put16(head, static_cast<uint16_t>(members.size()));
    Put16(head, 6);
    std::vector<Bytes> parts = {MakeRwChunk(Ps2::RW_STRUCT, head)};
    for (const Bytes &m : members)
        parts.push_back(m);
    parts.push_back(MakeRwChunk(Ps2::RW_EXTENSION, {}));
    return MakeRwChunk(Ps2::RW_TEX_DICTIONARY, Concat(parts));
}

Bytes UnpackCmd(uint32_t slot, uint32_t kind, uint32_t count, const Bytes &data)
{
    Bytes out;
    Put32(out, ((0x60u | kind) << 24) | ((count & 0xFFu) << 16) | slot);
    PutBytes(out, data);
    const size_t padded = (data.size() + 3) & ~size_t(3);
    out.insert(out.end(), padded - data.size(), 0);
    return out;
}

Bytes MakeSimplePs2Dff()
{
    Bytes pos;
    const int16_t coords[3][3] = {{0, 0, 0}, {128, 0, 0}, {0, 128, 0}};
    for (int i = 0; i < 3; ++i) {
        Put16(pos, static_cast<uint16_t>(coords[i][0]));
        Put16(pos, static_cast<uint16_t>(coords[i][1]));
        Put16(pos, static_cast<uint16_t>(coords[i][2]));
        Put16(pos, 0);
    }
    Bytes uv;
    for (int i = 0; i < 3; ++i) {
        Put16(uv, static_cast<uint16_t>(i * 1024));
        Put16(uv, static_cast<uint16_t>(i * 1024));
    }
    Bytes batch = UnpackCmd(0, 0xD, 3, pos);
    PutBytes(batch, UnpackCmd(1, 0x5, 3, uv));
    Put32(batch, (0x04u << 24) | 3u);
    const size_t pad = (batch.size() + 15) & ~size_t(15);
    batch.insert(batch.end(), pad - batch.size(), 0);

    Bytes mesh;
    Put32(mesh, (7u << 28) | static_cast<uint32_t>(batch.size() / 16));
    Put32(mesh, 0);
    Put32(mesh, 0);
    Put32(mesh, 0);
    PutBytes(mesh, batch);

    Bytes nativePayload;
    Put32(nativePayload, 4);
    Put32(nativePayload, static_cast<uint32_t>(mesh.size()));
    Put32(nativePayload, 0);
    PutBytes(nativePayload, mesh);

    Bytes meshList;
    Put32(meshList, 1);
    Put32(meshList, 1);
    Put32(meshList, 0);
    Put32(meshList, 0);
    Put32(meshList, 0);

    Bytes matStruct(28, 0);
    WriteU32(matStruct.data() + 4, 0xFFFFFFFFu);
    WriteU32(matStruct.data() + 12, 1);
    Bytes material = MakeRwChunk(Ps2::RW_MATERIAL,
                                 Concat({MakeRwChunk(Ps2::RW_STRUCT, matStruct),
                                         MakeRwChunk(Ps2::RW_EXTENSION, {})}));
    Bytes matListHead;
    Put32(matListHead, 1);

    Bytes geomHead;
    Put32(geomHead, Ps2::GEOM_FLAG_NATIVE | Ps2::GEOM_FLAG_STRIP | Ps2::GEOM_FLAG_POSITIONS |
                        Ps2::GEOM_FLAG_TEXTURED | (1u << 16));
    Put32(geomHead, 1);
    Put32(geomHead, 3);
    Put32(geomHead, 1);
    PutF32(geomHead, 0.0f);
    PutF32(geomHead, 0.0f);
    PutF32(geomHead, 0.0f);
    PutF32(geomHead, 1.0f);
    Put32(geomHead, 0);
    Put32(geomHead, 0);

    Bytes geomExt = MakeRwChunk(Ps2::RW_EXTENSION,
                                Concat({MakeRwChunk(Ps2::RW_MESH_LIST, meshList),
                                        MakeRwChunk(Ps2::RW_NATIVE_DATA, MakeRwChunk(Ps2::RW_STRUCT, nativePayload))}));
    Bytes geom = MakeRwChunk(Ps2::RW_GEOMETRY,
                             Concat({MakeRwChunk(Ps2::RW_STRUCT, geomHead),
                                     MakeRwChunk(Ps2::RW_MATERIAL_LIST,
                                                 Concat({MakeRwChunk(Ps2::RW_STRUCT, matListHead), material})),
                                     geomExt}));

    Bytes r2r;
    Put32(r2r, Ps2::RW_SKY_PIPELINE);
    Put32(r2r, Ps2::SKY_BUILDING_PIPE_0);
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

    return MakeRwChunk(Ps2::RW_CLUMP,
                       Concat({MakeRwChunk(Ps2::RW_STRUCT, clumpHead),
                               MakeRwChunk(Ps2::RW_GEOMETRY_LIST,
                                           Concat({MakeRwChunk(Ps2::RW_STRUCT, geomListHead), geom})),
                               MakeRwChunk(Ps2::RW_ATOMIC,
                                           Concat({MakeRwChunk(Ps2::RW_STRUCT, atomicHead),
                                                   MakeRwChunk(Ps2::RW_EXTENSION,
                                                               MakeRwChunk(Ps2::RW_RIGHT_TO_RENDER, r2r))})),
                               MakeRwChunk(Ps2::RW_EXTENSION, {})}));
}

Bytes BuildImgArchive(const fs::path &tmpDir, const std::vector<std::pair<std::string, Bytes>> &entries)
{
    const fs::path target = tmpDir / "build_tmp.img";
    Ps2::ArchiveWriter writer;
    std::string err;
    CHECK(writer.Open(target.string(), static_cast<uint32_t>(entries.size()), &err));
    for (const auto &kv : entries)
        CHECK(writer.Add(kv.first, kv.second, &err));
    CHECK(writer.Close(&err));
    Bytes out = ReadAllBytes(target);
    std::error_code ec;
    fs::remove(target, ec);
    return out;
}

// --- Synthetic PS2 Audio + ELF Builder ---

uint32_t EncodeMipsI(uint32_t op, uint32_t rs, uint32_t rt, uint32_t imm)
{
    return ((op & 0x3Fu) << 26) | ((rs & 31u) << 21) | ((rt & 31u) << 16) | (imm & 0xFFFFu);
}

std::pair<Bytes, Bytes> MakeSfxBank(size_t soundCount)
{
    Bytes header(Ps2Audio::BANK_HEADER_BYTES, 0);
    WriteU16(header.data(), static_cast<uint16_t>(soundCount));
    Bytes payload;
    payload.reserve(soundCount * Ps2Audio::ADPCM_BLOCK_BYTES);
    for (size_t i = 0; i < soundCount; ++i) {
        uint8_t *p = header.data() + 4 + i * Ps2Audio::BANK_SOUND_ENTRY_BYTES;
        WriteI32(p + 0, static_cast<int32_t>(payload.size()));
        WriteI32(p + 4, -1);
        WriteU16(p + 8, 12000);
        WriteI16(p + 10, 0);
        payload.insert(payload.end(), Ps2Audio::SILENT_ADPCM_BLOCK,
                       Ps2Audio::SILENT_ADPCM_BLOCK + Ps2Audio::ADPCM_BLOCK_BYTES);
    }
    return {header, payload};
}

Bytes MakeMonoTrack(uint32_t blockCount)
{
    const uint32_t payloadBytes = blockCount * Ps2Audio::ADPCM_BLOCK_BYTES;
    Bytes hdr(Ps2Audio::TRACK_HEADER_BYTES, 0);
    WriteI32(hdr.data(), 1000);
    WriteI32(hdr.data() + 4, 1);
    WriteU32(hdr.data() + 8000, payloadBytes);
    WriteU16(hdr.data() + 8004, 24000);
    WriteI16(hdr.data() + 8006, 0);
    WriteI16(hdr.data() + 8064, 1);

    Bytes out = hdr;
    for (uint32_t i = 0; i < blockCount; ++i) {
        out.insert(out.end(), Ps2Audio::SILENT_ADPCM_BLOCK,
                   Ps2Audio::SILENT_ADPCM_BLOCK + Ps2Audio::ADPCM_BLOCK_BYTES);
    }
    return out;
}

void BuildSyntheticElfAndOverlay(Bytes *elfOut, Bytes *overlayOut, uint32_t *minTrackCount)
{
    const std::array<int32_t, Ps2Audio::SCRIPT_BANKS_COUNT> scriptBanks = {
        323, 320, 281, 159, 310, 159, 302, 249, 159, 296, 346, 295, 314, 258, 251,
        159, 159, 317, 324, 298, 306, 334, 321, 322, 285, 279, 325, 292, 344, 345,
    };
    const int32_t scriptNullBank = 159;
    const int32_t scannerBase = 357;

    // Build PS2 speech context rows by removing the five muffled PC context IDs.
    const auto &pcCtx = Ps2Audio::DefaultPcSpeechContextRows();
    const auto &muffled = Ps2Audio::DefaultPcMuffledContextIds();
    std::set<int16_t> muffledSet(muffled.begin(), muffled.end());
    std::vector<Ps2Audio::SpeechContextRow> ps2Ctx;
    int16_t maxPly = 0;
    int16_t maxGfd = 0;
    for (const auto &row : pcCtx) {
        if (muffledSet.count(row[0]))
            continue;
        Ps2Audio::SpeechContextRow r = row;
        int16_t shift = 0;
        for (int16_t rem : muffled) {
            if (rem < row[0])
                ++shift;
        }
        r[0] = static_cast<int16_t>(row[0] - shift);
        if (r[3] > maxPly)
            maxPly = r[3];
        if (r[5] > maxGfd)
            maxGfd = r[5];
        ps2Ctx.push_back(r);
    }
    const uint16_t plyRows = static_cast<uint16_t>(maxPly + 1);
    const uint16_t gfdRows = static_cast<uint16_t>(maxGfd + 1);

    const uint32_t pOffset = 0x100;
    const uint32_t pVaddr = 0x100000;
    Bytes data(0x400, 0);

    auto align16 = [&data]() {
        const size_t rem = data.size() & 15u;
        if (rem)
            data.insert(data.end(), 16u - rem, 0);
    };

    align16();
    const uint32_t sblVa = pVaddr + static_cast<uint32_t>(data.size());
    for (int32_t b : scriptBanks)
        PutI32(data, b);

    align16();
    for (size_t i = 0; i < Ps2Audio::GEN_SPEECH_VOICES; ++i)
        PutI16(data, static_cast<int16_t>(Ps2Audio::GEN_VOICE_BANK_START + i));
    align16();
    data.insert(data.end(), Ps2Audio::GEN_SPEECH_ROWS * Ps2Audio::GEN_SPEECH_VOICES * 2, 255);

    align16();
    for (size_t i = 0; i < Ps2Audio::PLY_SPEECH_VOICES; ++i)
        PutI16(data, static_cast<int16_t>(Ps2Audio::PLY_VOICE_BANK_START + i));
    align16();
    for (size_t i = 0; i < static_cast<size_t>(plyRows) * Ps2Audio::PLY_SPEECH_VOICES * 2; ++i)
        PutI16(data, -1);

    align16();
    for (size_t i = 0; i < Ps2Audio::GFD_SPEECH_VOICES; ++i)
        PutI16(data, static_cast<int16_t>(Ps2Audio::GFD_VOICE_BANK_START + i));
    align16();
    for (size_t i = 0; i < static_cast<size_t>(gfdRows) * Ps2Audio::GFD_SPEECH_VOICES * 2; ++i)
        PutI16(data, -1);

    align16();
    for (const auto &row : ps2Ctx) {
        for (int16_t v : row)
            PutI16(data, v);
    }
    const int16_t sentinel[8] = {-1, -1, -1, -1, -1, -1, -1, 0};
    for (int16_t v : sentinel)
        PutI16(data, v);

    // Emit the full cutscene name table into the overlay with a two-track swap to test permutation.
    align16();
    Bytes overlay(0x80, 0);
    uint32_t maxTid = 0;
    const auto &pcCuts = Ps2Audio::DefaultPcCutsceneMap();
    for (const auto &kv : pcCuts) {
        uint32_t tid = kv.second;
        if (kv.first == "truth_1")
            tid = pcCuts.at("truth_2");
        else if (kv.first == "truth_2")
            tid = pcCuts.at("truth_1");
        if (tid > maxTid)
            maxTid = tid;
        const uint32_t strVa = pVaddr + static_cast<uint32_t>(data.size());
        const std::string upper = UpperAscii(kv.first);
        data.insert(data.end(), upper.begin(), upper.end());
        data.push_back(0);
        Put32(overlay, strVa);
        Put32(overlay, tid);
    }
    Put32(overlay, 0);
    Put32(overlay, 0);

    const uint32_t foldedVa = static_cast<uint32_t>(sblVa - 1800u * 4u);
    const uint32_t lo = foldedVa & 0xFFFFu;
    const uint32_t hi = ((foldedVa + 0x8000u) >> 16) & 0xFFFFu;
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

    Bytes elf(pOffset, 0);
    elf[0] = 0x7F;
    elf[1] = 'E';
    elf[2] = 'L';
    elf[3] = 'F';
    elf[4] = 1;
    elf[5] = 1;
    elf[6] = 1;
    WriteU16(elf.data() + 16, 2);
    WriteU16(elf.data() + 18, 8);
    WriteU32(elf.data() + 20, 1);
    WriteU32(elf.data() + 24, pVaddr);
    WriteU32(elf.data() + 28, 52);
    WriteU16(elf.data() + 40, 52);
    WriteU16(elf.data() + 42, 32);
    WriteU16(elf.data() + 44, 1);
    WriteU16(elf.data() + 46, 40);

    WriteU32(elf.data() + 52, 1);
    WriteU32(elf.data() + 56, pOffset);
    WriteU32(elf.data() + 60, pVaddr);
    WriteU32(elf.data() + 64, pVaddr);
    WriteU32(elf.data() + 68, static_cast<uint32_t>(data.size()));
    WriteU32(elf.data() + 72, static_cast<uint32_t>(data.size()));
    WriteU32(elf.data() + 76, 7);
    WriteU32(elf.data() + 80, 16);
    elf.insert(elf.end(), data.begin(), data.end());

    *elfOut = std::move(elf);
    *overlayOut = std::move(overlay);
    *minTrackCount = maxTid + 1;
}

Bytes BuildSyntheticGxt()
{
    Ps2::GxtArchive archive;
    archive.header = {4, 0, 8, 0};
    Ps2::GxtTable mainTable;
    mainTable.name = "MAIN";
    Bytes encoded;
    std::string err;
    CHECK(Ps2::EncodeGxtText("Press ~x~ to sprint and ~o~ to attack.", &encoded, &err));
    mainTable.entries[Ps2::GxtHash("TESTKEY")] = encoded;
    archive.tables.push_back(std::move(mainTable));

    Bytes raw;
    CHECK(Ps2::WriteGxt(archive, &raw, &err));
    return raw;
}

// Assemble a complete synthetic PlayStation 2 disc image with valid assets for every stage.
Bytes BuildSyntheticFullPs2Iso(const fs::path &tmpDir, const std::string &bootFile = "SLUS_209.46",
                               const std::string &version = "3.00", const std::string &vmode = "NTSC")
{
    std::map<std::string, Bytes> files;
    std::string cnf = "BOOT2 = cdrom0:\\" + bootFile + ";1\r\n";
    if (!version.empty())
        cnf += "VER = " + version + "\r\n";
    if (!vmode.empty())
        cnf += "VMODE = " + vmode + "\r\n";
    files["SYSTEM.CNF"] = ToBytes(cnf);

    Bytes elf;
    Bytes overlay;
    uint32_t minTracks = 0;
    BuildSyntheticElfAndOverlay(&elf, &overlay, &minTracks);
    files[UpperAscii(bootFile)] = elf;
    files["CUTSCENE.NM"] = overlay;

    // Seed all required direct-copy files with valid stub content.
    for (const std::string &req : Ps2::RequiredDiscFiles())
        files[req] = ToBytes("# synthetic data\r\n");
    files["DATA/GTA.DAT"] = ToBytes("IMG MODELS\\GTA3.IMG\r\nIMG MODELS\\GTA_INT.IMG\r\n");
    files["STREAM.INI"] = ToBytes("memory 13500\r\n");

    const Bytes pal4 = MakePalette(4, 128);
    const Bytes pal8 = MakePalette(8, 128);
    const Bytes pal8Alpha = MakePalette(8, 96);

    const Bytes sampleTxd = MakePs2Dictionary({
        MakePs2Texture("walltex", 16, 16, 8, Bytes(256, 3), pal8),
    });
    const Bytes gras07Txd = MakePs2Dictionary({
        MakePs2Texture("gras07Si", 16, 16, 8, Bytes(256, 2), pal8Alpha),
    });
    const Bytes sampleDff = MakeSimplePs2Dff();

    files["MODELS/GTA3.IMG"] = BuildImgArchive(tmpDir, {
        {"building.dff", sampleDff},
        {"building.txd", sampleTxd},
        {"gta_procflowers.txd", gras07Txd},
    });
    files["MODELS/GTA_INT.IMG"] = BuildImgArchive(tmpDir, {
        {"interior.dff", sampleDff},
        {"interior.txd", sampleTxd},
    });
    files["MODELS/CUTSCENE.IMG"] = BuildImgArchive(tmpDir, {
        {"cs_prop.dff", sampleDff},
        {"cs_prop.txd", sampleTxd},
    });
    files["MODELS/PLAYER.IMG"] = BuildImgArchive(tmpDir, {
        {"shirt.txd", sampleTxd},
        {"plain.dff", ToBytes("plain-cloth-dff")},
    });

    // Build all required loose TXDs including PARTICLE grass strips and PS2BTNS arrows.
    Bytes strip0(16 * 64, 5);
    Bytes strip1(16 * 64, 7);
    files["MODELS/PARTICLE.TXD"] = MakePs2Dictionary({
        MakePs2Texture("cloud1", 16, 16, 8, Bytes(256, 1), pal8Alpha),
        MakePs2Texture("txgrassbig0", 16, 64, 8, strip0, pal8Alpha),
        MakePs2Texture("txgrassbig1", 16, 64, 8, strip1, pal8Alpha),
    });
    files["MODELS/FONTS.TXD"] = MakePs2Dictionary({
        MakePs2Texture("font1", 16, 16, 4, Bytes(256, 1), pal4),
    });
    files["MODELS/HUD.TXD"] = MakePs2Dictionary({
        MakePs2Texture("radardisc", 16, 16, 4, Bytes(256, 1), pal4),
    });
    files["MODELS/FRONTEN1.TXD"] = MakePs2Dictionary({
        MakePs2Texture("arrow", 16, 16, 4, Bytes(256, 1), pal4),
    });
    files["MODELS/FRONTEN2.TXD"] = MakePs2Dictionary({
        MakePs2Texture("back2", 16, 16, 4, Bytes(256, 1), pal4),
    });
    files["MODELS/GENERIC/VEHICLE.TXD"] = MakePs2Dictionary({
        MakePs2Texture("plateback1", 16, 16, 8, Bytes(256, 1), pal8),
    });
    files["MODELS/EFFECTS.TXD"] = MakePs2Dictionary({
        MakePs2Texture("smoke5", 16, 16, 4, Bytes(256, 1), pal4),
    });
    files["MODELS/PS2BTNS.TXD"] = MakePs2Dictionary({
        MakePs2Texture("up", 16, 16, 4, Bytes(256, 1), pal4),
        MakePs2Texture("down", 16, 16, 4, Bytes(256, 1), pal4),
        MakePs2Texture("left", 16, 16, 4, Bytes(256, 1), pal4),
        MakePs2Texture("right", 16, 16, 4, Bytes(256, 1), pal4),
    });
    files["MODELS/TXD/LOADSCS.TXD"] = MakePs2Dictionary({
        MakePs2Texture("loadsc0", 16, 16, 8, Bytes(256, 1), pal8),
    });

    files["TEXT/AMERICAN.GXT"] = BuildSyntheticGxt();

    // Build all 9 SFX packs, 1 stream pack, and all 6 audio config files.
    const std::vector<std::string> sfxNames = {
        "FEET", "GENRL", "PAIN_A", "SCRIPT", "SPC_EA", "SPC_FA", "SPC_GA", "SPC_NA", "SPC_PA",
    };
    std::map<std::string, Bytes> sfxBytes;
    std::vector<Ps2Audio::LookupEntry> bankEntries;
    for (uint32_t bid = 0; bid < 710; ++bid) {
        uint8_t pidx = 0;
        size_t ns = 1;
        if (bid < 7) {
            pidx = 0;
        } else if (bid < 144) {
            pidx = 1;
            ns = (bid == 59) ? 26 : (bid == 74) ? 12 : (bid == 143) ? 85 : 1;
        } else if (bid < 147) {
            pidx = 2;
        } else if (bid < 365) {
            pidx = 3;
            ns = (bid >= 357 && bid < 363) ? Ps2Audio::SCANNER_BANK_SOUND_COUNTS[bid - 357] : 1;
        } else if (bid < 411) {
            pidx = 4;
        } else if (bid < 429) {
            pidx = 5;
            ns = 10;
        } else if (bid < 638) {
            pidx = 6;
            ns = 10;
        } else if (bid < 690) {
            pidx = 7;
        } else {
            pidx = 8;
            ns = 10;
        }
        Bytes &buf = sfxBytes[sfxNames[pidx]];
        const uint32_t off = static_cast<uint32_t>(buf.size());
        auto [hdr, pay] = MakeSfxBank(ns);
        buf.insert(buf.end(), hdr.begin(), hdr.end());
        buf.insert(buf.end(), pay.begin(), pay.end());
        bankEntries.push_back({pidx, off, static_cast<uint32_t>(pay.size())});
    }

    Bytes bankSlot;
    Put16(bankSlot, 46);
    uint32_t sram = 20496;
    for (int i = 0; i < 46; ++i) {
        Bytes slot(Ps2Audio::BANK_SLOT_BYTES, 0);
        WriteU32(slot.data() + 0, sram);
        WriteU32(slot.data() + 4, 2048);
        WriteI16(slot.data() + 16, -1);
        PutBytes(bankSlot, slot);
        sram += 2048;
    }

    Bytes eventVol(45403, 0x22);

    const std::vector<std::string> strmNames = {"CUTSCENE"};
    const Bytes oneTrack = MakeMonoTrack(2);
    const uint32_t oneTrackPayload = static_cast<uint32_t>(oneTrack.size() - Ps2Audio::TRACK_HEADER_BYTES);
    Bytes allTracks;
    allTracks.reserve(oneTrack.size() * minTracks);
    std::vector<Ps2Audio::LookupEntry> trakEntries;
    trakEntries.reserve(minTracks);
    for (uint32_t t = 0; t < minTracks; ++t) {
        trakEntries.push_back({0, static_cast<uint32_t>(allTracks.size()), oneTrackPayload});
        allTracks.insert(allTracks.end(), oneTrack.begin(), oneTrack.end());
    }

    std::string err;
    Bytes pakFilesDat;
    Bytes strmPaksDat;
    CHECK(Ps2Audio::SerializePakFilesDat(sfxNames, &pakFilesDat, &err));
    CHECK(Ps2Audio::SerializeStrmPaksDat(strmNames, &strmPaksDat, &err));

    files["AUDIO/CONFIG/PAKFILES.DAT"] = pakFilesDat;
    files["AUDIO/CONFIG/STRMPAKS.DAT"] = strmPaksDat;
    files["AUDIO/CONFIG/BANKLKUP.DAT"] = Ps2Audio::SerializeLookupTable(bankEntries);
    files["AUDIO/CONFIG/BANKSLOT.DAT"] = bankSlot;
    files["AUDIO/CONFIG/TRAKLKUP.DAT"] = Ps2Audio::SerializeLookupTable(trakEntries);
    files["AUDIO/CONFIG/EVENTVOL.DAT"] = eventVol;
    files["AUDIO/STREAMS/CUTSCENE.PAK"] = allTracks;
    for (const auto &kv : sfxBytes)
        files["AUDIO/SFX/" + kv.first + "01.PAK"] = kv.second;

    return BuildIso(files);
}

std::string QuoteArg(const std::string &arg)
{
    std::string out = "\"";
    for (char c : arg) {
        if (c == '"')
            out += "\\\"";
        else
            out.push_back(c);
    }
    out += "\"";
    return out;
}

int RunCli(const std::string &binPath, const std::vector<std::string> &args, const fs::path &logDir,
           const std::string &tag, std::string *stdoutText, std::string *stderrText)
{
    const fs::path outPath = logDir / (tag + ".stdout");
    const fs::path errPath = logDir / (tag + ".stderr");
    std::string cmd = QuoteArg(binPath);
    for (const std::string &a : args)
        cmd += " " + QuoteArg(a);
    cmd += " >" + QuoteArg(outPath.string()) + " 2>" + QuoteArg(errPath.string());
    int rc = std::system(cmd.c_str());
    if (stdoutText)
        *stdoutText = ReadAllText(outPath);
    if (stderrText)
        *stderrText = ReadAllText(errPath);
    return rc;
}

void TestFullPipelineAndTexCache(const fs::path &workDir, const fs::path &validIsoPath)
{
    const fs::path outDir = workDir / "full-out";
    Ps2::PipelineOptions opts;
    opts.isoPath = validIsoPath.string();
    opts.outputDirectory = outDir.string();
    opts.jobs = 2;
    opts.encoder = TexCache::ENCODER_FAST_WORST;

    std::set<Ps2::PipelineStage> seenStages;
    opts.onProgress = [&seenStages](const Ps2::PipelineProgress &p) { seenStages.insert(p.stage); };

    Ps2::PipelineSummary summary;
    std::string err;
    CHECK(Ps2::ConvertIsoToFolder(opts, &summary, &err));
    if (!err.empty())
        std::fprintf(stderr, "unexpected pipeline error: %s\n", err.c_str());

    CHECK(!summary.cancelled);
    CHECK(summary.disc.serial == "SLUS-20946");
    CHECK(summary.disc.version == "3.00");
    CHECK(summary.disc.verified);
    CHECK(summary.disc.warning.empty());
    CHECK(summary.directFilesCopied > 0);
    CHECK(summary.archives.size() == 4);
    CHECK(summary.looseDictionaries >= 10);
    CHECK(summary.texts.size() == 1);
    CHECK(summary.texts[0].leftoverPs2Tokens.empty());
    CHECK(summary.audio.configSizes.size() == 7);
    CHECK(summary.audio.sfxSizes.size() == 9);
    CHECK(summary.audio.streamSizes.size() == 1);
    CHECK(summary.auditRequiredTotal == Ps2::RequiredGameFiles().size());
    CHECK(summary.auditRows.size() == Ps2::RequiredGameFiles().size());
    CHECK(summary.texCacheBuilt);
    CHECK(summary.texCache.dictionaries > 0);
    CHECK(summary.texCache.textures > 0);

    CHECK(seenStages.count(Ps2::PipelineStage::Validating) == 1);
    CHECK(seenStages.count(Ps2::PipelineStage::CopyingFiles) == 1);
    CHECK(seenStages.count(Ps2::PipelineStage::ConvertingArchives) == 1);
    CHECK(seenStages.count(Ps2::PipelineStage::ConvertingLooseTextures) == 1);
    CHECK(seenStages.count(Ps2::PipelineStage::ConvertingTexts) == 1);
    CHECK(seenStages.count(Ps2::PipelineStage::ConvertingAudio) == 1);
    CHECK(seenStages.count(Ps2::PipelineStage::Auditing) == 1);
    CHECK(seenStages.count(Ps2::PipelineStage::GeneratingTexCache) == 1);

    // Check expected converted outputs exist on disk.
    CHECK(fs::is_regular_file(outDir / "stream.ini"));
    CHECK(fs::is_regular_file(outDir / "models" / "gta3.img"));
    CHECK(fs::is_regular_file(outDir / "models" / "player.img"));
    CHECK(fs::is_regular_file(outDir / "models" / "grass" / "plant1.txd"));
    CHECK(fs::is_regular_file(outDir / "models" / "fronten_pc.txd"));
    CHECK(fs::is_regular_file(outDir / "models" / "effectsPC.txd"));
    CHECK(fs::is_regular_file(outDir / "models" / "pcbtns.txd"));
    CHECK(fs::is_regular_file(outDir / "models" / "txd" / "LOADSCS.txd"));
    CHECK(fs::is_regular_file(outDir / "text" / "american.gxt"));
    CHECK(fs::is_regular_file(outDir / "audio" / "CONFIG" / "PS2AUDIO.DAT"));
    CHECK(fs::is_regular_file(outDir / "texcache" / "textures.cache"));

    // Verify generated textures.cache against the converted PS2 folder.
    CHECK(TexCacheHost::Verify(outDir.string(), (outDir / "texcache" / "textures.cache").string(), 2,
                               nullptr) == 0);

    // Refusing non-empty output directory preserves existing files.
    Ps2::PipelineSummary refuseSummary;
    std::string refuseErr;
    CHECK(!Ps2::ConvertIsoToFolder(opts, &refuseSummary, &refuseErr));
    CHECK(refuseErr.find("not empty") != std::string::npos);

    // Pre-cancelled conversion exits cleanly without producing outputs.
    std::atomic<bool> cancelFlag{true};
    Ps2::PipelineOptions cancelOpts = opts;
    cancelOpts.outputDirectory = (workDir / "cancelled-out").string();
    cancelOpts.cancel = &cancelFlag;
    Ps2::PipelineSummary cancelSummary;
    std::string cancelErr;
    CHECK(!Ps2::ConvertIsoToFolder(cancelOpts, &cancelSummary, &cancelErr));
    CHECK(cancelSummary.cancelled);
    CHECK(!fs::exists(workDir / "cancelled-out"));
}

void TestUnverifiedSerialWarning(const fs::path &workDir)
{
    const fs::path isoPath = workDir / "unverified.iso";
    CHECK(WriteAllBytes(isoPath, BuildSyntheticFullPs2Iso(workDir, "SLUS_209.46", "1.03", "NTSC")));

    Ps2::PipelineOptions opts;
    opts.isoPath = isoPath.string();
    opts.outputDirectory = (workDir / "unverified-out").string();
    opts.jobs = 2;
    opts.skipTexCache = true;

    std::string warningMsg;
    opts.onWarning = [&warningMsg](const std::string &w) { warningMsg = w; };

    Ps2::PipelineSummary summary;
    std::string err;
    CHECK(Ps2::ConvertIsoToFolder(opts, &summary, &err));
    CHECK(!summary.disc.verified);
    CHECK(!warningMsg.empty());
    CHECK(warningMsg.find("1.03") != std::string::npos);
    CHECK(!summary.texCacheBuilt);
    CHECK(!fs::exists(workDir / "unverified-out" / "texcache"));
}

void TestRefuseInvalidIsos(const fs::path &workDir, const Bytes &validIsoBytes)
{
    // 1. Foreign PlayStation 2 game serial.
    std::map<std::string, Bytes> foreignFiles;
    foreignFiles["SYSTEM.CNF"] = ToBytes("BOOT2 = cdrom0:\\SLUS_999.99;1\r\nVER = 1.00\r\n");
    foreignFiles["SLUS_999.99"] = ToBytes("ELF");
    const fs::path foreignIso = workDir / "foreign.iso";
    CHECK(WriteAllBytes(foreignIso, BuildIso(foreignFiles)));

    // 2. Non-PS2 ISO lacking SYSTEM.CNF.
    std::map<std::string, Bytes> dataDiscFiles;
    dataDiscFiles["README.TXT"] = ToBytes("hello");
    const fs::path nonPs2Iso = workDir / "non_ps2.iso";
    CHECK(WriteAllBytes(nonPs2Iso, BuildIso(dataDiscFiles)));

    // 3. Truncated valid ISO.
    Bytes truncated(validIsoBytes.begin(), validIsoBytes.begin() + validIsoBytes.size() / 2);
    const fs::path truncIso = workDir / "truncated.iso";
    CHECK(WriteAllBytes(truncIso, truncated));

    // 4. Random non-ISO file with .iso extension.
    const fs::path junkIso = workDir / "junk.iso";
    CHECK(WriteAllBytes(junkIso, ToBytes("not an iso image at all")));

    CHECK(Ps2::IsIsoInputPath(foreignIso.string()));
    CHECK(Ps2::IsIsoInputPath(nonPs2Iso.string()));
    CHECK(Ps2::IsIsoInputPath(truncIso.string()));
    CHECK(Ps2::IsIsoInputPath(junkIso.string()));
    CHECK(!Ps2::IsIsoInputPath(workDir.string()));

    const std::pair<fs::path, const char *> cases[] = {
        {foreignIso, "not a GTA San Andreas PS2 disc image"},
        {nonPs2Iso, "missing SYSTEM.CNF"},
        {truncIso, "truncated"},
        {junkIso, "not an ISO 9660 image"},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        const fs::path outDir = workDir / ("bad-out-" + std::to_string(i));
        Ps2::PipelineOptions opts;
        opts.isoPath = cases[i].first.string();
        opts.outputDirectory = outDir.string();
        opts.skipTexCache = true;
        Ps2::PipelineSummary summary;
        std::string err;
        CHECK(!Ps2::ConvertIsoToFolder(opts, &summary, &err));
        CHECK(err.find(cases[i].second) != std::string::npos);
        CHECK(!fs::exists(outDir));
    }
}

void TestCliSmoke(const std::string &cliBin, const fs::path &workDir, const fs::path &validIsoPath)
{
    const fs::path logs = workDir / "cli-logs";
    std::error_code ec;
    fs::create_directories(logs, ec);

    // --help prints new flags and exits 0.
    {
        std::string out, err;
        int rc = RunCli(cliBin, {"--help"}, logs, "help", &out, &err);
        CHECK(rc == 0);
        CHECK(out.find("--no-texcache") != std::string::npos);
        CHECK(out.find("--patches") != std::string::npos);
        CHECK(out.find("--prepare-sd") != std::string::npos);
    }

    // Refuse foreign and truncated ISOs cleanly via CLI.
    {
        const fs::path outDir = workDir / "cli-foreign-out";
        std::string out, err;
        int rc = RunCli(cliBin, {"--no-progress", "--no-texcache", (workDir / "foreign.iso").string(),
                                 outDir.string()},
                        logs, "foreign", &out, &err);
        CHECK(rc != 0);
        CHECK(err.find("not a GTA San Andreas PS2 disc image") != std::string::npos);
        CHECK(!fs::exists(outDir));
    }
    {
        const fs::path outDir = workDir / "cli-trunc-out";
        std::string out, err;
        int rc = RunCli(cliBin, {"--no-progress", "--no-texcache", (workDir / "truncated.iso").string(),
                                 outDir.string()},
                        logs, "truncated", &out, &err);
        CHECK(rc != 0);
        CHECK(err.find("truncated") != std::string::npos);
        CHECK(!fs::exists(outDir));
    }

    // End-to-end CLI conversion of synthetic PS2 ISO with textures.cache + --verify.
    {
        const fs::path outDir = workDir / "cli-ps2-full";
        std::string out, err;
        int rc = RunCli(cliBin,
                        {"--no-progress", "-j", "2", "--encoder=fast-worst", validIsoPath.string(),
                         outDir.string()},
                        logs, "ps2-full", &out, &err);
        CHECK(rc == 0);
        CHECK(out.find("SD:/3ds/gtasa-ps2/") != std::string::npos ||
              out.find("gtasa-ps2") != std::string::npos);
        CHECK(fs::is_regular_file(outDir / "texcache" / "textures.cache"));

        std::string vOut, vErr;
        int vRc = RunCli(cliBin,
                         {"--verify", "--no-progress", "-j", "2", outDir.string(),
                          (outDir / "texcache" / "textures.cache").string()},
                         logs, "ps2-verify", &vOut, &vErr);
        CHECK(vRc == 0);
    }

    // Quick 1-arg PS2 ISO mode writes sibling gtasa-ps2 folder.
    {
        const fs::path quickDir = workDir / "cli-quick";
        const fs::path quickIso = quickDir / "game.iso";
        fs::create_directories(quickDir, ec);
        fs::copy_file(validIsoPath, quickIso, ec);
        std::string out, err;
        int rc = RunCli(cliBin, {"--no-progress", "--no-texcache", "-j", "2", quickIso.string()}, logs,
                        "ps2-quick", &out, &err);
        CHECK(rc == 0);
        CHECK(fs::is_directory(quickDir / "gtasa-ps2"));
        CHECK(fs::is_regular_file(quickDir / "gtasa-ps2" / "models" / "gta3.img"));
    }

    // Un-downgraded PC data-only directory without patches prints actionable --patches message.
    {
        const fs::path unpatchedDir = workDir / "cli-unpatched-pc";
        const fs::path unpatchedOut = workDir / "cli-unpatched-out";
        const PcDowngrade::Manifest manifest = PcDowngrade::DefaultManifest();
        for (const PcDowngrade::PatchFile &pf : manifest.patchFiles)
            CHECK(WriteAllBytes(unpatchedDir / fs::path(pf.path), ToBytes("unpatched-steam-data")));

        const std::string cachedZip = PcDowngrade::DefaultCachePath();
        const bool hasCachedZip = !cachedZip.empty() && fs::is_regular_file(fs::path(cachedZip), ec);
        if (!hasCachedZip) {
            std::string out, err;
            int rc = RunCli(cliBin, {"--no-progress", unpatchedDir.string(), unpatchedOut.string()}, logs,
                            "pc-missing-patches", &out, &err);
            CHECK(rc != 0);
            CHECK(err.find("--patches") != std::string::npos);
            CHECK(err.find(PcDowngrade::DEFAULT_PATCHES_FILE) != std::string::npos);
            CHECK(!fs::exists(unpatchedOut));
        }

        CHECK(TexCacheUi::DefaultPs2Output("/tmp/ps2/game.iso") == "/tmp/ps2/gtasa-ps2");
        CHECK(TexCacheUi::DefaultPs2Output("game.iso") == "./gtasa-ps2");
        CHECK(TexCacheUi::DefaultPcSdOutput("/tmp/gtasa-steam") == "/tmp/gtasa-steam-3ds");
    }

    // Reject incompatible CLI options cleanly with usage exit code 2.
    {
        auto exitCode = [](int status) -> int {
#ifdef _WIN32
            return status;
#else
            return (status >= 0) ? ((status >> 8) & 0xFF) : -1;
#endif
        };
        const fs::path dummyOut = workDir / "cli-usage-out";
        std::string out, err;
        int rc = RunCli(cliBin, {"--only", "models/gta3.img", validIsoPath.string(), dummyOut.string()}, logs,
                        "iso-only", &out, &err);
        CHECK(exitCode(rc) == 2);
        CHECK(err.find("--only") != std::string::npos);

        rc = RunCli(cliBin, {"--rebuild", validIsoPath.string(), dummyOut.string()}, logs, "iso-rebuild", &out,
                    &err);
        CHECK(exitCode(rc) == 2);
        CHECK(err.find("--rebuild") != std::string::npos);

        const fs::path pcStub = workDir / "cli-pc-stub";
        fs::create_directories(pcStub / "models", ec);
        CHECK(WriteAllBytes(pcStub / "models" / "gta3.img", ToBytes("stub")));
        rc = RunCli(cliBin, {"--prepare-sd", "--only", "models/gta3.img", pcStub.string(), dummyOut.string()},
                    logs, "prepsd-only", &out, &err);
        CHECK(exitCode(rc) == 2);
        CHECK(err.find("--only") != std::string::npos);

        rc = RunCli(cliBin, {"--patches", "patches.zip", pcStub.string(), dummyOut.string()}, logs,
                    "pc10-patches", &out, &err);
        CHECK(exitCode(rc) == 2);
        CHECK(err.find("--patches") != std::string::npos);

        // Empty space-separated values and incompatible option combinations return exit code 2.
        rc = RunCli(cliBin, {"--patches", "", pcStub.string(), dummyOut.string()}, logs, "empty-patches", &out, &err);
        CHECK(exitCode(rc) == 2);

        rc = RunCli(cliBin, {"--only", "", pcStub.string(), dummyOut.string()}, logs, "empty-only", &out, &err);
        CHECK(exitCode(rc) == 2);

        rc = RunCli(cliBin, {"--interactive", "--only", "models/gta3.img"}, logs, "interactive-only", &out, &err);
        CHECK(exitCode(rc) == 2);

        rc = RunCli(cliBin, {"--interactive", "--prepare-sd"}, logs, "interactive-prepsd", &out, &err);
        CHECK(exitCode(rc) == 2);

        rc = RunCli(cliBin, {"--verify", "--verbose", pcStub.string(), (dummyOut / "textures.cache").string()}, logs,
                    "verify-verbose", &out, &err);
        CHECK(exitCode(rc) == 2);

        rc = RunCli(cliBin, {"--plan", "--no-progress", pcStub.string(), dummyOut.string()}, logs, "plan-noprogress",
                    &out, &err);
        CHECK(exitCode(rc) == 2);

        rc = RunCli(cliBin, {"--plan", "--verbose", pcStub.string(), dummyOut.string()}, logs, "plan-verbose", &out,
                    &err);
        CHECK(exitCode(rc) == 2);

        rc = RunCli(cliBin,
                    {"--dump", "--verbose", pcStub.string(), dummyOut.string(), "models/gta3.img", "a.txd",
                     dummyOut.string()},
                    logs, "dump-verbose", &out, &err);
        CHECK(exitCode(rc) == 2);

        rc = RunCli(cliBin,
                    {"--dump", "--no-progress", pcStub.string(), dummyOut.string(), "models/gta3.img", "a.txd",
                     dummyOut.string()},
                    logs, "dump-noprogress", &out, &err);
        CHECK(exitCode(rc) == 2);

        // Trailing textures.cache output path is rejected on --prepare-sd.
        rc = RunCli(cliBin, {"--prepare-sd", pcStub.string(), (dummyOut / "textures.cache").string()}, logs,
                    "prepsd-cachefile", &out, &err);
        CHECK(exitCode(rc) == 2);
    }
}

void TestRealDiscFixedHashes(const fs::path &workDir)
{
    // Optional real-disc hash check holding no game data, enabled via environment paths.
    struct DiscFixture {
        const char *envVar;
        const char *serial;
        const char *name;
        size_t fileCount;
        const char *treeSha256;
    };
    const DiscFixture fixtures[] = {
        {"GTASA_TEST_PS2_USA_ISO", "SLUS-20946", "usa-real", 273,
         "9d33bff720714cebe17fe6c440b774cd32b71d96557b2e6623464633500bad6b"},
        {"GTASA_TEST_PS2_PAL_ISO", "SLES-52541", "pal-real", 277,
         "704cef5e231a2bee889a20657dd32cb7c60d01aad58b4aa4885f0f0369df5885"},
    };
    for (size_t i = 0; i < sizeof(fixtures) / sizeof(fixtures[0]); ++i) {
        const char *isoEnv = std::getenv(fixtures[i].envVar);
        if (!isoEnv || isoEnv[0] == '\0')
            continue;
        const fs::path outDir = workDir / fixtures[i].name;
        Ps2::PipelineOptions opts;
        opts.isoPath = isoEnv;
        opts.outputDirectory = outDir.string();
        opts.skipTexCache = true;

        Ps2::PipelineSummary summary;
        std::string err;
        CHECK(Ps2::ConvertIsoToFolder(opts, &summary, &err));
        CHECK(summary.disc.serial == fixtures[i].serial);
        CHECK(summary.disc.verified);

        std::vector<std::string> entries;
        std::error_code ec;
        for (fs::recursive_directory_iterator it(outDir, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code fileEc;
            if (!it->is_regular_file(fileEc) || fileEc)
                continue;
            std::error_code relEc;
            const std::string rel = fs::relative(it->path(), outDir, relEc).generic_string();
            CHECK(!relEc);
            std::string fileSha;
            std::string hashErr;
            CHECK(PcDowngrade::HashFile(it->path().string(), true, nullptr, &fileSha, &hashErr));
            entries.push_back(rel + ":" + fileSha);
        }
        CHECK(!ec);
        std::sort(entries.begin(), entries.end());
        CHECK(entries.size() == fixtures[i].fileCount);

        std::string joined;
        for (size_t j = 0; j < entries.size(); ++j) {
            if (j > 0)
                joined.push_back('\n');
            joined += entries[j];
        }
        const std::string gotTree = PcDowngrade::Sha256Hex(joined);
        if (gotTree != fixtures[i].treeSha256) {
            std::fprintf(stderr, "Real disc hash mismatch (%s): got=%s want=%s\n", fixtures[i].serial,
                         gotTree.c_str(), fixtures[i].treeSha256);
        }
        CHECK(gotTree == fixtures[i].treeSha256);
        fs::remove_all(outDir, ec);
    }
}

}  // namespace

int main(int argc, char **argv)
{
    TempDir work("main");
    const Bytes validIso = BuildSyntheticFullPs2Iso(work.Path());
    const fs::path validIsoPath = work.Path() / "valid_usa.iso";
    CHECK(WriteAllBytes(validIsoPath, validIso));

    TestFullPipelineAndTexCache(work.Path(), validIsoPath);
    TestUnverifiedSerialWarning(work.Path());
    TestRefuseInvalidIsos(work.Path(), validIso);

    if (argc >= 2 && argv[1][0] != '\0')
        TestCliSmoke(argv[1], work.Path(), validIsoPath);

    TestRealDiscFixedHashes(work.Path());

    if (gFailures > 0) {
        std::fprintf(stderr, "ps2_pipeline_test: %d check(s) failed\n", gFailures);
        return 1;
    }
    std::printf("ps2_pipeline_test: all checks passed\n");
    return 0;
}
