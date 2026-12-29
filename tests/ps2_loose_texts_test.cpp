#include "ps2/ps2_loose.h"
#include "ps2/ps2_texts.h"

#include <stdint.h>
#include <stdio.h>

#include <algorithm>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace {

int gFailures = 0;

#define CHECK(cond)                                                                                                    \
    do {                                                                                                               \
        if (!(cond)) {                                                                                                 \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond);                                   \
            gFailures++;                                                                                               \
        }                                                                                                              \
    } while (0)

using Bytes = std::vector<uint8_t>;

uint16_t ReadLe16(const uint8_t *p)
{
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t ReadLe32(const uint8_t *p)
{
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

void PutLe16(Bytes &out, uint16_t v)
{
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
}

void PutLe32(Bytes &out, uint32_t v)
{
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
}

void PutLe64(Bytes &out, uint64_t v)
{
    PutLe32(out, static_cast<uint32_t>(v & 0xFFFFFFFFu));
    PutLe32(out, static_cast<uint32_t>(v >> 32));
}

void AppendBytes(Bytes &dst, const Bytes &src)
{
    dst.insert(dst.end(), src.begin(), src.end());
}

Bytes MakeBytes(const std::string &s)
{
    return Bytes(s.begin(), s.end());
}

size_t BoundedStrLen(const char *s, size_t maxLen)
{
    size_t len = 0;
    while (len < maxLen && s[len] != '\0')
        ++len;
    return len;
}

// Synthetic RenderWare PS2 TXD builder matching port/3ds/tests/test_ps2_world.py.
Bytes MakeRwChunk(uint32_t kind, const Bytes &payload, uint32_t version = 0x1803FFFFu)
{
    Bytes out;
    out.reserve(12 + payload.size());
    PutLe32(out, kind);
    PutLe32(out, static_cast<uint32_t>(payload.size()));
    PutLe32(out, version);
    AppendBytes(out, payload);
    return out;
}

Bytes MakeUpload(uint32_t across, uint32_t down, const Bytes &payload)
{
    Bytes out;
    out.resize(16, 0);
    PutLe64(out, 0);
    PutLe64(out, 0x50u);
    PutLe64(out, static_cast<uint64_t>(across) | (static_cast<uint64_t>(down) << 32));
    PutLe64(out, 0x52u);
    PutLe64(out, 0);
    PutLe64(out, 0x53u);
    PutLe32(out, static_cast<uint32_t>(payload.size() / 16u));
    out.resize(80, 0);
    AppendBytes(out, payload);
    return out;
}

Bytes ToBlocks(const Bytes &rows, uint32_t width, uint32_t height)
{
    static const int kInside[8] = {0, 16, 2, 18, 17, 1, 19, 3};
    static const int kRowShift[4] = {0, 1, -1, 0};
    Bytes out(width * height, 0);
    for (uint32_t y = 0; y < height; y++) {
        uint32_t odd = y & 1u;
        int targetRow = static_cast<int>(y) + kRowShift[y & 3u];
        for (uint32_t x = 0; x < width; x++) {
            uint32_t column = x / 4u;
            int shift = ((y / 4u) & 1u) ? ((column & 1u) ? -4 : 4) : 0;
            uint32_t target = static_cast<uint32_t>(targetRow) * width + static_cast<uint32_t>(static_cast<int>(x) + shift);
            uint32_t src = static_cast<uint32_t>(kInside[(column & 3u) + 4u * odd]) + ((x * 4u) & 15u) +
                           (x / 16u) * 32u + (y - odd) * width;
            out[src] = rows[target];
        }
    }
    return out;
}

Bytes JoinNibbles(const Bytes &indices)
{
    Bytes out;
    out.reserve(indices.size() / 2);
    for (size_t i = 0; i + 1 < indices.size(); i += 2)
        out.push_back(static_cast<uint8_t>((indices[i] & 0x0Fu) | ((indices[i + 1] & 0x0Fu) << 4)));
    return out;
}

Bytes MakeGreyPalette(uint32_t depth, uint8_t (*alphaFn)(size_t))
{
    size_t count = (depth == 4) ? 16 : 256;
    Bytes out;
    out.reserve(count * 4);
    for (size_t i = 0; i < count; i++) {
        size_t index = (depth == 8) ? ((i & ~size_t(0x18)) | ((i & 8u) << 1) | ((i & 16u) >> 1)) : i;
        uint8_t grey = static_cast<uint8_t>(index & 0xFFu);
        uint8_t alpha = alphaFn ? alphaFn(index) : 128u;
        out.push_back(grey);
        out.push_back(grey);
        out.push_back(grey);
        out.push_back(alpha);
    }
    return out;
}

Bytes MakeDiscTexture(const std::string &name,
                      uint32_t width,
                      uint32_t height,
                      uint32_t depth,
                      const Bytes &rows,
                      const Bytes &palette = Bytes(),
                      uint32_t filtering = 0x1106u)
{
    Bytes texels;
    if (depth == 32) {
        texels = MakeUpload(width, height, rows);
    } else {
        Bytes blocks = ToBlocks(rows, width, height);
        texels = MakeUpload(width / 2, height / 2, depth == 4 ? JoinNibbles(blocks) : blocks);
    }

    Bytes colours;
    if (depth <= 8) {
        colours = MakeUpload(depth == 4 ? 8 : 16, depth == 4 ? 2 : 16, palette);
    }

    Bytes head;
    PutLe32(head, width);
    PutLe32(head, height);
    PutLe32(head, depth);
    PutLe32(head, 0x20000u);
    head.resize(48, 0);
    PutLe32(head, static_cast<uint32_t>(texels.size()));
    PutLe32(head, static_cast<uint32_t>(colours.size()));
    PutLe32(head, 0);
    PutLe32(head, 0);

    Bytes pixels = texels;
    AppendBytes(pixels, colours);

    Bytes bodyPayload;
    AppendBytes(bodyPayload, MakeRwChunk(1, head));
    AppendBytes(bodyPayload, MakeRwChunk(1, pixels));

    Bytes platPayload = {'P', 'S', '2', '\0'};
    PutLe32(platPayload, filtering);

    Bytes namePayload(name.begin(), name.end());
    size_t paddedLen = 4u * (name.size() / 4u + 1u);
    namePayload.resize(paddedLen, 0);
    Bytes maskPayload(4, 0);

    Bytes nativePayload;
    AppendBytes(nativePayload, MakeRwChunk(1, platPayload));
    AppendBytes(nativePayload, MakeRwChunk(2, namePayload));
    AppendBytes(nativePayload, MakeRwChunk(2, maskPayload));
    AppendBytes(nativePayload, MakeRwChunk(1, bodyPayload));
    AppendBytes(nativePayload, MakeRwChunk(3, Bytes()));
    return MakeRwChunk(0x15u, nativePayload);
}

Bytes MakePaddedSingleLevelTexture(const std::string &name,
                                   uint32_t width,
                                   uint32_t height,
                                   uint32_t depth,
                                   const Bytes &rows,
                                   const Bytes &palette,
                                   size_t extraBytes)
{
    Bytes blocks = ToBlocks(rows, width, height);
    Bytes texels = MakeUpload(width / 2, height / 2, depth == 4 ? JoinNibbles(blocks) : blocks);
    texels.push_back(0);
    texels.push_back(0);
    texels.push_back(0);
    texels.push_back(0);
    for (size_t i = 1; i < extraBytes / 4; i++) {
        texels.push_back(0);
        texels.push_back(0);
        texels.push_back(0);
        texels.push_back(0xFFu);
    }
    Bytes colours = MakeUpload(depth == 4 ? 8 : 16, depth == 4 ? 2 : 16, palette);

    Bytes head;
    PutLe32(head, width);
    PutLe32(head, height);
    PutLe32(head, depth);
    PutLe32(head, 0x20000u);
    head.resize(48, 0);
    PutLe32(head, static_cast<uint32_t>(texels.size()));
    PutLe32(head, static_cast<uint32_t>(colours.size()));
    PutLe32(head, 0);
    PutLe32(head, 0);

    Bytes pixels = texels;
    AppendBytes(pixels, colours);

    Bytes bodyPayload;
    AppendBytes(bodyPayload, MakeRwChunk(1, head));
    AppendBytes(bodyPayload, MakeRwChunk(1, pixels));

    Bytes platPayload = {'P', 'S', '2', '\0'};
    PutLe32(platPayload, 0x1106u);

    Bytes namePayload(name.begin(), name.end());
    namePayload.resize(4u * (name.size() / 4u + 1u), 0);

    Bytes nativePayload;
    AppendBytes(nativePayload, MakeRwChunk(1, platPayload));
    AppendBytes(nativePayload, MakeRwChunk(2, namePayload));
    AppendBytes(nativePayload, MakeRwChunk(2, Bytes(4, 0)));
    AppendBytes(nativePayload, MakeRwChunk(1, bodyPayload));
    AppendBytes(nativePayload, MakeRwChunk(3, Bytes()));
    return MakeRwChunk(0x15u, nativePayload);
}

Bytes MakeDiscDictionary(const std::vector<Bytes> &textures, uint32_t version = 0x1803FFFFu)
{
    Bytes info;
    PutLe16(info, static_cast<uint16_t>(textures.size()));
    PutLe16(info, 0);
    Bytes payload;
    AppendBytes(payload, MakeRwChunk(1, info, version));
    for (const Bytes &tex : textures)
        AppendBytes(payload, tex);
    AppendBytes(payload, MakeRwChunk(3, Bytes(), version));
    return MakeRwChunk(0x16u, payload, version);
}

Bytes BuildGrassStrip(const std::string &name, const uint8_t sliceIndices[4])
{
    const uint32_t width = 16;
    const uint32_t panelHeight = 16;
    Bytes rows;
    rows.reserve(width * panelHeight * 4);
    for (int s = 0; s < 4; s++)
        rows.insert(rows.end(), width * panelHeight, sliceIndices[s]);
    Bytes pal = MakeGreyPalette(8, [](size_t idx) -> uint8_t { return (idx % 2) ? 64u : 128u; });
    return MakeDiscTexture(name, width, panelHeight * 4, 8, rows, pal);
}

struct ParsedPcTexture {
    uint32_t platform = 0;
    uint32_t filtering = 0;
    std::string name;
    std::string mask;
    uint32_t raster = 0;
    uint32_t format = 0;
    uint16_t width = 0;
    uint16_t height = 0;
    uint8_t depth = 0;
    uint8_t mipCount = 0;
    uint8_t rasterType = 0;
    uint8_t flags = 0;
    Bytes palette;
    std::vector<Bytes> levels;
};

std::vector<ParsedPcTexture> ParsePcTxd(const Bytes &data)
{
    std::vector<ParsedPcTexture> out;
    CHECK(data.size() >= 12);
    if (data.size() < 12)
        return out;
    CHECK(ReadLe32(data.data()) == 0x16u);
    size_t dictEnd = 12 + ReadLe32(data.data() + 4);
    CHECK(dictEnd <= data.size());

    size_t pos = 12;
    while (pos + 12 <= dictEnd) {
        uint32_t kind = ReadLe32(data.data() + pos);
        uint32_t size = ReadLe32(data.data() + pos + 4);
        size_t payload = pos + 12;
        CHECK(size <= dictEnd - payload);
        if (size > dictEnd - payload)
            break;
        if (kind == 0x15u) {
            size_t subPos = payload;
            size_t subEnd = payload + size;
            while (subPos + 12 <= subEnd) {
                uint32_t subKind = ReadLe32(data.data() + subPos);
                uint32_t subSize = ReadLe32(data.data() + subPos + 4);
                CHECK(subSize <= subEnd - subPos - 12);
                if (subSize > subEnd - subPos - 12)
                    break;
                if (subKind == 1u) {
                    const uint8_t *p = data.data() + subPos + 12;
                    CHECK(subSize >= 88);
                    if (subSize < 88)
                        break;
                    ParsedPcTexture t;
                    t.platform = ReadLe32(p);
                    t.filtering = ReadLe32(p + 4);
                    t.name = std::string(reinterpret_cast<const char *>(p + 8),
                                         BoundedStrLen(reinterpret_cast<const char *>(p + 8), 32));
                    t.mask = std::string(reinterpret_cast<const char *>(p + 40),
                                         BoundedStrLen(reinterpret_cast<const char *>(p + 40), 32));
                    t.raster = ReadLe32(p + 72);
                    t.format = ReadLe32(p + 76);
                    t.width = ReadLe16(p + 80);
                    t.height = ReadLe16(p + 82);
                    t.depth = p[84];
                    t.mipCount = p[85];
                    t.rasterType = p[86];
                    t.flags = p[87];
                    size_t off = 88;
                    size_t palBytes = (t.depth == 4) ? 128 : (t.depth == 8 ? 1024 : 0);
                    CHECK(off + palBytes <= subSize);
                    if (off + palBytes > subSize)
                        break;
                    if (palBytes > 0) {
                        t.palette.assign(p + off, p + off + palBytes);
                        off += palBytes;
                    }
                    for (uint8_t m = 0; m < t.mipCount; m++) {
                        CHECK(off + 4 <= subSize);
                        if (off + 4 > subSize)
                            break;
                        uint32_t lvlLen = ReadLe32(p + off);
                        off += 4;
                        CHECK(lvlLen <= subSize - off);
                        if (lvlLen > subSize - off)
                            break;
                        t.levels.emplace_back(p + off, p + off + lvlLen);
                        off += lvlLen;
                    }
                    out.push_back(std::move(t));
                    break;
                }
                subPos += 12 + subSize;
            }
        }
        pos = payload + size;
    }
    return out;
}

std::map<std::string, Bytes> BuildMinimalDiscFiles(bool pal, Bytes *outGras07Txd)
{
    Bytes pal4 = MakeGreyPalette(4, [](size_t idx) -> uint8_t { return idx == 1 ? 64u : 128u; });
    Bytes pal8 = MakeGreyPalette(8, [](size_t idx) -> uint8_t { return idx == 2 ? 96u : 128u; });
    Bytes whiteFontPal;
    for (int i = 0; i < 16; i++) {
        whiteFontPal.push_back(255);
        whiteFontPal.push_back(255);
        whiteFontPal.push_back(255);
        whiteFontPal.push_back(i == 0 ? 0 : 128);
    }

    Bytes fontRows(256, 0);
    for (int y = 0; y < 16; y++) {
        for (int x = 0; x < 16; x++)
            fontRows[y * 16 + x] = static_cast<uint8_t>((x + y) & 1);
    }

    Bytes rgba32;
    for (int i = 0; i < 64; i++) {
        rgba32.push_back(10);
        rgba32.push_back(20);
        rgba32.push_back(30);
        rgba32.push_back(128);
    }

    uint8_t strip0[4] = {10, 20, 30, 40};
    uint8_t strip1[4] = {51, 61, 71, 80};

    std::vector<Bytes> loadTexs;
    Bytes grey8 = MakeGreyPalette(8, nullptr);
    for (int i = 0; i < 15; i++) {
        std::string nm = (i == 0 && pal) ? "loadscuk" : ("loadsc" + std::to_string(i));
        loadTexs.push_back(MakeDiscTexture(nm, 16, 16, 8, Bytes(256, static_cast<uint8_t>(i)), grey8));
    }

    *outGras07Txd = MakeDiscDictionary({
        MakeDiscTexture("gras07Si", 32, 16, 8, Bytes(32 * 16, 2), pal8),
    });

    std::map<std::string, Bytes> files;
    files["MODELS/FONTS.TXD"] = MakeDiscDictionary({
        MakeDiscTexture("font1", 16, 16, 4, fontRows, whiteFontPal),
        MakeDiscTexture("font2", 16, 16, 4, fontRows, whiteFontPal),
    });
    files["MODELS/HUD.TXD"] = MakeDiscDictionary({MakeDiscTexture("radardisc", 16, 16, 4, Bytes(256, 0), pal4)});
    files["MODELS/GENERIC/VEHICLE.TXD"] =
        MakeDiscDictionary({MakeDiscTexture("plateback1", 16, 16, 8, Bytes(256, 0), pal8)});
    files["MODELS/FRONTEN1.TXD"] = MakeDiscDictionary({MakeDiscTexture("arrow", 16, 16, 4, Bytes(256, 1), pal4)});
    files["MODELS/FRONTEN2.TXD"] = MakeDiscDictionary({MakeDiscTexture("back2", 16, 16, 4, Bytes(256, 0), pal4)});
    files["MODELS/FRONTEN3.TXD"] = MakeDiscDictionary({MakeDiscTexture("back8_top", 16, 16, 4, Bytes(256, 0), pal4)});
    files["MODELS/EFFECTS.TXD"] = MakeDiscDictionary({
        MakeDiscTexture("smoke5", 16, 16, 4, Bytes(256, 1), pal4),
        MakeDiscTexture("fireball6", 16, 16, 8, Bytes(256, 2), pal8),
        MakeDiscTexture("pointlight", 8, 8, 32, rgba32),
    });
    files["MODELS/PS2BTNS.TXD"] = MakeDiscDictionary({
        MakeDiscTexture("up", 16, 16, 4, Bytes(256, 1), pal4),
        MakeDiscTexture("down", 16, 16, 4, Bytes(256, 1), pal4),
        MakeDiscTexture("left", 16, 16, 4, Bytes(256, 1), pal4),
        MakeDiscTexture("right", 16, 16, 4, Bytes(256, 1), pal4),
        MakeDiscTexture("Circle", 16, 16, 8, Bytes(256, 2), pal8),
    });
    files["MODELS/PARTICLE.TXD"] = MakeDiscDictionary({
        MakeDiscTexture("cloud1", 16, 16, 8, Bytes(256, 2), pal8),
        BuildGrassStrip("txgrassbig0", strip0),
        BuildGrassStrip("txgrassbig1", strip1),
    });
    files["MODELS/GTA3.IMG"] = MakeBytes("img");
    files["MODELS/TXD/LD_OTB.TXD"] = MakeDiscDictionary({
        MakeDiscTexture("hrs1", 16, 16, 4, Bytes(256, 0), pal4),
        MakePaddedSingleLevelTexture("blue", 32, 4, 4, Bytes(128, 3), pal4, 128),
    });
    files[pal ? "MODELS/TXD/LOADSUK.TXD" : "MODELS/TXD/LOADSCS.TXD"] = MakeDiscDictionary(loadTexs);
    files["AUDIO/SFX/GENRL01.PAK"] = MakeBytes("sfx");
    files["AUDIO/STREAMS/AA.PAK"] = MakeBytes("stream");
    files["TEXT/AMERICAN.GXT"] = MakeBytes("gxt");
    files["DATA/GTA.DAT"] = MakeBytes("dat");
    if (pal) {
        files["TEXT/FRENCH.GXT"] = MakeBytes("gxt");
        files["TEXT/GERMAN.GXT"] = MakeBytes("gxt");
        files["TEXT/ITALIAN.GXT"] = MakeBytes("gxt");
        files["TEXT/SPANISH.GXT"] = MakeBytes("gxt");
    }
    return files;
}

void TestEffectsPreservesMixedDepths()
{
    Bytes gras07;
    auto files = BuildMinimalDiscFiles(false, &gras07);
    const Bytes &effectsRaw = files["MODELS/EFFECTS.TXD"];
    Bytes converted;
    Ps2::LooseTxdReport report;
    std::string err;
    Ps2::LooseTxdOptions opts;
    opts.plain32 = false;
    CHECK(Ps2::ConvertLooseTxdBytes(effectsRaw.data(), effectsRaw.size(), opts, &converted, &report, &err));
    CHECK(report.textures == 3);
    CHECK(report.textures4Bit == 1);
    CHECK(report.textures8Bit == 1);
    CHECK(report.textures32Bit == 1);
    auto parsed = ParsePcTxd(converted);
    CHECK(parsed.size() == 3);
    std::map<std::string, ParsedPcTexture> byName;
    for (auto &t : parsed)
        byName[t.name] = t;
    CHECK(byName["smoke5"].depth == 4);
    CHECK(byName["fireball6"].depth == 8);
    CHECK(byName["pointlight"].depth == 32);
    CHECK(byName["pointlight"].levels[0].size() >= 4);
    CHECK(byName["pointlight"].levels[0][0] == 30);
    CHECK(byName["pointlight"].levels[0][1] == 20);
    CHECK(byName["pointlight"].levels[0][2] == 10);
    CHECK(byName["pointlight"].levels[0][3] == 255);
}

void TestPs2BtnsRequiredNames()
{
    Bytes gras07;
    auto files = BuildMinimalDiscFiles(false, &gras07);
    const Bytes &btnsRaw = files["MODELS/PS2BTNS.TXD"];

    Ps2::LooseTxdOptions opts;
    opts.requiredNames = {"up", "down", "left", "right"};
    Bytes converted;
    std::string err;
    CHECK(Ps2::ConvertLooseTxdBytes(btnsRaw.data(), btnsRaw.size(), opts, &converted, nullptr, &err));
    auto parsed = ParsePcTxd(converted);
    CHECK(parsed.size() == 5);
    CHECK(parsed[0].name == "up");
    CHECK(parsed[1].name == "down");
    CHECK(parsed[2].name == "left");
    CHECK(parsed[3].name == "right");
    CHECK(parsed[4].name == "Circle");

    Bytes incomplete = MakeDiscDictionary({
        MakeDiscTexture("up", 16, 16, 4, Bytes(256, 0), MakeGreyPalette(4, nullptr)),
    });
    CHECK(!Ps2::ConvertLooseTxdBytes(incomplete.data(), incomplete.size(), opts, &converted, nullptr, &err));
}

void TestGrassSlicesAndGras07Si()
{
    Bytes gras07;
    auto files = BuildMinimalDiscFiles(false, &gras07);
    const Bytes &particle = files["MODELS/PARTICLE.TXD"];

    Bytes plantBytes;
    Ps2::LooseTxdReport report;
    std::string err;
    CHECK(Ps2::BuildGrassPlantTxd(particle.data(), particle.size(), gras07.data(), gras07.size(), &plantBytes, &report,
                                  &err));
    CHECK(report.textures == 9);
    auto parsed = ParsePcTxd(plantBytes);
    CHECK(parsed.size() == 9);

    std::map<std::string, ParsedPcTexture> byName;
    for (const auto &t : parsed)
        byName[t.name] = t;

    const std::pair<const char *, uint8_t> expected[8] = {
        {"txgrass0_0", 10}, {"txgrass0_1", 20}, {"txgrass0_2", 30}, {"txgrass0_3", 40},
        {"txgrass1_0", 51}, {"txgrass1_1", 61}, {"txgrass1_2", 71}, {"txgrass1_3", 80},
    };
    for (const auto &spec : expected) {
        CHECK(byName.count(spec.first) == 1);
        const ParsedPcTexture &t = byName[spec.first];
        CHECK(t.width == 16 && t.height == 16 && t.depth == 8);
        CHECK(t.levels.size() == 1);
        CHECK(t.levels[0] == Bytes(256, spec.second));
        CHECK(((t.flags & 1u) != 0) == ((spec.second % 2) != 0));
    }
    CHECK(byName.count("gras07Si") == 1);
    CHECK(byName["gras07Si"].width == 32 && byName["gras07Si"].height == 16 && byName["gras07Si"].depth == 8);
    CHECK(byName["gras07Si"].levels[0] == Bytes(32 * 16, 2));

    // Verify gta_proc_rushes.txd fallback callback and missing ground rejection.
    auto readRushes = [&](const std::string &entryName, Bytes *out, bool *found, std::string *) -> bool {
        if (entryName == "gta_proc_rushes.txd") {
            *out = gras07;
            *found = true;
        } else {
            *found = false;
        }
        return true;
    };
    Bytes fallbackPlant;
    CHECK(Ps2::BuildGrassPlantTxd(particle.data(), particle.size(), readRushes, &fallbackPlant, nullptr, &err));
    CHECK(fallbackPlant == plantBytes);

    auto readEmpty = [](const std::string &, Bytes *, bool *found, std::string *) -> bool {
        *found = false;
        return true;
    };
    CHECK(!Ps2::BuildGrassPlantTxd(particle.data(), particle.size(), readEmpty, &fallbackPlant, nullptr, &err));
}

void TestProceduralFrontendPc()
{
    Bytes data;
    Ps2::LooseTxdReport report;
    std::string err;
    CHECK(Ps2::BuildFrontendPcTxd(&data, &report, Ps2::kDefaultRwVersion, &err));
    CHECK(data.size() <= 0x3000u);
    CHECK(report.textures == 2);
    CHECK(report.textures32Bit == 2);
    CHECK(report.texturesWithAlpha == 2);

    auto parsed = ParsePcTxd(data);
    CHECK(parsed.size() == 2);
    CHECK(parsed[0].name == "mouse");
    CHECK(parsed[1].name == "crosshair");
    for (const auto &tex : parsed) {
        CHECK(tex.width == 32 && tex.height == 32 && tex.depth == 32);
        CHECK(tex.platform == 9u);
        CHECK(tex.raster == 0x0500u);
        CHECK(tex.format == 21u);
        CHECK(tex.flags == 1u);
        CHECK(tex.palette.empty());
        CHECK(tex.levels.size() == 1 && tex.levels[0].size() == 32 * 32 * 4);
        bool hasClear = false, hasBorder = false, hasWhite = false;
        const Bytes &px = tex.levels[0];
        for (size_t i = 0; i < px.size(); i += 4) {
            if (px[i] == 0 && px[i + 1] == 0 && px[i + 2] == 0 && px[i + 3] == 0)
                hasClear = true;
            if (px[i] == 16 && px[i + 1] == 16 && px[i + 2] == 16 && px[i + 3] == 255)
                hasBorder = true;
            if (px[i] == 255 && px[i + 1] == 255 && px[i + 2] == 255 && px[i + 3] == 255)
                hasWhite = true;
        }
        CHECK(hasClear && hasBorder && hasWhite);
    }
}

void TestTrailingPaddingToleranceAndRejection()
{
    Bytes pal4 = MakeGreyPalette(4, nullptr);
    Bytes padded = MakeDiscDictionary({MakePaddedSingleLevelTexture("blue", 32, 4, 4, Bytes(128, 3), pal4, 128)});
    Bytes converted;
    std::string err;
    CHECK(Ps2::ConvertLooseTxdBytes(padded.data(), padded.size(), false, &converted, &err));
    auto parsed = ParsePcTxd(converted);
    CHECK(parsed.size() == 1);
    CHECK(parsed[0].name == "blue");
    CHECK(parsed[0].levels.size() == 1);
    CHECK(parsed[0].levels[0] == JoinNibbles(Bytes(128, 3)));

    // Two valid GIF uploads without RASTER_MIPMAP must still be rejected.
    Bytes u1 = MakeUpload(16, 16, ToBlocks(Bytes(1024, 0), 32, 32));
    Bytes u2 = MakeUpload(8, 8, ToBlocks(Bytes(256, 0), 16, 16));
    Bytes twoUploads = u1;
    AppendBytes(twoUploads, u2);
    Bytes colours = MakeUpload(16, 16, MakeGreyPalette(8, nullptr));

    Bytes head;
    PutLe32(head, 32);
    PutLe32(head, 32);
    PutLe32(head, 8);
    PutLe32(head, 0x20000u);
    head.resize(48, 0);
    PutLe32(head, static_cast<uint32_t>(twoUploads.size()));
    PutLe32(head, static_cast<uint32_t>(colours.size()));
    PutLe32(head, 0);
    PutLe32(head, 0);

    Bytes pixels = twoUploads;
    AppendBytes(pixels, colours);
    Bytes bodyPayload;
    AppendBytes(bodyPayload, MakeRwChunk(1, head));
    AppendBytes(bodyPayload, MakeRwChunk(1, pixels));
    Bytes plat = {'P', 'S', '2', '\0'};
    PutLe32(plat, 0x1106u);
    Bytes nativePayload;
    AppendBytes(nativePayload, MakeRwChunk(1, plat));
    AppendBytes(nativePayload, MakeRwChunk(2, Bytes{'b', 'a', 'd', '\0'}));
    AppendBytes(nativePayload, MakeRwChunk(2, Bytes(4, 0)));
    AppendBytes(nativePayload, MakeRwChunk(1, bodyPayload));
    AppendBytes(nativePayload, MakeRwChunk(3, Bytes()));
    Bytes bogus = MakeDiscDictionary({MakeRwChunk(0x15u, nativePayload)});

    CHECK(!Ps2::ConvertLooseTxdBytes(bogus.data(), bogus.size(), false, &converted, &err));

    // Short 4-bit palette uploads (fewer than 16 entries) zero-pad to 128 bytes in D3D9 output.
    Bytes shortPal(48, 0);
    for (size_t i = 0; i < 12; i++) {
        shortPal[4 * i] = static_cast<uint8_t>(i * 20);
        shortPal[4 * i + 1] = static_cast<uint8_t>(i * 20);
        shortPal[4 * i + 2] = static_cast<uint8_t>(i * 20);
        shortPal[4 * i + 3] = 128u;
    }
    Bytes shortPalDict = MakeDiscDictionary({MakeDiscTexture("shortpal", 16, 16, 4, Bytes(256, 1), shortPal)});
    CHECK(Ps2::ConvertLooseTxdBytes(shortPalDict.data(), shortPalDict.size(), false, &converted, &err));
    auto parsedShort = ParsePcTxd(converted);
    CHECK(parsedShort.size() == 1);
    CHECK(parsedShort[0].palette.size() == 128u);
    CHECK(parsedShort[0].palette[4] == 20u && parsedShort[0].palette[7] == 255u);
    CHECK(parsedShort[0].palette[48] == 0u && parsedShort[0].palette[127] == 0u);
}

void TestUsaAndPalPlanAndExecution()
{
    for (int palInt = 0; palInt < 2; palInt++) {
        bool pal = (palInt == 1);
        Bytes gras07;
        auto files = BuildMinimalDiscFiles(pal, &gras07);
        std::vector<std::string> discPaths;
        for (const auto &kv : files)
            discPaths.push_back(kv.first);

        std::map<std::string, Bytes> outputs;
        auto readDisc = [&](const std::string &path, Bytes *out, std::string *err) -> bool {
            auto it = files.find(path);
            if (it == files.end()) {
                if (err)
                    *err = "missing " + path;
                return false;
            }
            *out = it->second;
            return true;
        };
        auto readGta3 = [&](const std::string &entry, Bytes *out, bool *found, std::string *) -> bool {
            if (entry == "gta_procflowers.txd") {
                *out = gras07;
                *found = true;
            } else {
                *found = false;
            }
            return true;
        };
        auto writeOut = [&](const std::string &rel, const uint8_t *data, size_t size, std::string *) -> bool {
            outputs[rel].assign(data, data + size);
            return true;
        };

        Ps2::LooseRunResult result;
        std::string err;
        CHECK(Ps2::ExecuteLoosePlan(discPaths, readDisc, readGta3, writeOut, &result, nullptr, &err));
        CHECK(result.failures.empty());

        const char *plainRels[4] = {
            "models/fonts.txd",
            "models/particle.txd",
            "models/generic/vehicle.txd",
            "models/fronten_pc.txd",
        };
        for (const char *rel : plainRels) {
            CHECK(outputs.count(rel) == 1);
            auto parsed = ParsePcTxd(outputs[rel]);
            CHECK(!parsed.empty());
            for (const auto &tex : parsed) {
                CHECK(tex.depth == 32);
                CHECK(tex.palette.empty());
            }
        }

        CHECK(outputs.count("models/effectsPC.txd") == 1);
        CHECK(ParsePcTxd(outputs["models/effectsPC.txd"]).size() == 3);
        CHECK(outputs.count("models/txd/LOADSCS.txd") == 1);
        auto loads = ParsePcTxd(outputs["models/txd/LOADSCS.txd"]);
        CHECK(loads.size() == 15);
        for (size_t i = 0; i < 15; i++)
            CHECK(loads[i].name == "loadsc" + std::to_string(i));
        CHECK(outputs.count("models/txd/loadsuk.txd") == 0);

        size_t renamedCount = 0;
        for (const auto &row : result.rows) {
            if (row.outputPath == "models/txd/LOADSCS.txd")
                renamedCount = row.report.texturesRenamed;
        }
        CHECK(renamedCount == (pal ? 1u : 0u));

        // Verify external ConvertTxdFn callback composes identically (including fallback on LD_OTB).
        std::map<std::string, Bytes> cbOutputs;
        size_t cbInvocations = 0;
        Ps2::ConvertTxdFn callback = [&](const uint8_t *d, size_t s, bool p32, Bytes *out, std::string *e) -> bool {
            cbInvocations++;
            // Simulate a strict external converter rejecting padded LD_OTB.TXD.
            if (s == files["MODELS/TXD/LD_OTB.TXD"].size() &&
                std::memcmp(d, files["MODELS/TXD/LD_OTB.TXD"].data(), s) == 0) {
                if (e)
                    *e = "strict decoder rejected trailing padding";
                return false;
            }
            return Ps2::ConvertLooseTxdBytes(d, s, p32, out, e);
        };
        auto writeCb = [&](const std::string &rel, const uint8_t *data, size_t size, std::string *) -> bool {
            cbOutputs[rel].assign(data, data + size);
            return true;
        };
        Ps2::LooseRunResult cbResult;
        CHECK(Ps2::ExecuteLoosePlan(discPaths, readDisc, readGta3, writeCb, &cbResult, callback, &err));
        CHECK(cbInvocations > 0);
        CHECK(cbOutputs == outputs);
    }

    // Disc lacking both LOADSCS.TXD and LOADSUK.TXD must be refused.
    std::vector<Ps2::LooseManifestEntry> plan;
    std::string err;
    CHECK(!Ps2::PlanLooseDictionaries({"MODELS/HUD.TXD"}, &plan, &err));
}

void TestDirectCopyAndAuditRequiredFiles()
{
    CHECK(Ps2::IsDirectCopyDiscFile("STREAM.INI"));
    CHECK(Ps2::IsDirectCopyDiscFile("ANIM/PED.IFP"));
    CHECK(Ps2::IsDirectCopyDiscFile("DATA/GTA.DAT"));
    CHECK(Ps2::IsDirectCopyDiscFile("MODELS/COLL/PEDS.COL"));
    CHECK(Ps2::IsDirectCopyDiscFile("MODELS/EFFECTS.FXP"));
    CHECK(Ps2::IsDirectCopyDiscFile("MODELS/GRASS/GRASS0_1.DFF"));
    CHECK(Ps2::IsDirectCopyDiscFile("MODELS/GENERIC/ARROW.DFF"));
    CHECK(!Ps2::IsDirectCopyDiscFile("MODELS/HUD.TXD"));
    CHECK(!Ps2::IsDirectCopyDiscFile("MODELS/GTA3.IMG"));

    CHECK(Ps2::CanonicalDirectCopyOutputPath("DATA/DECISION/ALLOWED/COP.PED") == "data/Decision/Allowed/Cop.ped");
    CHECK(Ps2::CanonicalDirectCopyOutputPath("DATA/DECISION/ALLOWED/M_STEAL.PED") ==
          "data/Decision/Allowed/m_steal.ped");
    CHECK(Ps2::CanonicalDirectCopyOutputPath("DATA/PATHS/ROADBLOX.DAT") == "data/Paths/ROADBLOX.DAT");
    CHECK(Ps2::CanonicalDirectCopyOutputPath("DATA/MAPS/LA/LAWN.IDE") == "data/maps/LA/LaWn.ide");
    CHECK(Ps2::RequiredGameFiles().size() == 212u);

    Bytes gras07;
    auto usaFiles = BuildMinimalDiscFiles(false, &gras07);
    auto palFiles = BuildMinimalDiscFiles(true, &gras07);
    std::vector<std::string> usaPaths, palPaths;
    for (const auto &kv : usaFiles)
        usaPaths.push_back(kv.first);
    for (const auto &kv : palFiles)
        palPaths.push_back(kv.first);

    std::vector<std::string> sample = {
        "data/gta.dat",
        "models/gta3.img",
        "models/fonts.txd",
        "models/effectsPC.txd",
        "models/pcbtns.txd",
        "models/grass/plant1.txd",
        "models/fronten_pc.txd",
        "models/txd/LOADSCS.txd",
        "audio/sfx/GENRL",
        "audio/streams/AA",
        "text/american.gxt",
        "text/french.gxt",
        "data/nonexistent.dat",
    };

    auto usaAuditRows = Ps2::AuditRequiredFiles(usaPaths, sample);
    auto palAuditRows = Ps2::AuditRequiredFiles(palPaths, sample);
    std::map<std::string, Ps2::RequiredFileAuditRow> usaAudit, palAudit;
    for (const auto &r : usaAuditRows)
        usaAudit[r.path] = r;
    for (const auto &r : palAuditRows)
        palAudit[r.path] = r;

    CHECK(usaAudit["data/gta.dat"].status == "disc_direct");
    CHECK(usaAudit["models/gta3.img"].status == "converted_archive");
    CHECK(usaAudit["models/fonts.txd"].status == "converted_loose");
    CHECK(usaAudit["models/fonts.txd"].detail.find("plain 32-bit") != std::string::npos);
    CHECK(usaAudit["models/effectsPC.txd"].detail == "MODELS/EFFECTS.TXD");
    CHECK(usaAudit["models/pcbtns.txd"].detail == "MODELS/PS2BTNS.TXD");
    CHECK(usaAudit["models/grass/plant1.txd"].status == "derived_loose");
    CHECK(usaAudit["models/fronten_pc.txd"].status == "generated_loose");
    CHECK(usaAudit["models/txd/LOADSCS.txd"].detail == "MODELS/TXD/LOADSCS.TXD");
    CHECK(palAudit["models/txd/LOADSCS.txd"].detail == "MODELS/TXD/LOADSUK.TXD (loadscuk -> loadsc0)");
    CHECK(usaAudit["audio/sfx/GENRL"].status == "absent_audio_pak");
    CHECK(usaAudit["audio/streams/AA"].status == "absent_audio_pak");
    CHECK(usaAudit["text/american.gxt"].status == "disc_direct");
    CHECK(usaAudit["text/french.gxt"].status == "absent_language");
    CHECK(palAudit["text/french.gxt"].status == "disc_direct");
    CHECK(usaAudit["data/nonexistent.dat"].status == "missing");
}

void TestGxtRoundTripAndEfigsAccents()
{
    const std::string spUtf8 = "\302\277Listo para acci\303\263n y se\303\261al? \302\241S\303\255!";
    const std::string deUtf8 = "Gr\303\266\303\237e: Pr\303\274fung \303\274ber Stra\303\237e";
    const std::string frUtf8 = "R\303\251glage d\303\251j\303\240 contr\303\264l\303\251 \303\240 c\303\264t\303\251";
    const std::string itUtf8 = "Qualit\303\240 pi\303\271 citt\303\240 e perch\303\251";

    Bytes spEnc, deEnc, frEnc, itEnc;
    std::string err;
    CHECK(Ps2::EncodeGxtText(spUtf8, &spEnc, &err));
    CHECK(Ps2::EncodeGxtText(deUtf8, &deEnc, &err));
    CHECK(Ps2::EncodeGxtText(frUtf8, &frEnc, &err));
    CHECK(Ps2::EncodeGxtText(itUtf8, &itEnc, &err));

    Ps2::GxtArchive archive;
    Ps2::GxtTable sub2;
    sub2.name = "SUB2";
    sub2.entries[Ps2::GxtHash("Z_KEY")] = spEnc;
    sub2.entries[Ps2::GxtHash("A_KEY")] = deEnc;

    Ps2::GxtTable mainTbl;
    mainTbl.name = "MAIN";
    mainTbl.entries[Ps2::GxtHash("KEY_FR")] = frEnc;
    mainTbl.entries[Ps2::GxtHash("KEY_IT")] = itEnc;
    mainTbl.entries[Ps2::GxtHash("KEY_EN")] = MakeBytes("Synthetic menu entry 100%");

    Ps2::GxtTable miss1;
    miss1.name = "MISS1";
    miss1.entries[Ps2::GxtHash("M_ONE")] = MakeBytes("~r~Alert~s~ ~1~ targets");
    miss1.entries[Ps2::GxtHash("M_TWO")] = MakeBytes("Zone ~a~ cleared");

    archive.tables.push_back(sub2);
    archive.tables.push_back(mainTbl);
    archive.tables.push_back(miss1);

    Bytes binary;
    CHECK(Ps2::WriteGxt(archive, &binary, &err));
    CHECK(binary.size() > 12);
    CHECK(ReadLe16(binary.data()) == 4u && ReadLe16(binary.data() + 2) == 8u);
    CHECK(std::memcmp(binary.data() + 4, "TABL", 4) == 0);
    CHECK(ReadLe32(binary.data() + 8) == 3u * 12u);

    std::vector<std::string> names;
    for (size_t i = 0; i < 3; i++) {
        const uint8_t *e = binary.data() + 12 + 12 * i;
        std::string nm(reinterpret_cast<const char *>(e),
                       BoundedStrLen(reinterpret_cast<const char *>(e), 8));
        uint32_t off = ReadLe32(e + 8);
        CHECK((off & 3u) == 0u);
        names.push_back(nm);

        size_t tkeyPos = (nm == "MAIN") ? off : (off + 8);
        CHECK(std::memcmp(binary.data() + tkeyPos, "TKEY", 4) == 0);
        uint32_t tkeySize = ReadLe32(binary.data() + tkeyPos + 4);
        uint32_t prev = 0;
        for (size_t k = 0; k < tkeySize; k += 8) {
            uint32_t crc = ReadLe32(binary.data() + tkeyPos + 8 + k + 4);
            if (k > 0)
                CHECK(prev < crc);
            prev = crc;
        }
    }
    CHECK(names.size() == 3 && names[0] == "MAIN" && names[1] == "SUB2" && names[2] == "MISS1");

    Ps2::GxtArchive parsed;
    CHECK(Ps2::ReadGxt(binary.data(), binary.size(), &parsed, &err));
    CHECK(parsed.header.size() == 4);
    CHECK(parsed.tables.size() == 3);
    CHECK(parsed.tables[0].name == "MAIN");
    CHECK(parsed.tables[1].name == "SUB2");
    CHECK(parsed.tables[2].name == "MISS1");
    CHECK(Ps2::DecodeGxtText(parsed.tables[0].entries[Ps2::GxtHash("KEY_FR")]) == frUtf8);
    CHECK(Ps2::DecodeGxtText(parsed.tables[1].entries[Ps2::GxtHash("A_KEY")]) == deUtf8);
    CHECK(Ps2::DecodeGxtText(parsed.tables[0].entries[Ps2::GxtHash("KEY_IT")]) == itUtf8);
    CHECK(Ps2::DecodeGxtText(parsed.tables[1].entries[Ps2::GxtHash("Z_KEY")]) == spUtf8);
}

void TestGxtEncodeAndStructureErrors()
{
    Bytes enc;
    std::string err;
    CHECK(!Ps2::EncodeGxtText("Euro \342\202\254 sign", &enc, &err));
    CHECK(!Ps2::EncodeGxtText("Smart quote \342\200\231", &enc, &err));

    Ps2::GxtArchive parsed;
    const uint8_t bad[3] = {'B', 'A', 'D'};
    CHECK(!Ps2::ReadGxt(bad, 3, &parsed, &err));

    Ps2::GxtArchive noMain;
    Ps2::GxtTable sub;
    sub.name = "SUB";
    sub.entries[1] = MakeBytes("no main");
    noMain.tables.push_back(sub);
    Bytes out;
    CHECK(!Ps2::WriteGxt(noMain, &out, &err));

    Ps2::GxtArchive embeddedNul;
    Ps2::GxtTable mainTbl;
    mainTbl.name = "MAIN";
    mainTbl.entries[1] = Bytes{'h', 'a', 's', '\0', 'n', 'u', 'l'};
    embeddedNul.tables.push_back(mainTbl);
    CHECK(!Ps2::WriteGxt(embeddedNul, &out, &err));

    // WriteGxt rejects invalid header sizes (non-empty and != 4).
    Ps2::GxtArchive badHdr;
    badHdr.header = {4, 0};
    Ps2::GxtTable okMain;
    okMain.name = "MAIN";
    okMain.entries[1] = MakeBytes("ok");
    badHdr.tables.push_back(okMain);
    CHECK(!Ps2::WriteGxt(badHdr, &out, &err));

    // ReadGxt rejects malformed TABL/TKEY/TDAT structures cleanly.
    Bytes validGxt;
    badHdr.header = {4, 0, 8, 0};
    CHECK(Ps2::WriteGxt(badHdr, &validGxt, &err));

    Bytes badTablMagic = validGxt;
    badTablMagic[4] = 'X';
    CHECK(!Ps2::ReadGxt(badTablMagic.data(), badTablMagic.size(), &parsed, &err));

    Bytes badTablSize = validGxt;
    badTablSize[8] = 5;  // Not a multiple of 12.
    CHECK(!Ps2::ReadGxt(badTablSize.data(), badTablSize.size(), &parsed, &err));

    Bytes truncGxt(validGxt.begin(), validGxt.begin() + 16);
    CHECK(!Ps2::ReadGxt(truncGxt.data(), truncGxt.size(), &parsed, &err));

    Bytes missingNul = validGxt;
    if (!missingNul.empty())
        missingNul.back() = 'Z';
    CHECK(!Ps2::ReadGxt(missingNul.data(), missingNul.size(), &parsed, &err));
}

void TestButtonTokenRemapping()
{
    Bytes all25 = MakeBytes(
        "Buttons: ~x~ ~X~ ~o~ ~O~ ~t~ ~T~ ~q~ ~Q~ ~u~ ~U~ ~d~ ~D~ ~<~ ~>~ ~k~ ~K~ ~m~ ~M~ ~A~ ~j~ ~J~ ~v~ ~V~ ~c~ ~C~");
    std::vector<std::pair<std::string, std::string>> reps;
    Bytes remapped = Ps2::RemapPs2Tokens("MAIN", 0x12345678u, all25, &reps);
    CHECK(reps.size() == 25u);
    CHECK(Ps2::FindPs2ButtonTokens(remapped).empty());
    auto actions = Ps2::FindActionTokens(remapped);
    CHECK(actions.size() == 25u);
    for (const std::string &act : actions)
        CHECK(Ps2::IsValidControllerAction(act));

    Bytes boat = MakeBytes("Throttle ~X~ and turn with ~J~.");
    Bytes boatOut = Ps2::RemapPs2Tokens("BOAT", 0x9A845154u, boat, &reps);
    CHECK(boatOut == MakeBytes("Throttle ~k~~VEHICLE_ACCELERATE~ and turn with ~k~~VEHICLE_HANDBRAKE~."));
    CHECK(reps.size() == 2);
    CHECK(reps[0].first == "~X~" && reps[0].second == "VEHICLE_ACCELERATE");
    CHECK(reps[1].first == "~J~" && reps[1].second == "VEHICLE_HANDBRAKE");

    Bytes dir = MakeBytes("~u~~d~~<~~>~ Move");
    Bytes dirOut = Ps2::RemapPs2Tokens("MAIN", 0xD5BD2E16u, dir, &reps);
    CHECK(dirOut == MakeBytes("~k~~GROUP_CONTROL_FWD~~k~~GROUP_CONTROL_BWD~~k~~CONVERSATION_NO~~k~~CONVERSATION_YES~ Move"));

    Bytes wuzi = MakeBytes("~<~ yes ~>~ no");
    Bytes wuziOut = Ps2::RemapPs2Tokens("WUZI1", 0x3EDE7380u, wuzi, &reps);
    CHECK(wuziOut == MakeBytes("~k~~CONVERSATION_YES~ yes ~k~~CONVERSATION_NO~ no"));

    Bytes preserve = MakeBytes("~z~~r~Zone ~a~ score ~1~~n~Press ~A~~s~ or ~K~~w~ now");
    Bytes preserveOut = Ps2::RemapPs2Tokens("MAIN", 0xAABBCCDDu, preserve, &reps);
    CHECK(preserveOut == MakeBytes("~z~~r~Zone ~a~ score ~1~~n~Press ~k~~VEHICLE_HORN~~s~ or ~k~~PED_ANSWER_PHONE~~w~ now"));
    CHECK(reps.size() == 2);
    CHECK(Ps2::FindPs2ButtonTokens(preserveOut).empty());

    // Idempotency.
    Bytes raw = MakeBytes("Hold ~M~ or ~V~ and tap ~K~ or ~o~.");
    Bytes once = Ps2::RemapPs2Tokens("MAIN", 0x7410FDEAu, raw, &reps);
    CHECK(reps.size() == 4);
    Bytes twice = Ps2::RemapPs2Tokens("MAIN", 0x7410FDEAu, once, &reps);
    CHECK(once == twice);
    CHECK(reps.empty());
    CHECK(Ps2::FindPs2ButtonTokens(twice).empty());

    // Uppercase ~K~~ACTION~ is detected as leftover before normalization and normalized to ~k~~ACTION~.
    Bytes upperKAction = MakeBytes("Hold ~K~~PED_SPRINT~ and tap ~k~~PED_FIREWEAPON~.");
    auto beforeLeftover = Ps2::FindPs2ButtonTokens(upperKAction);
    CHECK(beforeLeftover.size() == 1 && beforeLeftover[0] == "~K~");

    Bytes normalized = Ps2::RemapPs2Tokens("MAIN", 0x11223344u, upperKAction, &reps);
    CHECK(normalized == MakeBytes("Hold ~k~~PED_SPRINT~ and tap ~k~~PED_FIREWEAPON~."));
    CHECK(reps.size() == 1 && reps[0].first == "~K~" && reps[0].second == "PED_SPRINT");
    CHECK(Ps2::FindPs2ButtonTokens(normalized).empty());

    Bytes normalizedAgain = Ps2::RemapPs2Tokens("MAIN", 0x11223344u, normalized, &reps);
    CHECK(normalizedAgain == normalized);
    CHECK(reps.empty());
}

void TestPortTextsAndInjection()
{
    const auto &entries = Ps2::PortTextEntries();
    CHECK(entries.size() == 139u);
    std::set<uint32_t> hashes;
    for (const auto &e : entries) {
        uint32_t h = Ps2::GxtHash(e.key);
        CHECK(hashes.insert(h).second);
    }

    for (const std::string &lang : Ps2::SupportedGxtLanguages()) {
        std::map<std::string, std::pair<uint32_t, Bytes>> encoded;
        std::string err;
        CHECK(Ps2::PortTextsForLanguage(lang, &encoded, &err));
        CHECK(encoded.size() == entries.size());
        for (const auto &kv : encoded) {
            CHECK(Ps2::FindPs2ButtonTokens(kv.second.second).empty());
            if (kv.first == "FEC_NMN" || kv.first == "FEC_FNC" || kv.first == "FEC_JBO") {
                std::string s(kv.second.second.begin(), kv.second.second.end());
                CHECK(s.find("~1~") != std::string::npos);
            }
        }
    }

    uint32_t existingHash = Ps2::GxtHash("FET_OPT");
    Bytes customExisting = MakeBytes("Existing Disc Label");
    Ps2::GxtArchive srcArchive;
    Ps2::GxtTable mainTbl;
    mainTbl.name = "MAIN";
    mainTbl.entries[existingHash] = customExisting;
    mainTbl.entries[Ps2::GxtHash("PROMPT1")] = MakeBytes("Tap ~x~ and ~A~ near ~a~.");
    srcArchive.tables.push_back(mainTbl);
    Bytes srcBytes;
    std::string err;
    CHECK(Ps2::WriteGxt(srcArchive, &srcBytes, &err));

    Bytes converted;
    Ps2::GxtConvertStats stats;
    CHECK(Ps2::ConvertGxt(srcBytes.data(), srcBytes.size(), "FRENCH", &converted, &stats, &err));
    CHECK(stats.leftoverPs2Tokens.empty());
    CHECK(stats.remappedCount == 1);
    CHECK(stats.injectedCount == entries.size() - 1);
    CHECK(stats.preservedExistingKeys.size() == 1 && stats.preservedExistingKeys[0] == "FET_OPT");

    Ps2::GxtArchive parsed;
    CHECK(Ps2::ReadGxt(converted.data(), converted.size(), &parsed, &err));
    CHECK(parsed.tables[0].entries[existingHash] == customExisting);
    CHECK(parsed.tables[0].entries[Ps2::GxtHash("PROMPT1")] ==
          MakeBytes("Tap ~k~~PED_SPRINT~ and ~k~~VEHICLE_HORN~ near ~a~."));

    // Second conversion is an exact no-op.
    Bytes convertedAgain;
    Ps2::GxtConvertStats statsAgain;
    CHECK(Ps2::ConvertGxt(converted.data(), converted.size(), "FRENCH", &convertedAgain, &statsAgain, &err));
    CHECK(statsAgain.remappedCount == 0);
    CHECK(statsAgain.injectedCount == 0);
    CHECK(statsAgain.leftoverPs2Tokens.empty());
    CHECK(converted == convertedAgain);
}

void TestConvertDiscTextsCallbacks()
{
    Ps2::GxtArchive sample;
    Ps2::GxtTable mainTbl;
    mainTbl.name = "MAIN";
    mainTbl.entries[Ps2::GxtHash("H1")] = MakeBytes("~t~ Exit and ~x~ Go");
    Ps2::GxtTable boatTbl;
    boatTbl.name = "BOAT";
    boatTbl.entries[0x9A845154u] = MakeBytes("Throttle ~X~ turn ~J~");
    sample.tables.push_back(mainTbl);
    sample.tables.push_back(boatTbl);
    Bytes sampleBytes;
    std::string err;
    CHECK(Ps2::WriteGxt(sample, &sampleBytes, &err));

    std::vector<std::string> palDisc = {
        "TEXT/AMERICAN.GXT",
        "TEXT/FRENCH.GXT",
        "TEXT/GERMAN.GXT",
        "TEXT/ITALIAN.GXT",
        "TEXT/SPANISH.GXT",
    };
    CHECK(Ps2::DetectDiscLanguages(palDisc).size() == 5u);

    std::map<std::string, Bytes> outFiles;
    auto readFn = [&](const std::string &, Bytes *out, std::string *) -> bool {
        *out = sampleBytes;
        return true;
    };
    auto writeFn = [&](const std::string &rel, const uint8_t *d, size_t s, std::string *) -> bool {
        outFiles[rel].assign(d, d + s);
        return true;
    };
    std::vector<Ps2::GxtConvertStats> results;
    CHECK(Ps2::ConvertDiscTexts(palDisc, readFn, writeFn, &results, &err));
    CHECK(results.size() == 5u);
    CHECK(outFiles.size() == 5u);
    CHECK(outFiles.count("text/american.gxt") == 1);
    CHECK(outFiles.count("text/spanish.gxt") == 1);

    std::string report = Ps2::FormatGxtReport("synthetic.iso", results);
    CHECK(report.find("=== FRENCH.GXT ===") != std::string::npos);
    CHECK(report.find("BOAT:9A845154") != std::string::npos);
    CHECK(report.find("Leftover PS2 tokens: 0") != std::string::npos);

    std::vector<std::string> usaDisc = {"TEXT/AMERICAN.GXT"};
    CHECK(Ps2::DetectDiscLanguages(usaDisc).size() == 1u);
}

void TestLooseTxdHardening()
{
    // Deeply nested RenderWare dictionaries exceed the recursion cap and fail cleanly.
    Bytes nested = MakeRwChunk(0x01u, Bytes(4, 0));
    for (unsigned i = 0; i < 65; ++i)
        nested = MakeRwChunk(0x16u, nested);
    Bytes out;
    Ps2::LooseTxdReport report;
    std::string err;
    Ps2::LooseTxdOptions opts;
    CHECK(!Ps2::ConvertLooseTxdBytes(nested.data(), nested.size(), opts, &out, &report, &err));
    CHECK(err.find("depth") != std::string::npos);

    // 32-bit texture whose width * height * 4 overflows 64-bit arithmetic is rejected cleanly.
    Bytes upload = MakeUpload(1, 1, Bytes(16, 0x7F));
    Bytes head;
    PutLe32(head, 0x80000001u);
    PutLe32(head, 0x80000001u);
    PutLe32(head, 32u);
    PutLe32(head, 0x20000u);
    head.resize(48, 0);
    PutLe32(head, static_cast<uint32_t>(upload.size()));
    PutLe32(head, 0u);
    Bytes body;
    AppendBytes(body, MakeRwChunk(0x01u, head));
    AppendBytes(body, MakeRwChunk(0x01u, upload));
    Bytes plat = MakeBytes("PS2");
    plat.push_back(0);
    PutLe32(plat, 0x1102u);
    Bytes nativePayload;
    AppendBytes(nativePayload, MakeRwChunk(0x01u, plat));
    AppendBytes(nativePayload, MakeRwChunk(0x02u, MakeBytes("ovf")));
    AppendBytes(nativePayload, MakeRwChunk(0x02u, Bytes{}));
    AppendBytes(nativePayload, MakeRwChunk(0x01u, body));
    AppendBytes(nativePayload, MakeRwChunk(0x03u, {}));
    Bytes dictPayload;
    Bytes dictHead;
    PutLe16(dictHead, 1u);
    PutLe16(dictHead, 2u);
    AppendBytes(dictPayload, MakeRwChunk(0x01u, dictHead));
    AppendBytes(dictPayload, MakeRwChunk(0x15u, nativePayload));
    AppendBytes(dictPayload, MakeRwChunk(0x03u, {}));
    Bytes overflowTxd = MakeRwChunk(0x16u, dictPayload);
    err.clear();
    CHECK(!Ps2::ConvertLooseTxdBytes(overflowTxd.data(), overflowTxd.size(), opts, &out, &report, &err));

    // Zero dimensions and non-STRUCT body sub-chunks are rejected cleanly.
    Bytes zeroDim = MakeDiscDictionary({MakeDiscTexture("zero", 0, 16, 32, Bytes(64, 0))});
    CHECK(!Ps2::ConvertLooseTxdBytes(zeroDim.data(), zeroDim.size(), opts, &out, &report, &err));
    {
        Bytes badBody;
        AppendBytes(badBody, MakeRwChunk(0x02u, Bytes(64, 0)));
        AppendBytes(badBody, MakeRwChunk(0x01u, Bytes(16, 0)));
        Bytes plat = {'P', 'S', '2', '\0'};
        PutLe32(plat, 0x1106u);
        Bytes nativePayload;
        AppendBytes(nativePayload, MakeRwChunk(0x01u, plat));
        AppendBytes(nativePayload, MakeRwChunk(0x02u, MakeBytes("bsub\0\0\0\0")));
        AppendBytes(nativePayload, MakeRwChunk(0x02u, Bytes(4, 0)));
        AppendBytes(nativePayload, MakeRwChunk(0x01u, badBody));
        AppendBytes(nativePayload, MakeRwChunk(0x03u, {}));
        Bytes badSub = MakeDiscDictionary({MakeRwChunk(0x15u, nativePayload)});
        CHECK(!Ps2::ConvertLooseTxdBytes(badSub.data(), badSub.size(), opts, &out, &report, &err));
    }

    // Preserves callback error context when both callback and built-in fallback fail.
    {
        Ps2::LooseTxdOptions cbOpts;
        cbOpts.convertTxd = [](const uint8_t *, size_t, bool, Bytes *, std::string *e) {
            if (e)
                *e = "callback-specific-reason";
            return false;
        };
        Bytes junk = MakeBytes("not a txd");
        err.clear();
        CHECK(!Ps2::ConvertLooseTxdBytes(junk.data(), junk.size(), cbOpts, &out, &report, &err));
        CHECK(err.find("callback-specific-reason") != std::string::npos);
    }

    // Rename target longer than 31 bytes truncates consistently in both TXD bytes and requiredNames check.
    {
        Bytes pal8 = MakeGreyPalette(8, nullptr);
        Bytes simple = MakeDiscDictionary({MakeDiscTexture("orig", 16, 16, 8, Bytes(256, 1), pal8)});
        const std::string longTarget(40, 'r');
        const std::string truncTarget(31, 'r');
        Ps2::LooseTxdOptions renOpts;
        renOpts.renames = {{"orig", longTarget}};
        renOpts.requiredNames = {truncTarget};
        CHECK(Ps2::ConvertLooseTxdBytes(simple.data(), simple.size(), renOpts, &out, &report, &err));
        auto parsed = ParsePcTxd(out);
        CHECK(parsed.size() == 1 && parsed[0].name == truncTarget);
    }

    // ExecuteLoosePlan reports failure details in both result and err when write fails.
    {
        Bytes gras07;
        auto files = BuildMinimalDiscFiles(false, &gras07);
        std::vector<std::string> discPaths;
        for (const auto &kv : files)
            discPaths.push_back(kv.first);
        auto readDisc = [&](const std::string &path, Bytes *dst, std::string *) -> bool {
            auto it = files.find(path);
            if (it == files.end())
                return false;
            *dst = it->second;
            return true;
        };
        auto readGta3 = [&](const std::string &entry, Bytes *dst, bool *found, std::string *) -> bool {
            *found = (entry == "gta_procflowers.txd");
            if (*found)
                *dst = gras07;
            return true;
        };
        auto failWrite = [](const std::string &, const uint8_t *, size_t, std::string *e) -> bool {
            if (e)
                *e = "disk full";
            return false;
        };
        Ps2::LooseRunResult failRes;
        std::string planErr;
        CHECK(!Ps2::ExecuteLoosePlan(discPaths, readDisc, readGta3, failWrite, &failRes, nullptr, &planErr));
        CHECK(!failRes.failures.empty());
        CHECK(planErr.find("disk full") != std::string::npos);
    }

    // Rename validation rejects missing sources, target collisions, embedded NULs, and output collisions.
    {
        Bytes pal8 = MakeGreyPalette(8, nullptr);
        Bytes twoTex = MakeDiscDictionary({MakeDiscTexture("one", 16, 16, 8, Bytes(256, 1), pal8),
                                           MakeDiscTexture("two", 16, 16, 8, Bytes(256, 2), pal8)});
        Ps2::LooseTxdOptions renOpts;
        renOpts.renames = {{"missing", "renamed"}};
        CHECK(!Ps2::ConvertLooseTxdBytes(twoTex.data(), twoTex.size(), renOpts, &out, &report, &err));
        renOpts.renames = {{"one", "two"}};
        CHECK(!Ps2::ConvertLooseTxdBytes(twoTex.data(), twoTex.size(), renOpts, &out, &report, &err));
        std::string nulTarget = "ab";
        nulTarget.push_back('\0');
        nulTarget.push_back('c');
        renOpts.renames = {{"one", nulTarget}};
        CHECK(!Ps2::ConvertLooseTxdBytes(twoTex.data(), twoTex.size(), renOpts, &out, &report, &err));

        std::vector<Ps2::LooseManifestEntry> plan;
        CHECK(!Ps2::PlanLooseDictionaries(
            {"MODELS/TXD/LOADSCS.TXD", "MODELS/EFFECTS.TXD", "MODELS/EFFECTSPC.TXD"}, &plan, &err));
    }

    // Unknown action tokens are preserved verbatim and flagged as leftovers; ~K~~X~ keeps working.
    {
        std::vector<std::pair<std::string, std::string>> reps;
        const std::string unk1 = "Press ~k~~UNKNOWN~ now";
        auto out1 = Ps2::RemapPs2Tokens("MAIN", 1u, reinterpret_cast<const uint8_t *>(unk1.data()),
                                        unk1.size(), &reps);
        CHECK(std::string(out1.begin(), out1.end()) == unk1);
        CHECK(reps.empty());
        auto left1 = Ps2::FindPs2ButtonTokens(out1);
        CHECK(left1.size() == 1 && left1[0] == "~k~~UNKNOWN~");

        const std::string unk2 = "Press ~K~~UNKNOWN~ now";
        auto out2 = Ps2::RemapPs2Tokens("MAIN", 1u, reinterpret_cast<const uint8_t *>(unk2.data()),
                                        unk2.size(), &reps);
        CHECK(std::string(out2.begin(), out2.end()) == unk2);
        auto left2 = Ps2::FindPs2ButtonTokens(out2);
        CHECK(left2.size() == 1 && left2[0] == "~K~~UNKNOWN~");

        const std::string unk3 = "Press ~k~~bad_act~ and ~K~~FOO-BAR~ and ~k~~X~";
        auto out3 = Ps2::RemapPs2Tokens("MAIN", 1u, reinterpret_cast<const uint8_t *>(unk3.data()),
                                        unk3.size(), &reps);
        CHECK(std::string(out3.begin(), out3.end()) == unk3);
        auto left3 = Ps2::FindPs2ButtonTokens(out3);
        CHECK(left3.size() == 3 && left3[0] == "~k~~bad_act~" && left3[1] == "~K~~FOO-BAR~" &&
              left3[2] == "~k~~X~");

        const std::string adj = "~K~~X~";
        auto outAdj = Ps2::RemapPs2Tokens("MAIN", 1u, reinterpret_cast<const uint8_t *>(adj.data()),
                                          adj.size(), &reps);
        CHECK(std::string(outAdj.begin(), outAdj.end()) == "~k~~PED_ANSWER_PHONE~~k~~PED_SPRINT~");
        CHECK(Ps2::FindPs2ButtonTokens(outAdj).empty());
    }

    // ReadGxt rejects duplicate TABL, duplicate TKEY, header/TABL overlap, and bad table names; WriteGxt caps entries.
    {
        auto buildGxtRaw = [](const std::vector<std::tuple<std::string, uint32_t, Bytes>> &tabs) {
            Bytes raw = {4, 0, 8, 0, 'T', 'A', 'B', 'L'};
            PutLe32(raw, static_cast<uint32_t>(tabs.size() * 12));
            for (const auto &t : tabs) {
                Bytes nm(8, 0);
                std::memcpy(nm.data(), std::get<0>(t).data(),
                            std::min<size_t>(8, std::get<0>(t).size()));
                AppendBytes(raw, nm);
                PutLe32(raw, std::get<1>(t));
            }
            for (const auto &t : tabs)
                AppendBytes(raw, std::get<2>(t));
            return raw;
        };
        Bytes emptyTbl = {'T', 'K', 'E', 'Y', 0, 0, 0, 0, 'T', 'D', 'A', 'T', 0, 0, 0, 0};
        Ps2::GxtArchive arch;
        // Duplicate TABL.
        Bytes dupTabl = buildGxtRaw({{"MAIN", 24u, emptyTbl}, {"MAIN", 24u, emptyTbl}});
        CHECK(!Ps2::ReadGxt(dupTabl.data(), dupTabl.size(), &arch, &err));
        // Offset overlapping TABL.
        Bytes ovlTabl = buildGxtRaw({{"MAIN", 12u, emptyTbl}});
        CHECK(!Ps2::ReadGxt(ovlTabl.data(), ovlTabl.size(), &arch, &err));
        // Empty and 8-byte table names.
        Bytes empName = buildGxtRaw({{"", 24u, emptyTbl}});
        CHECK(!Ps2::ReadGxt(empName.data(), empName.size(), &arch, &err));
        Bytes longName = buildGxtRaw({{"ABCDEFGH", 24u, emptyTbl}});
        CHECK(!Ps2::ReadGxt(longName.data(), longName.size(), &arch, &err));
        // Duplicate TKEY hash.
        Bytes dupTkeyTbl = {'T', 'K', 'E', 'Y'};
        PutLe32(dupTkeyTbl, 16u);
        PutLe32(dupTkeyTbl, 0u);
        PutLe32(dupTkeyTbl, 0x1234u);
        PutLe32(dupTkeyTbl, 0u);
        PutLe32(dupTkeyTbl, 0x1234u);
        AppendBytes(dupTkeyTbl, Bytes{'T', 'D', 'A', 'T', 2, 0, 0, 0, 'A', 0});
        Bytes dupTkey = buildGxtRaw({{"MAIN", 24u, dupTkeyTbl}});
        CHECK(!Ps2::ReadGxt(dupTkey.data(), dupTkey.size(), &arch, &err));
        // WriteGxt rejects > 32767 entries.
        Ps2::GxtArchive huge;
        Ps2::GxtTable hugeMain;
        hugeMain.name = "MAIN";
        for (uint32_t i = 0; i <= Ps2::kGxtMaxTableEntries; ++i)
            hugeMain.entries.emplace(i, Bytes{'x'});
        huge.tables.push_back(std::move(hugeMain));
        CHECK(!Ps2::WriteGxt(huge, &out, &err));
    }
}

}  // namespace

int main()
{
    TestEffectsPreservesMixedDepths();
    TestPs2BtnsRequiredNames();
    TestGrassSlicesAndGras07Si();
    TestProceduralFrontendPc();
    TestTrailingPaddingToleranceAndRejection();
    TestUsaAndPalPlanAndExecution();
    TestDirectCopyAndAuditRequiredFiles();
    TestGxtRoundTripAndEfigsAccents();
    TestGxtEncodeAndStructureErrors();
    TestButtonTokenRemapping();
    TestPortTextsAndInjection();
    TestConvertDiscTextsCallbacks();
    TestLooseTxdHardening();

    if (gFailures != 0) {
        fprintf(stderr, "FAILED: %d check(s) failed\n", gFailures);
        return 1;
    }
    printf("OK: all ps2_loose and ps2_texts synthetic tests passed\n");
    return 0;
}
