#include "ps2_loose.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>

namespace Ps2 {

namespace {

static constexpr uint32_t kRwStruct = 0x01u;
static constexpr uint32_t kRwExtension = 0x03u;
static constexpr uint32_t kRwNativeTexture = 0x15u;
static constexpr uint32_t kRwDictionary = 0x16u;

static constexpr uint32_t kPlatformD3d9 = 9u;
static constexpr uint16_t kDeviceD3d9 = 2u;

static constexpr uint32_t kRasterHasHeaders = 0x20000u;
static constexpr uint32_t kRasterMipmap = 0x8000u;
static constexpr uint32_t kRasterPalette8 = 0x2000u;
static constexpr uint32_t kRasterPalette4 = 0x4000u;
static constexpr uint32_t kRasterPixelFormatMask = 0x0F00u;
static constexpr uint32_t kRasterDefault = 0x0000u;
static constexpr uint32_t kRaster1555 = 0x0100u;
static constexpr uint32_t kRaster8888 = 0x0500u;
static constexpr uint32_t kRaster888 = 0x0600u;
static constexpr uint32_t kD3dA8R8G8B8 = 21u;
static constexpr uint32_t kD3dX8R8G8B8 = 22u;
static constexpr uint8_t kRasterTypeTexture = 4u;
static constexpr uint8_t kFlagAlpha = 1u;

static constexpr size_t kUploadHeader = 80;
static constexpr uint64_t kRegisterTransferSize = 0x52u;
static constexpr uint32_t kOpaqueAlpha = 128u;
static constexpr uint32_t kGrassSlices = 4u;
static constexpr unsigned kMaxChunkDepth = 64u;
static constexpr uint32_t kMaxTextureDim = 0xFFFFu;
static constexpr uint64_t kMaxSwizzlePixels = 16u * 1024u * 1024u;
static constexpr size_t kMaxMipLevels = 255u;

const char kLoadsCsDisc[] = "MODELS/TXD/LOADSCS.TXD";
const char kLoadsUkDisc[] = "MODELS/TXD/LOADSUK.TXD";
const char kLoadsCsOutput[] = "models/txd/LOADSCS.txd";
const char kGrassOutput[] = "models/grass/plant1.txd";
const char kFrontendPcOutput[] = "models/fronten_pc.txd";
const char kGrassGroundName[] = "gras07Si";

const char *const kGrassGroundTxds[2] = {
    "gta_procflowers.txd",
    "gta_proc_rushes.txd",
};

const char *const kRequiredButtonNames[4] = {
    "up",
    "down",
    "left",
    "right",
};

const char *const kRequiredGameFiles[] = {
    "stream.ini",
    "anim/cuts.img",
    "anim/ped.ifp",
    "audio/CONFIG/BankLkup.dat",
    "audio/CONFIG/BankSlot.dat",
    "audio/CONFIG/EventVol.dat",
    "audio/CONFIG/PakFiles.dat",
    "audio/CONFIG/StrmPaks.dat",
    "audio/CONFIG/TrakLkup.dat",
    "audio/sfx/FEET",
    "audio/sfx/GENRL",
    "audio/sfx/PAIN_A",
    "audio/sfx/SCRIPT",
    "audio/sfx/SPC_EA",
    "audio/sfx/SPC_FA",
    "audio/sfx/SPC_GA",
    "audio/sfx/SPC_NA",
    "audio/sfx/SPC_PA",
    "audio/streams/AA",
    "audio/streams/AMBIENCE",
    "audio/streams/CUTSCENE",
    "data/animgrp.dat",
    "data/ar_stats.dat",
    "data/carcols.dat",
    "data/cargrp.dat",
    "data/carmods.dat",
    "data/clothes.dat",
    "data/Decision/Allowed/Cop.ped",
    "data/Decision/Allowed/Fireman.ped",
    "data/Decision/Allowed/GangMbr.ped",
    "data/Decision/Allowed/Indoors.ped",
    "data/Decision/Allowed/m_empty.ped",
    "data/Decision/Allowed/m_norm.ped",
    "data/Decision/Allowed/m_plyr.ped",
    "data/Decision/Allowed/MISSION.grp",
    "data/Decision/Allowed/R_Norm.ped",
    "data/Decision/Allowed/R_Tough.ped",
    "data/Decision/Allowed/R_Weak.ped",
    "data/Decision/Allowed/RANDOM.grp",
    "data/Decision/Allowed/RANDOM.ped",
    "data/Decision/Allowed/RANDOM2.grp",
    "data/Decision/PedEvent.txt",
    "data/default.dat",
    "data/default.ide",
    "data/fonts.dat",
    "data/furnitur.dat",
    "data/gridref.dat",
    "data/gta.dat",
    "data/handling.cfg",
    "data/info.zon",
    "data/map.zon",
    "data/maps/Audiozon.ipl",
    "data/maps/country/countn2.ide",
    "data/maps/country/countn2.ipl",
    "data/maps/country/countrye.ide",
    "data/maps/country/countrye.ipl",
    "data/maps/country/countryN.ide",
    "data/maps/country/countryN.ipl",
    "data/maps/country/countryS.ide",
    "data/maps/country/countryS.ipl",
    "data/maps/country/countryW.ide",
    "data/maps/country/countryw.ipl",
    "data/maps/country/counxref.ide",
    "data/maps/cull.ipl",
    "data/maps/generic/barriers.ide",
    "data/maps/generic/dynamic.ide",
    "data/maps/generic/dynamic2.ide",
    "data/maps/generic/multiobj.ide",
    "data/maps/generic/procobj.ide",
    "data/maps/generic/vegepart.ide",
    "data/maps/interior/gen_int1.ide",
    "data/maps/interior/gen_int1.ipl",
    "data/maps/interior/gen_int2.ide",
    "data/maps/interior/gen_int2.ipl",
    "data/maps/interior/gen_int3.ide",
    "data/maps/interior/gen_int3.ipl",
    "data/maps/interior/gen_int4.ide",
    "data/maps/interior/gen_int4.ipl",
    "data/maps/interior/gen_int5.ide",
    "data/maps/interior/gen_int5.ipl",
    "data/maps/interior/gen_intb.ide",
    "data/maps/interior/gen_intb.ipl",
    "data/maps/interior/int_cont.ide",
    "data/maps/interior/int_cont.ipl",
    "data/maps/interior/int_LA.ide",
    "data/maps/interior/int_LA.ipl",
    "data/maps/interior/int_SF.ide",
    "data/maps/interior/int_SF.ipl",
    "data/maps/interior/int_veg.ide",
    "data/maps/interior/int_veg.ipl",
    "data/maps/interior/propext.ide",
    "data/maps/interior/props.ide",
    "data/maps/interior/props2.ide",
    "data/maps/interior/savehous.ide",
    "data/maps/interior/savehous.ipl",
    "data/maps/interior/stadint.ide",
    "data/maps/interior/stadint.ipl",
    "data/maps/LA/LAe.ide",
    "data/maps/LA/LAe.ipl",
    "data/maps/LA/LAe2.ide",
    "data/maps/LA/LAe2.ipl",
    "data/maps/LA/LAhills.ide",
    "data/maps/LA/LAhills.ipl",
    "data/maps/LA/LAn.ide",
    "data/maps/LA/LAn.ipl",
    "data/maps/LA/LAn2.ide",
    "data/maps/LA/LAn2.ipl",
    "data/maps/LA/LAs.ide",
    "data/maps/LA/LAs.ipl",
    "data/maps/LA/LAs2.ide",
    "data/maps/LA/LAs2.ipl",
    "data/maps/LA/LAw.ide",
    "data/maps/LA/LAw.ipl",
    "data/maps/LA/LAw2.ide",
    "data/maps/LA/LAw2.ipl",
    "data/maps/LA/LaWn.ide",
    "data/maps/LA/LaWn.ipl",
    "data/maps/LA/LAxref.ide",
    "data/maps/leveldes/levelmap.ide",
    "data/maps/leveldes/levelmap.ipl",
    "data/maps/leveldes/levelxre.ide",
    "data/maps/leveldes/seabed.ide",
    "data/maps/leveldes/seabed.ipl",
    "data/maps/occluint.ipl",
    "data/maps/occluLA.ipl",
    "data/maps/occlusf.ipl",
    "data/maps/occluveg.ipl",
    "data/maps/paths.ipl",
    "data/maps/paths2.ipl",
    "data/maps/paths3.ipl",
    "data/maps/paths4.ipl",
    "data/maps/paths5.ipl",
    "data/maps/SF/SFe.ide",
    "data/maps/SF/SFe.ipl",
    "data/maps/SF/SFn.ide",
    "data/maps/SF/SFn.ipl",
    "data/maps/SF/SFs.ide",
    "data/maps/SF/SFs.ipl",
    "data/maps/SF/SFSe.ide",
    "data/maps/SF/SFSe.ipl",
    "data/maps/SF/SFw.ide",
    "data/maps/SF/SFw.ipl",
    "data/maps/SF/SFxref.ide",
    "data/maps/tunnels.ipl",
    "data/maps/vegas/vegasE.ide",
    "data/maps/vegas/vegasE.ipl",
    "data/maps/vegas/VegasN.ide",
    "data/maps/vegas/vegasN.ipl",
    "data/maps/vegas/VegasS.ide",
    "data/maps/vegas/vegasS.ipl",
    "data/maps/vegas/VegasW.ide",
    "data/maps/vegas/vegasW.ipl",
    "data/maps/vegas/vegaxref.ide",
    "data/maps/veh_mods/veh_mods.ide",
    "data/melee.dat",
    "data/object.dat",
    "data/Paths/carrec.img",
    "data/Paths/ROADBLOX.DAT",
    "data/Paths/tracks.dat",
    "data/Paths/tracks2.dat",
    "data/Paths/tracks3.dat",
    "data/Paths/tracks4.dat",
    "data/ped.dat",
    "data/pedgrp.dat",
    "data/peds.ide",
    "data/pedstats.dat",
    "data/plants.dat",
    "data/popcycle.dat",
    "data/procobj.dat",
    "data/script/main.scm",
    "data/script/script.img",
    "data/shopping.dat",
    "data/statdisp.dat",
    "data/surface.dat",
    "data/surfaud.dat",
    "data/surfinfo.dat",
    "data/timecyc.dat",
    "data/txdcut.ide",
    "data/vehicles.ide",
    "data/water.dat",
    "data/weapon.dat",
    "models/coll/peds.col",
    "models/coll/weapons.col",
    "models/cutscene.img",
    "models/effects.fxp",
    "models/effectsPC.txd",
    "models/fonts.txd",
    "models/fronten1.txd",
    "models/fronten2.txd",
    "models/fronten_pc.txd",
    "models/generic/vehicle.txd",
    "models/grass/grass0_1.dff",
    "models/grass/grass0_2.dff",
    "models/grass/grass0_3.dff",
    "models/grass/grass0_4.dff",
    "models/grass/grass1_1.dff",
    "models/grass/grass1_2.dff",
    "models/grass/grass1_3.dff",
    "models/grass/grass1_4.dff",
    "models/grass/plant1.txd",
    "models/gta3.img",
    "models/gta_int.img",
    "models/hud.txd",
    "models/particle.txd",
    "models/pcbtns.txd",
    "models/player.img",
    "models/txd/LOADSCS.txd",
    "text/american.gxt",
    "text/french.gxt",
    "text/german.gxt",
    "text/italian.gxt",
    "text/spanish.gxt",
};

void SetError(std::string *err, const std::string &message)
{
    if (err != nullptr)
        *err = message;
}

std::string ToUpperAscii(const std::string &text)
{
    std::string out = text;
    for (char &ch : out) {
        if (ch >= 'a' && ch <= 'z')
            ch = static_cast<char>(ch - ('a' - 'A'));
    }
    return out;
}

std::string ToLowerAscii(const std::string &text)
{
    std::string out = text;
    for (char &ch : out) {
        if (ch >= 'A' && ch <= 'Z')
            ch = static_cast<char>(ch + ('a' - 'A'));
    }
    return out;
}

bool StartsWith(const std::string &text, const char *prefix)
{
    size_t len = std::strlen(prefix);
    return text.size() >= len && text.compare(0, len, prefix) == 0;
}

bool EndsWith(const std::string &text, const char *suffix)
{
    size_t len = std::strlen(suffix);
    return text.size() >= len && text.compare(text.size() - len, len, suffix) == 0;
}

uint32_t ReadLe32(const uint8_t *ptr)
{
    return static_cast<uint32_t>(ptr[0]) | (static_cast<uint32_t>(ptr[1]) << 8) |
           (static_cast<uint32_t>(ptr[2]) << 16) | (static_cast<uint32_t>(ptr[3]) << 24);
}

uint64_t ReadLe64(const uint8_t *ptr)
{
    return static_cast<uint64_t>(ReadLe32(ptr)) | (static_cast<uint64_t>(ReadLe32(ptr + 4)) << 32);
}

void WriteLe16(std::vector<uint8_t> &out, uint16_t value)
{
    out.push_back(static_cast<uint8_t>(value & 0xFFu));
    out.push_back(static_cast<uint8_t>((value >> 8) & 0xFFu));
}

void WriteLe32(std::vector<uint8_t> &out, uint32_t value)
{
    out.push_back(static_cast<uint8_t>(value & 0xFFu));
    out.push_back(static_cast<uint8_t>((value >> 8) & 0xFFu));
    out.push_back(static_cast<uint8_t>((value >> 16) & 0xFFu));
    out.push_back(static_cast<uint8_t>((value >> 24) & 0xFFu));
}

struct RwChunk {
    uint32_t kind = 0;
    uint32_t version = 0;
    size_t dataOffset = 0;
    size_t dataSize = 0;
    bool isContainer = false;
    std::vector<RwChunk> children;
};

bool ParseChunks(const uint8_t *data,
                 size_t offset,
                 size_t end,
                 bool recurseDictAndNative,
                 std::vector<RwChunk> *out,
                 std::string *err,
                 unsigned depth = 0)
{
    if (depth > kMaxChunkDepth) {
        SetError(err, "RenderWare chunk nesting exceeds maximum depth");
        return false;
    }
    out->clear();
    while (offset + 12 <= end) {
        uint32_t kind = ReadLe32(data + offset);
        uint32_t size = ReadLe32(data + offset + 4);
        uint32_t version = ReadLe32(data + offset + 8);
        if (kind == 0 && size == 0)
            break;
        size_t payloadOffset = offset + 12;
        if (size > end - payloadOffset) {
            SetError(err, "RenderWare chunk extends past its parent");
            return false;
        }
        RwChunk chunk;
        chunk.kind = kind;
        chunk.version = version;
        chunk.dataOffset = payloadOffset;
        chunk.dataSize = size;
        if (recurseDictAndNative && (kind == kRwDictionary || kind == kRwNativeTexture)) {
            chunk.isContainer = true;
            if (!ParseChunks(data, payloadOffset, payloadOffset + size, recurseDictAndNative, &chunk.children, err,
                             depth + 1)) {
                return false;
            }
        }
        out->push_back(std::move(chunk));
        offset = payloadOffset + size;
    }
    return true;
}

bool ParseTxdFileChunks(const uint8_t *data, size_t size, std::vector<RwChunk> *out, std::string *err)
{
    if (data == nullptr || size < 12) {
        out->clear();
        return true;
    }
    uint32_t version = ReadLe32(data + 8);
    size_t end = 0;
    while (end + 12 <= size && ReadLe32(data + end + 8) == version) {
        uint32_t chunkSize = ReadLe32(data + end + 4);
        if (chunkSize > size - (end + 12))
            break;
        end = end + 12 + chunkSize;
    }
    return ParseChunks(data, 0, end, true, out, err);
}

void AppendRwChunk(std::vector<uint8_t> &out, uint32_t kind, uint32_t version, const std::vector<uint8_t> &payload)
{
    WriteLe32(out, kind);
    WriteLe32(out, static_cast<uint32_t>(payload.size()));
    WriteLe32(out, version);
    out.insert(out.end(), payload.begin(), payload.end());
}

struct DecodedTexture {
    std::string name;
    std::string mask;
    uint32_t filtering = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t depth = 0;
    bool hasPalette = false;
    std::vector<uint8_t> palette;
    std::vector<std::vector<uint8_t>> levels;

    bool HasAlpha() const
    {
        if (levels.empty())
            return false;
        if (!hasPalette) {
            for (const std::vector<uint8_t> &level : levels) {
                for (size_t i = 3; i < level.size(); i += 4) {
                    if (level[i] < 255u)
                        return true;
                }
            }
            return false;
        }
        bool used[256] = {};
        for (const std::vector<uint8_t> &level : levels) {
            for (uint8_t idx : level)
                used[idx] = true;
        }
        size_t entryCount = palette.size() / 4;
        for (size_t i = 0; i < 256 && i < entryCount; i++) {
            if (used[i] && palette[4 * i + 3] < 255u)
                return true;
        }
        return false;
    }
};

std::string ReadCString(const uint8_t *data, size_t size)
{
    if (data == nullptr || size == 0)
        return std::string();
    const uint8_t *nul = static_cast<const uint8_t *>(std::memchr(data, 0, size));
    size_t len = (nul == nullptr) ? size : static_cast<size_t>(nul - data);
    return std::string(reinterpret_cast<const char *>(data), len);
}

void ScalePs2AlphaInPlace(std::vector<uint8_t> &rgba)
{
    for (size_t i = 3; i < rgba.size(); i += 4) {
        uint32_t scaled = (static_cast<uint32_t>(rgba[i]) * 255u + 64u) / kOpaqueAlpha;
        rgba[i] = static_cast<uint8_t>(scaled > 255u ? 255u : scaled);
    }
}

bool PaletteEntryBytes(uint32_t depth, uint32_t raster, size_t *entryBytesOut, std::string *err)
{
    uint32_t pixelFormat = raster & kRasterPixelFormatMask;
    if (depth == 32) {
        if (pixelFormat != kRasterDefault && pixelFormat != kRaster8888) {
            SetError(err, "unsupported 32-bit PlayStation 2 raster format");
            return false;
        }
        if (entryBytesOut != nullptr)
            *entryBytesOut = 0;
        return true;
    }
    if (depth != 4 && depth != 8) {
        SetError(err, "unsupported PlayStation 2 picture depth");
        return false;
    }
    if (pixelFormat == kRasterDefault || pixelFormat == kRaster8888) {
        if (entryBytesOut != nullptr)
            *entryBytesOut = 4;
        return true;
    }
    if (pixelFormat == kRaster1555) {
        if (entryBytesOut != nullptr)
            *entryBytesOut = 2;
        return true;
    }
    SetError(err, "unsupported palettised PlayStation 2 raster format");
    return false;
}

std::vector<uint8_t> Decode1555Palette(const uint8_t *data, size_t count)
{
    std::vector<uint8_t> out(count * 4u);
    for (size_t i = 0; i < count; i++) {
        uint16_t pixel =
            static_cast<uint16_t>(data[i * 2u]) | (static_cast<uint16_t>(data[i * 2u + 1u]) << 8);
        size_t base = i * 4u;
        out[base] = static_cast<uint8_t>((pixel << 3) & 0xF8u);
        out[base + 1] = static_cast<uint8_t>((pixel >> 2) & 0xF8u);
        out[base + 2] = static_cast<uint8_t>((pixel >> 7) & 0xF8u);
        out[base + 3] = (pixel & 0x8000u) ? 255u : 0u;
    }
    return out;
}

bool ReadPs2Palette(const uint8_t *data,
                    size_t size,
                    uint32_t depth,
                    uint32_t raster,
                    std::vector<uint8_t> *out,
                    std::string *err)
{
    size_t entryBytes = 0;
    if (!PaletteEntryBytes(depth, raster, &entryBytes, err))
        return false;
    if (depth == 4) {
        // Some PS2 4-bit icons upload fewer than 16 palette entries before zero-padding.
        if (entryBytes == 2) {
            size_t count = std::min<size_t>(size / 2u, 16u);
            *out = Decode1555Palette(data, count);
            return true;
        }
        size_t take = std::min<size_t>(size, 64);
        out->assign(data, data + take);
        ScalePs2AlphaInPlace(*out);
        return true;
    }
    const size_t need = 256u * entryBytes;
    if (size < need) {
        SetError(err, "8-bit palette is truncated");
        return false;
    }
    // PS2 256-entry palettes swap bits 3 and 4 of each color index.
    if (entryBytes == 2) {
        std::vector<uint8_t> ordered(512u);
        for (size_t index = 0; index < 256; index++) {
            size_t src = (index & ~size_t(0x18)) | ((index & 8u) << 1) | ((index & 16u) >> 1);
            std::memcpy(ordered.data() + 2u * index, data + 2u * src, 2u);
        }
        *out = Decode1555Palette(ordered.data(), 256u);
        return true;
    }
    out->resize(1024);
    for (size_t index = 0; index < 256; index++) {
        size_t src = (index & ~size_t(0x18)) | ((index & 8u) << 1) | ((index & 16u) >> 1);
        std::memcpy(out->data() + 4 * index, data + 4 * src, 4);
    }
    ScalePs2AlphaInPlace(*out);
    return true;
}

struct Ps2Upload {
    uint32_t across = 0;
    uint32_t down = 0;
    size_t payloadOffset = 0;
    size_t payloadSize = 0;
    size_t nextOffset = 0;
};

bool ReadPs2Upload(const uint8_t *data, size_t size, size_t offset, Ps2Upload *out, std::string *err)
{
    if (offset > size || size - offset < kUploadHeader) {
        SetError(err, "texture upload header is truncated");
        return false;
    }
    uint64_t regSize = ReadLe64(data + offset + 16 + 2 * 8);
    uint64_t regAddr = ReadLe64(data + offset + 16 + 3 * 8);
    if (regAddr != kRegisterTransferSize) {
        SetError(err, "a picture has no transfer size");
        return false;
    }
    uint32_t quads = ReadLe32(data + offset + 64) & 0x7FFFu;
    size_t payloadOffset = offset + kUploadHeader;
    size_t payloadSize = static_cast<size_t>(quads) * 16u;
    if (payloadSize > size - payloadOffset) {
        SetError(err, "a picture is longer than its texture");
        return false;
    }
    out->across = static_cast<uint32_t>(regSize & 0xFFFu);
    out->down = static_cast<uint32_t>((regSize >> 32) & 0xFFFu);
    out->payloadOffset = payloadOffset;
    out->payloadSize = payloadSize;
    out->nextOffset = payloadOffset + payloadSize;
    return true;
}

bool UnswizzlePs2Level(const uint8_t *upload,
                       size_t uploadSize,
                       uint32_t across,
                       uint32_t down,
                       uint32_t width,
                       uint32_t height,
                       uint32_t depth,
                       std::vector<uint8_t> *out,
                       std::string *err)
{
    if (width == 0 || height == 0 || width > kMaxTextureDim || height > kMaxTextureDim) {
        SetError(err, "invalid texture level dimensions");
        return false;
    }
    if (depth == 32) {
        const size_t maxPixels = uploadSize / 4u;
        if (across < width || down < height || across > maxPixels || height > maxPixels / across) {
            SetError(err, "a 32-bit picture is too short");
            return false;
        }
        if (across == width) {
            size_t need = static_cast<size_t>(width) * static_cast<size_t>(height) * 4u;
            out->assign(upload, upload + need);
            ScalePs2AlphaInPlace(*out);
            return true;
        }
        size_t stride = static_cast<size_t>(across) * 4u;
        size_t rowBytes = static_cast<size_t>(width) * 4u;
        out->resize(rowBytes * static_cast<size_t>(height));
        for (size_t y = 0; y < height; y++)
            std::memcpy(out->data() + y * rowBytes, upload + y * stride, rowBytes);
        ScalePs2AlphaInPlace(*out);
        return true;
    }

    const bool twiddled =
        (depth == 8) ||
        (((static_cast<uint64_t>(height) * static_cast<uint64_t>(width) * depth) >> 7) < 0x7FFFu);
    const uint64_t fullWidth64 =
        twiddled ? (static_cast<uint64_t>(across) * 2u) : static_cast<uint64_t>(across);
    const uint64_t fullHeight64 =
        twiddled ? (static_cast<uint64_t>(down) * 2u) : static_cast<uint64_t>(down);
    if (fullWidth64 == 0 || fullHeight64 == 0 || fullWidth64 > kMaxTextureDim ||
        fullHeight64 > kMaxTextureDim) {
        SetError(err, "invalid palettised upload dimensions");
        return false;
    }
    const uint64_t fullPixels64 = fullWidth64 * fullHeight64;
    if (fullPixels64 > kMaxSwizzlePixels) {
        SetError(err, "uploaded texture dimensions exceed safety limit");
        return false;
    }
    const size_t fullWidth = static_cast<size_t>(fullWidth64);
    const size_t fullHeight = static_cast<size_t>(fullHeight64);
    const size_t fullPixels = static_cast<size_t>(fullPixels64);

    std::vector<uint8_t> split;
    const uint8_t *indices = upload;
    size_t indexCount = uploadSize;
    if (depth == 4) {
        split.resize(uploadSize * 2u);
        for (size_t i = 0; i < uploadSize; i++) {
            split[2 * i] = upload[i] & 0x0Fu;
            split[2 * i + 1] = static_cast<uint8_t>(upload[i] >> 4);
        }
        indices = split.data();
        indexCount = split.size();
    }

    if (indexCount != fullPixels || fullWidth < width || fullHeight < height) {
        SetError(err, "uploaded texel count does not match texture dimensions");
        return false;
    }

    if (!twiddled) {
        if (fullWidth == width) {
            out->assign(indices, indices + static_cast<size_t>(width) * static_cast<size_t>(height));
        } else {
            out->resize(static_cast<size_t>(width) * static_cast<size_t>(height));
            for (size_t y = 0; y < height; y++)
                std::memcpy(out->data() + y * width, indices + y * fullWidth, width);
        }
        return true;
    }
    if ((fullWidth % 16u) != 0 || (fullHeight % 4u) != 0) {
        SetError(err, "twiddled upload dimensions are not aligned to 16 x 4");
        return false;
    }

    static const int kInside[8] = {0, 16, 2, 18, 17, 1, 19, 3};
    static const int kRowShift[4] = {0, 1, -1, 0};

    std::vector<uint8_t> rows(fullPixels);
    for (uint64_t y = 0; y < fullHeight64; y++) {
        const uint64_t odd = y & 1u;
        const int64_t rowOut = static_cast<int64_t>(y) + kRowShift[y & 3u];
        if (rowOut < 0 || static_cast<uint64_t>(rowOut) >= fullHeight64) {
            SetError(err, "PS2 block unswizzle target row out of bounds");
            return false;
        }
        for (uint64_t x = 0; x < fullWidth64; x++) {
            const uint64_t column = x / 4u;
            const int64_t shift = ((y / 4u) & 1u) ? ((column & 1u) ? -4 : 4) : 0;
            const int64_t colOut = static_cast<int64_t>(x) + shift;
            if (colOut < 0 || static_cast<uint64_t>(colOut) >= fullWidth64) {
                SetError(err, "PS2 block unswizzle target column out of bounds");
                return false;
            }
            const uint64_t target =
                static_cast<uint64_t>(rowOut) * fullWidth64 + static_cast<uint64_t>(colOut);
            const uint64_t src = static_cast<uint64_t>(kInside[(column & 3u) + 4u * odd]) +
                                 ((x * 4u) & 15u) + (x / 16u) * 32u + (y - odd) * fullWidth64;
            if (target >= fullPixels64 || src >= fullPixels64) {
                SetError(err, "PS2 block unswizzle source offset out of bounds");
                return false;
            }
            rows[static_cast<size_t>(target)] = indices[static_cast<size_t>(src)];
        }
    }

    if (fullWidth == width) {
        out->assign(rows.begin(), rows.begin() + static_cast<size_t>(width) * static_cast<size_t>(height));
    } else {
        out->resize(static_cast<size_t>(width) * static_cast<size_t>(height));
        for (size_t y = 0; y < height; y++)
            std::memcpy(out->data() + y * width, rows.data() + y * fullWidth, width);
    }
    return true;
}

bool DecodePs2Texture(const uint8_t *fileData,
                      const RwChunk &nativeChunk,
                      bool tolerateTrailingPadding,
                      DecodedTexture *out,
                      std::string *err)
{
    std::vector<const RwChunk *> parts;
    for (const RwChunk &child : nativeChunk.children) {
        if (child.kind != kRwExtension)
            parts.push_back(&child);
    }
    if (parts.size() != 4 || parts[0]->kind != kRwStruct || parts[3]->kind != kRwStruct ||
        parts[0]->dataSize < 8 || std::memcmp(fileData + parts[0]->dataOffset, "PS2\0", 4) != 0) {
        SetError(err, "the texture is not in PlayStation 2 native form");
        return false;
    }

    uint32_t filtering = ReadLe32(fileData + parts[0]->dataOffset + 4);
    std::string name = ReadCString(fileData + parts[1]->dataOffset, parts[1]->dataSize);
    std::string mask = ReadCString(fileData + parts[2]->dataOffset, parts[2]->dataSize);

    std::vector<RwChunk> bodyParts;
    if (!ParseChunks(fileData, parts[3]->dataOffset, parts[3]->dataOffset + parts[3]->dataSize, false, &bodyParts,
                     err)) {
        return false;
    }
    if (bodyParts.size() != 2 || bodyParts[0].kind != kRwStruct || bodyParts[1].kind != kRwStruct ||
        bodyParts[0].dataSize < 56) {
        SetError(err, "PlayStation 2 texture body lacks header or pixel data");
        return false;
    }

    const uint8_t *head = fileData + bodyParts[0].dataOffset;
    uint32_t width = ReadLe32(head);
    uint32_t height = ReadLe32(head + 4);
    uint32_t depth = ReadLe32(head + 8);
    uint32_t raster = ReadLe32(head + 12);
    uint32_t texelBytes = ReadLe32(head + 48);
    uint32_t paletteBytes = ReadLe32(head + 52);

    if (width == 0 || height == 0 || width > kMaxTextureDim || height > kMaxTextureDim) {
        SetError(err, "invalid PlayStation 2 texture dimensions");
        return false;
    }

    const uint8_t *pixels = fileData + bodyParts[1].dataOffset;
    size_t pixelSize = bodyParts[1].dataSize;
    if ((depth != 4 && depth != 8 && depth != 32) || (raster & kRasterHasHeaders) == 0 ||
        texelBytes == 0 ||
        static_cast<uint64_t>(pixelSize) !=
            static_cast<uint64_t>(texelBytes) + static_cast<uint64_t>(paletteBytes)) {
        SetError(err, "unsupported PlayStation 2 picture form");
        return false;
    }
    size_t entryBytes = 0;
    if (!PaletteEntryBytes(depth, raster, &entryBytes, err))
        return false;
    if (depth == 8 && static_cast<uint64_t>(paletteBytes) < kUploadHeader + 256u * entryBytes) {
        SetError(err, "8-bit palette is truncated");
        return false;
    }

    // Try strict multi-upload decoding first, then allow unused trailing padding on single-level rasters.
    const size_t texelLimit = std::min<size_t>(pixelSize, static_cast<size_t>(texelBytes));
    std::vector<std::vector<uint8_t>> levels;
    bool strictOk = true;
    std::string strictErr;
    size_t offset = 0;
    while (offset < texelLimit) {
        if (levels.size() >= kMaxMipLevels) {
            strictOk = false;
            strictErr = "texture exceeds maximum mipmap level count";
            break;
        }
        Ps2Upload upload;
        if (!ReadPs2Upload(pixels, texelLimit, offset, &upload, &strictErr)) {
            strictOk = false;
            break;
        }
        const size_t levelIndex = levels.size();
        const uint32_t lw = levelIndex >= 32u ? 1u : std::max<uint32_t>(1u, width >> levelIndex);
        const uint32_t lh = levelIndex >= 32u ? 1u : std::max<uint32_t>(1u, height >> levelIndex);
        std::vector<uint8_t> levelBytes;
        if (!UnswizzlePs2Level(pixels + upload.payloadOffset, upload.payloadSize, upload.across, upload.down, lw, lh,
                               depth, &levelBytes, &strictErr)) {
            strictOk = false;
            break;
        }
        levels.push_back(std::move(levelBytes));
        offset = upload.nextOffset;
    }
    if (strictOk && levels.size() > 1 && (raster & kRasterMipmap) == 0) {
        strictOk = false;
        strictErr = "a picture without levels holds several";
    }

    if (!strictOk) {
        if (!tolerateTrailingPadding || (raster & kRasterMipmap) != 0) {
            SetError(err, strictErr);
            return false;
        }
        levels.clear();
        Ps2Upload upload;
        if (!ReadPs2Upload(pixels, texelLimit, 0, &upload, err))
            return false;
        if (upload.nextOffset >= texelLimit) {
            SetError(err, strictErr);
            return false;
        }
        // Reject trailing bytes that contain a second valid GIF upload without mipmaps.
        if (texelLimit - upload.nextOffset >= kUploadHeader) {
            uint64_t nextRegAddr = ReadLe64(pixels + upload.nextOffset + 16 + 3 * 8);
            if (nextRegAddr == kRegisterTransferSize) {
                SetError(err, strictErr);
                return false;
            }
        }
        std::vector<uint8_t> levelBytes;
        if (!UnswizzlePs2Level(pixels + upload.payloadOffset, upload.payloadSize, upload.across, upload.down, width,
                               height, depth, &levelBytes, err)) {
            return false;
        }
        levels.push_back(std::move(levelBytes));
    }

    if (levels.empty()) {
        SetError(err, "texture has no mipmap levels");
        return false;
    }

    out->name = std::move(name);
    out->mask = std::move(mask);
    out->filtering = filtering;
    out->width = width;
    out->height = height;
    out->depth = depth;
    out->levels = std::move(levels);
    out->palette.clear();
    out->hasPalette = (depth <= 8);

    if (out->hasPalette) {
        if (paletteBytes < kUploadHeader) {
            SetError(err, "texture palette upload header is truncated");
            return false;
        }
        if (!ReadPs2Palette(pixels + texelBytes + kUploadHeader, paletteBytes - kUploadHeader, depth, raster,
                            &out->palette, err)) {
            return false;
        }
    }
    return true;
}

bool ReadLooseDictionary(const uint8_t *data,
                         size_t size,
                         std::vector<DecodedTexture> *items,
                         uint32_t *rwVersion,
                         std::string *err)
{
    std::vector<RwChunk> chunks;
    if (!ParseTxdFileChunks(data, size, &chunks, err))
        return false;
    if (chunks.empty() || chunks[0].kind != kRwDictionary) {
        SetError(err, "the file holds no texture dictionary");
        return false;
    }
    *rwVersion = ReadLe32(data + 8);
    items->clear();
    for (const RwChunk &child : chunks[0].children) {
        if (child.kind != kRwNativeTexture)
            continue;
        if (items->size() >= 0xFFFFu) {
            SetError(err, "texture dictionary holds too many textures");
            return false;
        }
        DecodedTexture tex;
        if (!DecodePs2Texture(data, child, true, &tex, err))
            return false;
        items->push_back(std::move(tex));
    }
    return true;
}

std::vector<uint8_t> ConvertRgbaToBgra(const std::vector<uint8_t> &rgba)
{
    std::vector<uint8_t> out = rgba;
    for (size_t i = 0; i + 3 < out.size(); i += 4)
        std::swap(out[i], out[i + 2]);
    return out;
}

std::vector<uint8_t> ExpandIndexedToBgra(const std::vector<uint8_t> &palette, const std::vector<uint8_t> &indices)
{
    std::vector<uint8_t> out;
    out.resize(indices.size() * 4u);
    size_t maxEntries = palette.size() / 4u;
    for (size_t i = 0; i < indices.size(); i++) {
        size_t idx = indices[i];
        if (idx < maxEntries) {
            out[4 * i] = palette[4 * idx + 2];
            out[4 * i + 1] = palette[4 * idx + 1];
            out[4 * i + 2] = palette[4 * idx];
            out[4 * i + 3] = palette[4 * idx + 3];
        }
    }
    return out;
}

std::vector<uint8_t> PackNibbles(const std::vector<uint8_t> &indices)
{
    const size_t outSize = (indices.size() + 1u) / 2u;
    std::vector<uint8_t> out(outSize);
    for (size_t i = 0; i < outSize; i++) {
        uint8_t low = indices[i * 2u] & 0x0Fu;
        uint8_t high = (i * 2u + 1u < indices.size()) ? (indices[i * 2u + 1u] & 0x0Fu) : 0u;
        out[i] = static_cast<uint8_t>(low | (high << 4));
    }
    return out;
}

std::vector<uint8_t> EncodeD3d9Texture(const DecodedTexture &tex, bool plain32, uint32_t version)
{
    bool alpha = tex.HasAlpha();
    uint32_t raster = alpha ? kRaster8888 : kRaster888;
    uint32_t d3dFormat = alpha ? kD3dA8R8G8B8 : kD3dX8R8G8B8;

    uint8_t outDepth = 0;
    std::vector<uint8_t> outPalette;
    std::vector<std::vector<uint8_t>> outLevels;

    if (plain32 || !tex.hasPalette) {
        outDepth = 32;
        if (plain32) {
            if (!tex.levels.empty()) {
                if (!tex.hasPalette)
                    outLevels.push_back(ConvertRgbaToBgra(tex.levels[0]));
                else
                    outLevels.push_back(ExpandIndexedToBgra(tex.palette, tex.levels[0]));
            }
        } else {
            outLevels.reserve(tex.levels.size());
            for (const std::vector<uint8_t> &lvl : tex.levels)
                outLevels.push_back(ConvertRgbaToBgra(lvl));
        }
    } else if (tex.depth == 4) {
        outDepth = 4;
        raster |= kRasterPalette4;
        // D3D9 4-bit textures store 32 palette entries padded with zero bytes.
        outPalette = tex.palette;
        if (outPalette.size() < 128)
            outPalette.resize(128, 0);
        outLevels.reserve(tex.levels.size());
        for (const std::vector<uint8_t> &lvl : tex.levels)
            outLevels.push_back(PackNibbles(lvl));
    } else {
        outDepth = 8;
        raster |= kRasterPalette8;
        outPalette = tex.palette;
        outLevels = tex.levels;
    }

    if (outLevels.size() > 1)
        raster |= kRasterMipmap;

    std::vector<uint8_t> body;
    WriteLe32(body, kPlatformD3d9);
    WriteLe32(body, tex.filtering);

    uint8_t nameBuf[32] = {};
    size_t nameLen = std::min<size_t>(tex.name.size(), 31);
    std::memcpy(nameBuf, tex.name.data(), nameLen);
    body.insert(body.end(), nameBuf, nameBuf + 32);

    uint8_t maskBuf[32] = {};
    size_t maskLen = std::min<size_t>(tex.mask.size(), 31);
    std::memcpy(maskBuf, tex.mask.data(), maskLen);
    body.insert(body.end(), maskBuf, maskBuf + 32);

    WriteLe32(body, raster);
    WriteLe32(body, d3dFormat);
    WriteLe16(body, static_cast<uint16_t>(tex.width));
    WriteLe16(body, static_cast<uint16_t>(tex.height));
    body.push_back(outDepth);
    body.push_back(static_cast<uint8_t>(outLevels.size()));
    body.push_back(kRasterTypeTexture);
    body.push_back(alpha ? kFlagAlpha : 0u);

    body.insert(body.end(), outPalette.begin(), outPalette.end());
    for (const std::vector<uint8_t> &lvl : outLevels) {
        WriteLe32(body, static_cast<uint32_t>(lvl.size()));
        body.insert(body.end(), lvl.begin(), lvl.end());
    }

    std::vector<uint8_t> nativePayload;
    AppendRwChunk(nativePayload, kRwStruct, version, body);
    AppendRwChunk(nativePayload, kRwExtension, version, {});

    std::vector<uint8_t> chunk;
    AppendRwChunk(chunk, kRwNativeTexture, version, nativePayload);
    return chunk;
}

void PackD3d9Dictionary(const std::vector<DecodedTexture> &items,
                        uint32_t version,
                        bool plain32,
                        std::vector<uint8_t> *out,
                        LooseTxdReport *report)
{
    std::vector<uint8_t> dictPayload;
    std::vector<uint8_t> headerStruct;
    WriteLe16(headerStruct, static_cast<uint16_t>(items.size()));
    WriteLe16(headerStruct, kDeviceD3d9);
    AppendRwChunk(dictPayload, kRwStruct, version, headerStruct);

    for (const DecodedTexture &item : items) {
        std::vector<uint8_t> nativeChunk = EncodeD3d9Texture(item, plain32, version);
        dictPayload.insert(dictPayload.end(), nativeChunk.begin(), nativeChunk.end());
        if (report != nullptr) {
            report->textures++;
            if (item.depth == 4)
                report->textures4Bit++;
            else if (item.depth == 8)
                report->textures8Bit++;
            else if (item.depth == 32)
                report->textures32Bit++;
            if (item.HasAlpha())
                report->texturesWithAlpha++;
            if (item.levels.size() > 1)
                report->texturesWithMipmaps++;
        }
    }
    AppendRwChunk(dictPayload, kRwExtension, version, {});
    if (report != nullptr)
        report->dictionariesConverted++;

    out->clear();
    AppendRwChunk(*out, kRwDictionary, version, dictPayload);
}

bool BuildValidatedRenames(const std::vector<std::pair<std::string, std::string>> &renames,
                           const std::set<std::string> &presentLower,
                           std::map<std::string, std::string> *lowerRenames,
                           std::string *err)
{
    lowerRenames->clear();
    if (renames.empty())
        return true;

    std::set<std::string> targetLowerSet;
    for (const auto &pair : renames) {
        if (pair.second.find('\0') != std::string::npos) {
            SetError(err, "rename target contains embedded NUL byte");
            return false;
        }
        std::string oldLower = ToLowerAscii(pair.first);
        std::string truncated = pair.second.substr(0, std::min<size_t>(pair.second.size(), 31u));
        (*lowerRenames)[oldLower] = truncated;
    }

    std::string missing;
    for (const auto &kv : *lowerRenames) {
        if (presentLower.find(kv.first) == presentLower.end()) {
            if (!missing.empty())
                missing += ", ";
            missing += kv.first;
        }
    }
    if (!missing.empty()) {
        SetError(err, "dictionary lacks textures to rename: " + missing);
        return false;
    }

    for (const auto &kv : *lowerRenames) {
        std::string newLower = ToLowerAscii(kv.second);
        if (newLower != kv.first && presentLower.find(newLower) != presentLower.end() &&
            lowerRenames->find(newLower) == lowerRenames->end()) {
            SetError(err, "rename target '" + kv.second + "' collides with existing texture");
            return false;
        }
        if (!targetLowerSet.insert(newLower).second) {
            SetError(err, "rename target '" + kv.second + "' collides with another rename");
            return false;
        }
    }
    return true;
}

bool PostProcessD3d9Txd(std::vector<uint8_t> &txdBytes,
                        const std::vector<std::pair<std::string, std::string>> &renames,
                        const std::vector<std::string> &requiredNames,
                        LooseTxdReport *report,
                        std::string *err)
{
    std::vector<RwChunk> chunks;
    if (!ParseTxdFileChunks(txdBytes.empty() ? nullptr : txdBytes.data(), txdBytes.size(), &chunks, err))
        return false;
    if (chunks.empty() || chunks[0].kind != kRwDictionary) {
        SetError(err, "converted dictionary does not hold a RenderWare dictionary");
        return false;
    }

    std::set<std::string> initialNames;
    for (const RwChunk &child : chunks[0].children) {
        if (child.kind != kRwNativeTexture)
            continue;
        const RwChunk *texStruct = nullptr;
        for (const RwChunk &sub : child.children) {
            if (sub.kind == kRwStruct) {
                texStruct = &sub;
                break;
            }
        }
        if (texStruct == nullptr || texStruct->dataSize < 88) {
            SetError(err, "converted D3D9 texture header is truncated");
            return false;
        }
        uint8_t *head = txdBytes.data() + texStruct->dataOffset;
        if (ReadLe32(head) != kPlatformD3d9) {
            SetError(err, "converted texture is not in D3D9 form");
            return false;
        }
        initialNames.insert(ToLowerAscii(ReadCString(head + 8, 32)));
    }

    std::map<std::string, std::string> lowerRenames;
    if (!BuildValidatedRenames(renames, initialNames, &lowerRenames, err))
        return false;

    std::set<std::string> presentNames;
    for (const RwChunk &child : chunks[0].children) {
        if (child.kind != kRwNativeTexture)
            continue;
        const RwChunk *texStruct = nullptr;
        for (const RwChunk &sub : child.children) {
            if (sub.kind == kRwStruct) {
                texStruct = &sub;
                break;
            }
        }
        uint8_t *head = txdBytes.data() + texStruct->dataOffset;
        std::string name = ReadCString(head + 8, 32);
        auto it = lowerRenames.find(ToLowerAscii(name));
        if (it != lowerRenames.end()) {
            name = it->second;
            std::memset(head + 8, 0, 32);
            std::memcpy(head + 8, name.data(), name.size());
            if (report != nullptr)
                report->texturesRenamed++;
        }
        presentNames.insert(ToLowerAscii(name));

        if (report != nullptr) {
            uint8_t depth = head[84];
            uint8_t mipCount = head[85];
            uint8_t flags = head[87];
            report->textures++;
            if (depth == 4)
                report->textures4Bit++;
            else if (depth == 8)
                report->textures8Bit++;
            else if (depth == 32)
                report->textures32Bit++;
            if ((flags & kFlagAlpha) != 0)
                report->texturesWithAlpha++;
            if (mipCount > 1)
                report->texturesWithMipmaps++;
        }
    }

    if (!requiredNames.empty()) {
        std::string missing;
        for (const std::string &req : requiredNames) {
            if (presentNames.find(ToLowerAscii(req)) == presentNames.end()) {
                if (!missing.empty())
                    missing += ", ";
                missing += req;
            }
        }
        if (!missing.empty()) {
            SetError(err, "dictionary lacks required textures: " + missing);
            return false;
        }
    }

    if (report != nullptr)
        report->dictionariesConverted++;
    return true;
}

bool SliceGrassStrip(const DecodedTexture &strip,
                     const std::string &prefix,
                     std::vector<DecodedTexture> *outSlices,
                     std::string *err)
{
    if (strip.width == 0 || strip.height == 0 || (strip.height % kGrassSlices) != 0) {
        SetError(err, "grass strip '" + strip.name + "' has unexpected size " + std::to_string(strip.width) + "x" +
                          std::to_string(strip.height));
        return false;
    }
    const size_t bytesPerPixel = strip.hasPalette ? 1u : 4u;
    if (strip.levels.empty()) {
        SetError(err, "grass strip '" + strip.name + "' is shorter than its dimensions");
        return false;
    }
    const size_t maxPixels = strip.levels[0].size() / bytesPerPixel;
    if (strip.width > maxPixels || strip.height > maxPixels / strip.width) {
        SetError(err, "grass strip '" + strip.name + "' is shorter than its dimensions");
        return false;
    }
    uint32_t sliceHeight = strip.height / kGrassSlices;
    size_t rowBytes = static_cast<size_t>(strip.width) * bytesPerPixel;
    const std::vector<uint8_t> &level = strip.levels[0];
    for (uint32_t index = 0; index < kGrassSlices; index++) {
        size_t start = static_cast<size_t>(index) * sliceHeight * rowBytes;
        size_t end = static_cast<size_t>(index + 1u) * sliceHeight * rowBytes;
        DecodedTexture slice;
        slice.name = prefix + "_" + std::to_string(index);
        slice.filtering = strip.filtering;
        slice.width = strip.width;
        slice.height = sliceHeight;
        slice.depth = strip.depth;
        slice.hasPalette = strip.hasPalette;
        slice.palette = strip.palette;
        slice.levels.emplace_back(level.begin() + start, level.begin() + end);
        outSlices->push_back(std::move(slice));
    }
    return true;
}

bool ExtractGrassGroundTexture(const uint8_t *groundTxd,
                               size_t groundSize,
                               DecodedTexture *out,
                               bool *found,
                               std::string *err)
{
    *found = false;
    std::vector<DecodedTexture> items;
    uint32_t version = 0;
    if (!ReadLooseDictionary(groundTxd, groundSize, &items, &version, err))
        return false;
    std::string targetLower = ToLowerAscii(kGrassGroundName);
    for (DecodedTexture &item : items) {
        if (ToLowerAscii(item.name) == targetLower) {
            DecodedTexture ground;
            ground.name = kGrassGroundName;
            ground.filtering = item.filtering;
            ground.width = item.width;
            ground.height = item.height;
            ground.depth = item.depth;
            ground.hasPalette = item.hasPalette;
            ground.palette = std::move(item.palette);
            if (!item.levels.empty())
                ground.levels.push_back(std::move(item.levels[0]));
            *out = std::move(ground);
            *found = true;
            return true;
        }
    }
    return true;
}

bool PointInPolygon(double px, double py, const std::vector<std::pair<double, double>> &polygon)
{
    bool inside = false;
    size_t count = polygon.size();
    for (size_t index = 0; index < count; index++) {
        double x1 = polygon[index].first;
        double y1 = polygon[index].second;
        double x2 = polygon[(index + 1) % count].first;
        double y2 = polygon[(index + 1) % count].second;
        if ((y1 > py) != (y2 > py)) {
            double crossing = x1 + (py - y1) * (x2 - x1) / (y2 - y1);
            if (px < crossing)
                inside = !inside;
        }
    }
    return inside;
}

template <typename InsideFn>
std::vector<uint8_t> RenderOutlinedRgba(uint32_t size, InsideFn insideFn)
{
    std::vector<uint8_t> mask(static_cast<size_t>(size) * size, 0);
    for (uint32_t y = 0; y < size; y++) {
        for (uint32_t x = 0; x < size; x++)
            mask[y * size + x] = insideFn(x, y) ? 1u : 0u;
    }

    std::vector<uint8_t> pixels(static_cast<size_t>(size) * size * 4u, 0);
    for (uint32_t y = 0; y < size; y++) {
        for (uint32_t x = 0; x < size; x++) {
            size_t offset = (static_cast<size_t>(y) * size + x) * 4u;
            if (mask[y * size + x] != 0) {
                pixels[offset] = 0xFFu;
                pixels[offset + 1] = 0xFFu;
                pixels[offset + 2] = 0xFFu;
                pixels[offset + 3] = 0xFFu;
            } else {
                bool bordered = false;
                uint32_t nyStart = (y > 0) ? (y - 1) : 0;
                uint32_t nyEnd = std::min<uint32_t>(size, y + 2);
                uint32_t nxStart = (x > 0) ? (x - 1) : 0;
                uint32_t nxEnd = std::min<uint32_t>(size, x + 2);
                for (uint32_t ny = nyStart; ny < nyEnd && !bordered; ny++) {
                    for (uint32_t nx = nxStart; nx < nxEnd; nx++) {
                        if (mask[ny * size + nx] != 0) {
                            bordered = true;
                            break;
                        }
                    }
                }
                if (bordered) {
                    pixels[offset] = 0x10u;
                    pixels[offset + 1] = 0x10u;
                    pixels[offset + 2] = 0x10u;
                    pixels[offset + 3] = 0xFFu;
                }
            }
        }
    }
    return pixels;
}

std::vector<uint8_t> ProceduralMouseRgba(uint32_t size)
{
    double scale = static_cast<double>(size) / 32.0;
    std::vector<std::pair<double, double>> vertices = {
        {3.0 * scale, 2.0 * scale},
        {3.0 * scale, 24.0 * scale},
        {9.0 * scale, 19.0 * scale},
        {13.0 * scale, 28.0 * scale},
        {16.0 * scale, 27.0 * scale},
        {12.0 * scale, 18.0 * scale},
        {20.0 * scale, 18.0 * scale},
    };
    return RenderOutlinedRgba(size, [&vertices](uint32_t x, uint32_t y) {
        return PointInPolygon(static_cast<double>(x) + 0.5, static_cast<double>(y) + 0.5, vertices);
    });
}

std::vector<uint8_t> ProceduralCrosshairRgba(uint32_t size)
{
    double center = static_cast<double>(size - 1u) / 2.0;
    double scale = static_cast<double>(size) / 32.0;
    return RenderOutlinedRgba(size, [center, scale](uint32_t x, uint32_t y) {
        double dx = static_cast<double>(x) - center;
        double dy = static_cast<double>(y) - center;
        double distance = std::hypot(dx, dy);
        bool ring = (8.4 * scale <= distance && distance <= 10.3 * scale);
        bool vertical = (std::fabs(dx) <= 0.85 * scale && 3.5 * scale <= std::fabs(dy) &&
                         std::fabs(dy) <= 13.5 * scale);
        bool horizontal = (std::fabs(dy) <= 0.85 * scale && 3.5 * scale <= std::fabs(dx) &&
                           std::fabs(dx) <= 13.5 * scale);
        bool dot = (distance <= 1.25 * scale);
        return ring || vertical || horizontal || dot;
    });
}

struct CanonicalPathMaps {
    std::map<std::string, std::string> fileMap;
    std::map<std::string, std::string> dirMap;
};

const CanonicalPathMaps &GetCanonicalPathMaps()
{
    static const CanonicalPathMaps maps = []() {
        CanonicalPathMaps m;
        for (const std::string &relPath : RequiredGameFiles()) {
            m.fileMap[ToLowerAscii(relPath)] = relPath;
            size_t slash = relPath.find('/');
            while (slash != std::string::npos) {
                std::string prefix = relPath.substr(0, slash);
                std::string lowerPrefix = ToLowerAscii(prefix);
                if (m.dirMap.find(lowerPrefix) == m.dirMap.end())
                    m.dirMap[lowerPrefix] = prefix;
                slash = relPath.find('/', slash + 1);
            }
        }
        return m;
    }();
    return maps;
}

bool IsArchivePath(const std::string &lowerPath)
{
    return lowerPath == "models/gta3.img" || lowerPath == "models/gta_int.img" ||
           lowerPath == "models/cutscene.img" || lowerPath == "models/player.img";
}

bool IsOptionalLanguagePath(const std::string &lowerPath)
{
    return lowerPath == "text/french.gxt" || lowerPath == "text/german.gxt" ||
           lowerPath == "text/italian.gxt" || lowerPath == "text/spanish.gxt";
}

}  // namespace

bool IsPlainDictionaryOutput(const std::string &outputPath)
{
    std::string lower = ToLowerAscii(outputPath);
    return lower == "models/fonts.txd" || lower == "models/generic/vehicle.txd" ||
           lower == "models/particle.txd";
}

std::string TargetPathForDiscTxd(const std::string &discPath)
{
    std::string upper = ToUpperAscii(discPath);
    if (upper == "MODELS/EFFECTS.TXD")
        return "models/effectsPC.txd";
    if (upper == "MODELS/PS2BTNS.TXD")
        return "models/pcbtns.txd";
    if (upper == kLoadsCsDisc || upper == kLoadsUkDisc)
        return kLoadsCsOutput;
    if (StartsWith(upper, "MODELS/TXD/LD_") && EndsWith(upper, ".TXD")) {
        std::string stem = upper.substr(11, upper.size() - 15);
        return "models/txd/" + stem + ".txd";
    }
    return ToLowerAscii(upper);
}

bool PlanLooseDictionaries(const std::vector<std::string> &discPaths,
                           std::vector<LooseManifestEntry> *plan,
                           std::string *err)
{
    if (plan == nullptr) {
        SetError(err, "output plan pointer is null");
        return false;
    }
    plan->clear();

    std::set<std::string> sortedUpper;
    for (const std::string &path : discPaths)
        sortedUpper.insert(ToUpperAscii(path));

    bool hasLoadsCs = sortedUpper.find(kLoadsCsDisc) != sortedUpper.end();
    bool hasLoadsUk = sortedUpper.find(kLoadsUkDisc) != sortedUpper.end();
    if (!hasLoadsCs && !hasLoadsUk) {
        SetError(err, std::string("disc lacks ") + kLoadsCsDisc + " and " + kLoadsUkDisc);
        return false;
    }

    std::map<std::string, std::string> seenOutputs;
    auto addJob = [&](LooseManifestEntry entry) -> bool {
        std::string key = ToLowerAscii(entry.outputPath);
        auto existing = seenOutputs.find(key);
        if (existing != seenOutputs.end()) {
            plan->clear();
            SetError(err, "loose output path collision for " + entry.outputPath + ": " +
                              existing->second + " and " + entry.sourcePath);
            return false;
        }
        seenOutputs[key] = entry.sourcePath;
        plan->push_back(std::move(entry));
        return true;
    };

    for (const std::string &discPath : sortedUpper) {
        if (!StartsWith(discPath, "MODELS/") || !EndsWith(discPath, ".TXD"))
            continue;
        if (discPath == kLoadsUkDisc && hasLoadsCs)
            continue;

        LooseManifestEntry entry;
        entry.kind = LooseJobKind::DiscTxd;
        entry.origin = "converted";
        entry.sourcePath = discPath;
        entry.outputPath = TargetPathForDiscTxd(discPath);
        entry.plain32 = IsPlainDictionaryOutput(entry.outputPath);
        if (discPath == kLoadsUkDisc)
            entry.renames.emplace_back("loadscuk", "loadsc0");
        if (discPath == "MODELS/PS2BTNS.TXD") {
            for (const char *req : kRequiredButtonNames)
                entry.requiredNames.emplace_back(req);
        }
        if (!addJob(std::move(entry)))
            return false;
    }

    LooseManifestEntry grass;
    grass.kind = LooseJobKind::Grass;
    grass.origin = "derived";
    grass.sourcePath = "MODELS/PARTICLE.TXD+MODELS/GTA3.IMG";
    grass.outputPath = kGrassOutput;
    grass.plain32 = false;
    if (!addJob(std::move(grass)))
        return false;

    LooseManifestEntry frontend;
    frontend.kind = LooseJobKind::FrontendPc;
    frontend.origin = "generated";
    frontend.sourcePath = "procedural";
    frontend.outputPath = kFrontendPcOutput;
    frontend.plain32 = true;
    if (!addJob(std::move(frontend)))
        return false;
    return true;
}

bool IsDirectCopyDiscFile(const std::string &discPath)
{
    std::string upper = ToUpperAscii(discPath);
    if (upper == "STREAM.INI")
        return true;
    if (StartsWith(upper, "ANIM/"))
        return true;
    if (StartsWith(upper, "DATA/"))
        return true;
    if (StartsWith(upper, "MODELS/COLL/"))
        return true;
    if (upper == "MODELS/EFFECTS.FXP")
        return true;
    if (StartsWith(upper, "MODELS/GRASS/") && EndsWith(upper, ".DFF"))
        return true;
    if (StartsWith(upper, "MODELS/GENERIC/") && EndsWith(upper, ".DFF"))
        return true;
    return false;
}

std::string CanonicalDirectCopyOutputPath(const std::string &discPath)
{
    const CanonicalPathMaps &maps = GetCanonicalPathMaps();
    std::string lower = ToLowerAscii(discPath);
    auto fileIt = maps.fileMap.find(lower);
    if (fileIt != maps.fileMap.end())
        return fileIt->second;

    // Reuse mixed-case parent folder names so case-sensitive filesystems stay unified.
    size_t slash = lower.rfind('/');
    while (slash != std::string::npos) {
        std::string prefix = lower.substr(0, slash);
        auto dirIt = maps.dirMap.find(prefix);
        if (dirIt != maps.dirMap.end())
            return dirIt->second + lower.substr(slash);
        if (slash == 0)
            break;
        slash = lower.rfind('/', slash - 1);
    }
    return lower;
}

std::vector<DirectCopyEntry> PlanDirectCopyFiles(const std::vector<std::string> &discPaths)
{
    std::set<std::string> sortedUpper;
    for (const std::string &path : discPaths)
        sortedUpper.insert(ToUpperAscii(path));

    std::vector<DirectCopyEntry> entries;
    for (const std::string &discPath : sortedUpper) {
        if (!IsDirectCopyDiscFile(discPath))
            continue;
        DirectCopyEntry entry;
        entry.discPath = discPath;
        entry.outputPath = CanonicalDirectCopyOutputPath(discPath);
        entries.push_back(std::move(entry));
    }
    return entries;
}

const std::vector<std::string> &RequiredGameFiles()
{
    static const std::vector<std::string> files(
        kRequiredGameFiles, kRequiredGameFiles + (sizeof(kRequiredGameFiles) / sizeof(kRequiredGameFiles[0])));
    return files;
}

std::vector<RequiredFileAuditRow> AuditRequiredFiles(const std::vector<std::string> &discPaths,
                                                     const std::vector<std::string> &requiredPaths)
{
    std::set<std::string> upperFiles;
    for (const std::string &path : discPaths)
        upperFiles.insert(ToUpperAscii(path));

    std::vector<RequiredFileAuditRow> rows;
    rows.reserve(requiredPaths.size());
    for (const std::string &path : requiredPaths) {
        std::string lower = ToLowerAscii(path);
        std::string upper = ToUpperAscii(path);
        RequiredFileAuditRow row;
        row.path = path;

        if (lower == ToLowerAscii(kFrontendPcOutput)) {
            row.status = "generated_loose";
            row.detail = "procedural mouse + crosshair";
        } else if (lower == ToLowerAscii(kGrassOutput)) {
            if (upperFiles.count("MODELS/PARTICLE.TXD") && upperFiles.count("MODELS/GTA3.IMG")) {
                row.status = "derived_loose";
                row.detail = "MODELS/PARTICLE.TXD + MODELS/GTA3.IMG";
            } else {
                row.status = "missing";
                row.detail = "PARTICLE.TXD or GTA3.IMG absent";
            }
        } else if (lower == ToLowerAscii(kLoadsCsOutput)) {
            if (upperFiles.count(kLoadsCsDisc)) {
                row.status = "converted_loose";
                row.detail = kLoadsCsDisc;
            } else if (upperFiles.count(kLoadsUkDisc)) {
                row.status = "converted_loose";
                row.detail = std::string(kLoadsUkDisc) + " (loadscuk -> loadsc0)";
            } else {
                row.status = "missing";
                row.detail = "LOADSCS.TXD and LOADSUK.TXD absent";
            }
        } else if (lower == "models/effectspc.txd" || lower == "models/pcbtns.txd") {
            std::string discName = (lower == "models/effectspc.txd") ? "MODELS/EFFECTS.TXD" : "MODELS/PS2BTNS.TXD";
            if (upperFiles.count(discName)) {
                row.status = "converted_loose";
                row.detail = discName;
            } else {
                row.status = "missing";
                row.detail = discName + " absent";
            }
        } else if (EndsWith(lower, ".txd")) {
            if (upperFiles.count(upper)) {
                row.status = "converted_loose";
                row.detail = upper + (IsPlainDictionaryOutput(lower) ? " (plain 32-bit)" : " (palettised)");
            } else {
                row.status = "missing";
                row.detail = "texture dictionary absent";
            }
        } else if (IsArchivePath(lower)) {
            if (upperFiles.count(upper)) {
                row.status = "converted_archive";
                row.detail = upper;
            } else {
                row.status = "missing";
                row.detail = "archive absent";
            }
        } else if (upperFiles.count(upper)) {
            row.status = "disc_direct";
            row.detail = upper;
        } else if (StartsWith(lower, "audio/sfx/")) {
            std::string pak = upper + "01.PAK";
            if (upperFiles.count(pak)) {
                row.status = "absent_audio_pak";
                row.detail = pak + " (PS2 ADPCM SFX pack)";
            } else {
                row.status = "missing";
                row.detail = pak + " absent";
            }
        } else if (StartsWith(lower, "audio/streams/")) {
            std::string pak = upper + ".PAK";
            if (upperFiles.count(pak)) {
                row.status = "absent_audio_pak";
                row.detail = pak + " (PS2 ADPCM stream pack)";
            } else {
                row.status = "missing";
                row.detail = pak + " absent";
            }
        } else if (IsOptionalLanguagePath(lower)) {
            row.status = "absent_language";
            row.detail = "English only (TEXT/AMERICAN.GXT)";
        } else {
            row.status = "missing";
            row.detail = "absent from disc";
        }
        rows.push_back(std::move(row));
    }
    return rows;
}

bool ConvertLooseTxdBytes(const uint8_t *data,
                          size_t size,
                          const LooseTxdOptions &options,
                          std::vector<uint8_t> *out,
                          LooseTxdReport *report,
                          std::string *err)
{
    if (out == nullptr) {
        SetError(err, "output buffer is null");
        return false;
    }
    out->clear();

    std::string callbackErr;
    bool callbackFailed = false;
    if (options.convertTxd) {
        std::vector<uint8_t> converted;
        if (options.convertTxd(data, size, options.plain32, &converted, &callbackErr)) {
            LooseTxdReport localReport;
            if (!PostProcessD3d9Txd(converted, options.renames, options.requiredNames, &localReport, err))
                return false;
            *out = std::move(converted);
            if (report != nullptr)
                *report = localReport;
            return true;
        }
        callbackFailed = true;
    }

    std::vector<DecodedTexture> items;
    uint32_t version = 0;
    std::string fallbackErr;
    if (!ReadLooseDictionary(data, size, &items, &version, &fallbackErr)) {
        if (callbackFailed && !callbackErr.empty() && !fallbackErr.empty() &&
            callbackErr != fallbackErr) {
            SetError(err, callbackErr + "; fallback failed: " + fallbackErr);
        } else if (!fallbackErr.empty()) {
            SetError(err, fallbackErr);
        } else {
            SetError(err, callbackErr);
        }
        return false;
    }

    LooseTxdReport localReport;
    if (!options.renames.empty()) {
        std::set<std::string> presentLower;
        for (const DecodedTexture &item : items)
            presentLower.insert(ToLowerAscii(item.name));
        std::map<std::string, std::string> lowerRenames;
        if (!BuildValidatedRenames(options.renames, presentLower, &lowerRenames, err))
            return false;
        for (DecodedTexture &item : items) {
            auto it = lowerRenames.find(ToLowerAscii(item.name));
            if (it != lowerRenames.end()) {
                item.name = it->second;
                localReport.texturesRenamed++;
            }
        }
    }

    if (!options.requiredNames.empty()) {
        std::set<std::string> present;
        for (const DecodedTexture &item : items)
            present.insert(ToLowerAscii(item.name));
        std::string missing;
        for (const std::string &req : options.requiredNames) {
            if (present.find(ToLowerAscii(req)) == present.end()) {
                if (!missing.empty())
                    missing += ", ";
                missing += req;
            }
        }
        if (!missing.empty()) {
            SetError(err, "dictionary lacks required textures: " + missing);
            return false;
        }
    }

    PackD3d9Dictionary(items, version, options.plain32, out, &localReport);
    if (report != nullptr)
        *report = localReport;
    return true;
}

bool ConvertLooseTxdBytes(const uint8_t *data,
                          size_t size,
                          bool plain32,
                          std::vector<uint8_t> *out,
                          std::string *err,
                          const ConvertTxdFn &convertTxd)
{
    LooseTxdOptions options;
    options.plain32 = plain32;
    options.convertTxd = convertTxd;
    return ConvertLooseTxdBytes(data, size, options, out, nullptr, err);
}

bool BuildGrassPlantTxd(const uint8_t *particleTxd,
                        size_t particleSize,
                        const uint8_t *groundTxd,
                        size_t groundSize,
                        std::vector<uint8_t> *out,
                        LooseTxdReport *report,
                        std::string *err,
                        bool plain32)
{
    if (out == nullptr) {
        SetError(err, "output buffer is null");
        return false;
    }
    std::vector<DecodedTexture> particleItems;
    uint32_t version = 0;
    if (!ReadLooseDictionary(particleTxd, particleSize, &particleItems, &version, err))
        return false;

    std::map<std::string, const DecodedTexture *> byName;
    for (const DecodedTexture &item : particleItems)
        byName[ToLowerAscii(item.name)] = &item;

    static const std::pair<const char *, const char *> kGrassStrips[2] = {
        {"txgrassbig0", "txgrass0"},
        {"txgrassbig1", "txgrass1"},
    };

    std::vector<DecodedTexture> grassTextures;
    grassTextures.reserve(9);
    for (const auto &stripSpec : kGrassStrips) {
        auto it = byName.find(stripSpec.first);
        if (it == byName.end()) {
            SetError(err, std::string("PARTICLE.TXD lacks ") + stripSpec.first);
            return false;
        }
        if (!SliceGrassStrip(*it->second, stripSpec.second, &grassTextures, err))
            return false;
    }

    DecodedTexture ground;
    bool found = false;
    if (!ExtractGrassGroundTexture(groundTxd, groundSize, &ground, &found, err))
        return false;
    if (!found) {
        SetError(err, "gras07Si was not found in ground dictionary");
        return false;
    }
    grassTextures.push_back(std::move(ground));

    LooseTxdReport localReport;
    PackD3d9Dictionary(grassTextures, version, plain32, out, &localReport);
    if (report != nullptr)
        *report = localReport;
    return true;
}

bool BuildGrassPlantTxd(const uint8_t *particleTxd,
                        size_t particleSize,
                        const ReadArchiveEntryFn &readGta3Entry,
                        std::vector<uint8_t> *out,
                        LooseTxdReport *report,
                        std::string *err,
                        bool plain32)
{
    if (!readGta3Entry) {
        SetError(err, "missing GTA3.IMG entry reader callback");
        return false;
    }
    if (out == nullptr) {
        SetError(err, "output buffer is null");
        return false;
    }

    std::vector<DecodedTexture> particleItems;
    uint32_t version = 0;
    if (!ReadLooseDictionary(particleTxd, particleSize, &particleItems, &version, err))
        return false;

    std::map<std::string, const DecodedTexture *> byName;
    for (const DecodedTexture &item : particleItems)
        byName[ToLowerAscii(item.name)] = &item;

    static const std::pair<const char *, const char *> kGrassStrips[2] = {
        {"txgrassbig0", "txgrass0"},
        {"txgrassbig1", "txgrass1"},
    };

    std::vector<DecodedTexture> grassTextures;
    grassTextures.reserve(9);
    for (const auto &stripSpec : kGrassStrips) {
        auto it = byName.find(stripSpec.first);
        if (it == byName.end()) {
            SetError(err, std::string("PARTICLE.TXD lacks ") + stripSpec.first);
            return false;
        }
        if (!SliceGrassStrip(*it->second, stripSpec.second, &grassTextures, err))
            return false;
    }

    bool foundGround = false;
    DecodedTexture ground;
    for (const char *candidate : kGrassGroundTxds) {
        std::vector<uint8_t> candidateBytes;
        bool entryExists = false;
        if (!readGta3Entry(candidate, &candidateBytes, &entryExists, err))
            return false;
        if (!entryExists)
            continue;
        if (!ExtractGrassGroundTexture(candidateBytes.empty() ? nullptr : candidateBytes.data(), candidateBytes.size(),
                                       &ground, &foundGround, err)) {
            return false;
        }
        if (foundGround)
            break;
    }
    if (!foundGround) {
        SetError(err, "gras07Si was not found in GTA3.IMG");
        return false;
    }
    grassTextures.push_back(std::move(ground));

    LooseTxdReport localReport;
    PackD3d9Dictionary(grassTextures, version, plain32, out, &localReport);
    if (report != nullptr)
        *report = localReport;
    return true;
}

bool BuildFrontendPcTxd(std::vector<uint8_t> *out,
                        LooseTxdReport *report,
                        uint32_t rwVersion,
                        std::string *err)
{
    if (out == nullptr) {
        SetError(err, "output buffer is null");
        return false;
    }
    DecodedTexture mouse;
    mouse.name = "mouse";
    mouse.filtering = kFrontendPcFiltering;
    mouse.width = kFrontendPcSize;
    mouse.height = kFrontendPcSize;
    mouse.depth = 32;
    mouse.hasPalette = false;
    mouse.levels.push_back(ProceduralMouseRgba(kFrontendPcSize));

    DecodedTexture crosshair;
    crosshair.name = "crosshair";
    crosshair.filtering = kFrontendPcFiltering;
    crosshair.width = kFrontendPcSize;
    crosshair.height = kFrontendPcSize;
    crosshair.depth = 32;
    crosshair.hasPalette = false;
    crosshair.levels.push_back(ProceduralCrosshairRgba(kFrontendPcSize));

    std::vector<DecodedTexture> items;
    items.push_back(std::move(mouse));
    items.push_back(std::move(crosshair));

    LooseTxdReport localReport;
    PackD3d9Dictionary(items, rwVersion, true, out, &localReport);
    if (report != nullptr)
        *report = localReport;
    return true;
}

bool ExecuteLoosePlan(const std::vector<std::string> &discPaths,
                      const ReadDiscFileFn &readDiscFile,
                      const ReadArchiveEntryFn &readGta3Entry,
                      const WriteOutputFileFn &writeOutputFile,
                      LooseRunResult *result,
                      const ConvertTxdFn &convertTxd,
                      std::string *err)
{
    if (!readDiscFile || !writeOutputFile) {
        SetError(err, "missing disc read or output write callback");
        return false;
    }
    std::vector<LooseManifestEntry> plan;
    if (!PlanLooseDictionaries(discPaths, &plan, err))
        return false;

    LooseRunResult localResult;
    for (const LooseManifestEntry &job : plan) {
        std::vector<uint8_t> outputBytes;
        LooseTxdReport report;
        std::string jobErr;
        bool ok = false;

        if (job.kind == LooseJobKind::DiscTxd) {
            std::vector<uint8_t> discBytes;
            if (readDiscFile(job.sourcePath, &discBytes, &jobErr)) {
                LooseTxdOptions options;
                options.plain32 = job.plain32;
                options.renames = job.renames;
                options.requiredNames = job.requiredNames;
                options.convertTxd = convertTxd;
                ok = ConvertLooseTxdBytes(discBytes.empty() ? nullptr : discBytes.data(), discBytes.size(), options,
                                          &outputBytes, &report, &jobErr);
            }
        } else if (job.kind == LooseJobKind::Grass) {
            std::vector<uint8_t> particleBytes;
            if (readDiscFile("MODELS/PARTICLE.TXD", &particleBytes, &jobErr)) {
                ok = BuildGrassPlantTxd(particleBytes.empty() ? nullptr : particleBytes.data(), particleBytes.size(),
                                        readGta3Entry, &outputBytes, &report, &jobErr, job.plain32);
            }
        } else if (job.kind == LooseJobKind::FrontendPc) {
            ok = BuildFrontendPcTxd(&outputBytes, &report, kDefaultRwVersion, &jobErr);
        }

        if (!ok) {
            localResult.failures.push_back(LooseRunFailure{job.outputPath, jobErr});
            continue;
        }
        std::string writeErr;
        if (!writeOutputFile(job.outputPath, outputBytes.empty() ? nullptr : outputBytes.data(), outputBytes.size(),
                             &writeErr)) {
            if (writeErr.empty())
                writeErr = "failed writing " + job.outputPath;
            localResult.failures.push_back(LooseRunFailure{job.outputPath, writeErr});
            SetError(err, writeErr);
            if (result != nullptr)
                *result = std::move(localResult);
            return false;
        }
        LooseRunRow row;
        row.origin = job.origin;
        row.byteSize = outputBytes.size();
        row.outputPath = job.outputPath;
        row.sourcePath = job.sourcePath;
        row.report = report;
        localResult.rows.push_back(std::move(row));
    }

    bool allSucceeded = localResult.failures.empty();
    if (!allSucceeded) {
        std::string summary = "failed converting " + localResult.failures.front().outputPath + ": " +
                              localResult.failures.front().reason;
        if (localResult.failures.size() > 1) {
            summary += " (+" + std::to_string(localResult.failures.size() - 1) + " more)";
        }
        SetError(err, summary);
    }
    if (result != nullptr)
        *result = std::move(localResult);
    return allSucceeded;
}

}  // namespace Ps2
