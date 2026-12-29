#include "texcache.h"

#include "rg_etc1.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <string>
#include <vector>

namespace {

int failures;

#define CHECK(condition)                                                                                               \
    do {                                                                                                               \
        if (!(condition)) {                                                                                            \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition);                                            \
            failures++;                                                                                                \
        }                                                                                                              \
    } while (0)

typedef std::vector<uint8_t> Bytes;

const uint32_t D3DFMT_DXT1 = 0x31545844;
const uint32_t D3DFMT_DXT3 = 0x33545844;
const uint32_t D3DFMT_DXT5 = 0x35545844;

// tex3ds 2.3.0 output: -f etc1 -q medium -z none -r
const char *const TEX3DS_OPAQUE[] = {
    "609633cc6b0031fccc7b4812912086ff48126996b50099b96396b3cc273038b4",
    "6900338469650254cc33cc339188028836ffcc334f775256e93233042b5f4b6f",
    "e904338565980298b7cdde7b696603bbb7cdde7b49665799e93233042b874baf",
    "409ea7cc67c2a2fc4812338c89ff33fc639eb3cc27d041b4631033ac4dffbab8",
    "013635cc4d568b00ff01cc3371688c2200fbcc33f077ff00483231844955cf22",
    "f904338545439a54cc7b481269888a66cc7b49126d87df44693233842b3fd36f",
    "619fb7cc2789a96d639eb7cc27b041746b96338c2797402c2384b7ec49bbbb30",
    "e93633c425888acc21841201bd4177fb21840000fd119c99691233c54d87dfff",
};

// tex3ds 2.3.0 output: -f etc1a4 -q medium -z none -r
const char *const TEX3DS_ALPHA[] = {
    "31754286539764a8619c23cd480334ff75b986ca97dba8ec00214812bf4070f8",
    "b9fdca1edb2fec3148126b9ed900aafffd421e532f643175639e37cc265338d0",
    "b9fdca1edb2fec31c90423cd4c56008bfd421e532f643175ccc8cc33f17700ff",
    "4286539764a875b93733cc337068228c86ca97dba8ecb9fdc8122384485522cf",
    "4286539764a875b9211233846865540286ca97dba8ecb9fdfecdcc334e775652",
    "ca1edb2fec31fd42cc33cc33908888021e532f6431754286e93233042a5f6f4b",
    "ca1edb2fec31fd42233637844443549a1e532f6431754286cc7b49126c8744df",
    "539764a875b986cacc7b48126888668a97dba8ecb9fdca1ee91233842a3f6fd3",
    "539764a875b986ca213637846498980297dba8ecb9fdca1e37edde7b48669957",
    "db2fec31fd421e5337edde7b6866bb032f64317542865397e93233042a87af4b",
    "db2fec31fd421e5363b737cc2693b7772f643175428653976312b78c2cdf4376",
    "64a875b986ca97db63b737cc26934f57a8ecb9fdca1edb2f6312b78c2cdfba54",
    "64a875b986ca97db218c37cd4803bb33a8ecb9fdca1edb2f63beb7cc26534f30",
    "ec31fd421e532f642196b7cc8a135d0831754286539764a82194b7cc6a5bbf01",
    "ec31fd421e532f64e936338c2488cc8a31754286539764a821840000fc11999c",
    "75b986ca97dba8ec21841600bc41fb77b9fdca1edb2fec316912378c4c87ffdf",
};

Bytes Hex(const char *const *lines, size_t count)
{
    Bytes bytes;
    for (size_t i = 0; i < count; i++)
        for (const char *p = lines[i]; p[0] && p[1]; p += 2) {
            char pair[3] = {p[0], p[1], 0};
            bytes.push_back((uint8_t)strtoul(pair, NULL, 16));
        }
    return bytes;
}

// The reference image tex3ds encoded
Bytes Pattern(unsigned width, unsigned height, bool alpha)
{
    Bytes rgba(width * height * 4);
    for (unsigned y = 0; y < height; y++) {
        for (unsigned x = 0; x < width; x++) {
            unsigned r = x * 255 / (width - 1), g = y * 255 / (height - 1), b = ((x ^ y) * 37) & 255;
            if ((x / 8 + y / 8) % 3 == 0) {
                unsigned oldR = r;
                r = 255 - g;
                g = b;
                b = oldR;
            }
            uint8_t *pixel = &rgba[(y * width + x) * 4];
            pixel[0] = (uint8_t)r;
            pixel[1] = (uint8_t)g;
            pixel[2] = (uint8_t)b;
            pixel[3] = (uint8_t)(alpha ? 17 * ((x + 2 * y) % 15 + 1) : 255);
        }
    }
    return rgba;
}

void Put16(Bytes &bytes, uint16_t value)
{
    bytes.push_back((uint8_t)value);
    bytes.push_back((uint8_t)(value >> 8));
}

void Put32(Bytes &bytes, uint32_t value)
{
    for (int i = 0; i < 4; i++)
        bytes.push_back((uint8_t)(value >> (8 * i)));
}

struct SourceSpec {
    uint32_t platform;
    uint32_t rasterFormat;
    uint32_t field;  // D3D9 format or D3D8 alpha
    unsigned width, height;
    uint8_t flags;  // D3D9 flags or D3D8 compression
    Bytes palette;
    std::vector<Bytes> levels;

    SourceSpec(uint32_t platformIn, uint32_t rasterIn, uint32_t fieldIn, unsigned w, unsigned h, uint8_t flagsIn)
        : platform(platformIn), rasterFormat(rasterIn), field(fieldIn), width(w), height(h), flags(flagsIn)
    {
    }
};

Bytes BuildStruct(const SourceSpec &spec, const char *name)
{
    Bytes bytes;
    Put32(bytes, spec.platform);
    Put32(bytes, 0x1102);
    char text[64];
    memset(text, 0, sizeof(text));
    strncpy(text, name, 31);
    bytes.insert(bytes.end(), text, text + 64);
    Put32(bytes, spec.rasterFormat);
    Put32(bytes, spec.field);
    Put16(bytes, (uint16_t)spec.width);
    Put16(bytes, (uint16_t)spec.height);
    bytes.push_back(16);
    bytes.push_back((uint8_t)spec.levels.size());
    bytes.push_back(4);
    bytes.push_back(spec.flags);
    bytes.insert(bytes.end(), spec.palette.begin(), spec.palette.end());
    for (size_t i = 0; i < spec.levels.size(); i++) {
        Put32(bytes, (uint32_t)spec.levels[i].size());
        bytes.insert(bytes.end(), spec.levels[i].begin(), spec.levels[i].end());
    }
    return bytes;
}

void PutChunk(Bytes &bytes, uint32_t type, const Bytes &payload)
{
    Put32(bytes, type);
    Put32(bytes, (uint32_t)payload.size());
    Put32(bytes, 0x1803ffff);
    bytes.insert(bytes.end(), payload.begin(), payload.end());
}

Bytes BuildTxd(const std::vector<Bytes> &structs)
{
    Bytes inner;
    Bytes info;
    Put16(info, (uint16_t)structs.size());
    Put16(info, 2);
    PutChunk(inner, TexCache::RW_STRUCT, info);
    for (size_t i = 0; i < structs.size(); i++) {
        Bytes native;
        PutChunk(native, TexCache::RW_STRUCT, structs[i]);
        PutChunk(native, TexCache::RW_EXTENSION, Bytes());
        PutChunk(inner, TexCache::RW_TEXTURENATIVE, native);
    }
    PutChunk(inner, TexCache::RW_EXTENSION, Bytes());
    Bytes txd;
    PutChunk(txd, TexCache::RW_TEXDICTIONARY, inner);
    return txd;
}

bool Decode(const SourceSpec &spec, unsigned level, Bytes *rgba)
{
    Bytes data = BuildStruct(spec, "test");
    TexCache::SourceTexture texture;
    if (TexCache::ParseTexture(&data[0], data.size(), &texture) != TexCache::OK)
        return false;
    unsigned w = spec.width >> level ? spec.width >> level : 1;
    unsigned h = spec.height >> level ? spec.height >> level : 1;
    rgba->assign(w * h * 4, 0);
    return TexCache::DecodeLevel(texture, level, &(*rgba)[0]) == TexCache::OK;
}

bool Pixel(const Bytes &rgba, unsigned index, int r, int g, int b, int a)
{
    const uint8_t *p = &rgba[index * 4];
    if (p[0] == r && p[1] == g && p[2] == b && p[3] == a)
        return true;
    fprintf(stderr, "  pixel %u is %d,%d,%d,%d, expected %d,%d,%d,%d\n", index, p[0], p[1], p[2], p[3], r, g, b, a);
    return false;
}

Bytes Dxt1Block(uint16_t c0, uint16_t c1, uint32_t indices)
{
    Bytes block;
    Put16(block, c0);
    Put16(block, c1);
    Put32(block, indices);
    return block;
}

void TestDxt()
{
    // indices 0,1,2,3 on the first row
    uint32_t indices = 0 | (1 << 2) | (2 << 4) | (3 << 6);
    SourceSpec opaque(9, 0x0200, D3DFMT_DXT1, 4, 4, 8);
    opaque.levels.push_back(Dxt1Block(0xf800, 0x001f, indices));
    Bytes rgba;
    CHECK(Decode(opaque, 0, &rgba));
    CHECK(Pixel(rgba, 0, 255, 0, 0, 255));
    CHECK(Pixel(rgba, 1, 0, 0, 255, 255));
    CHECK(Pixel(rgba, 2, 170, 0, 85, 255));
    CHECK(Pixel(rgba, 3, 85, 0, 170, 255));

    SourceSpec three(9, 0x0200, D3DFMT_DXT1, 4, 4, 8);
    three.levels.push_back(Dxt1Block(0x001f, 0xf800, indices));
    CHECK(Decode(three, 0, &rgba));
    CHECK(Pixel(rgba, 2, 127, 0, 127, 255));
    CHECK(Pixel(rgba, 3, 0, 0, 0, 255));

    SourceSpec punch(9, 0x0100, D3DFMT_DXT1, 4, 4, 9);
    punch.levels.push_back(Dxt1Block(0x001f, 0xf800, indices));
    CHECK(Decode(punch, 0, &rgba));
    CHECK(Pixel(rgba, 2, 127, 0, 127, 255));
    CHECK(Pixel(rgba, 3, 0, 0, 0, 0));

    // D3D8 header: compression byte 1, alpha field 0
    SourceSpec d3d8(8, 0x0200, 0, 4, 4, 1);
    d3d8.levels.push_back(Dxt1Block(0x07e0, 0x07e0, 0));
    CHECK(Decode(d3d8, 0, &rgba));
    CHECK(Pixel(rgba, 15, 0, 255, 0, 255));

    SourceSpec dxt3(9, 0x0300, D3DFMT_DXT3, 4, 4, 9);
    Bytes block3;
    for (int i = 0; i < 8; i++)
        block3.push_back((uint8_t)(0x10 * (2 * i + 1) + 2 * i));
    Bytes color = Dxt1Block(0x001f, 0xf800, 0);
    block3.insert(block3.end(), color.begin(), color.end());
    dxt3.levels.push_back(block3);
    CHECK(Decode(dxt3, 0, &rgba));
    CHECK(Pixel(rgba, 0, 0, 0, 255, 0));
    CHECK(Pixel(rgba, 1, 0, 0, 255, 17));
    CHECK(Pixel(rgba, 15, 0, 0, 255, 255));

    SourceSpec dxt5(9, 0x0500, D3DFMT_DXT5, 8, 4, 9);
    Bytes block5;
    block5.push_back(200);
    block5.push_back(60);
    uint64_t bits = 0;
    for (int pixel = 0; pixel < 16; pixel++)
        bits |= (uint64_t)(pixel & 7) << (3 * pixel);
    for (int i = 0; i < 6; i++)
        block5.push_back((uint8_t)(bits >> (8 * i)));
    block5.insert(block5.end(), color.begin(), color.end());
    Bytes second = block5;
    second[0] = 60;
    second[1] = 200;
    block5.insert(block5.end(), second.begin(), second.end());
    dxt5.levels.push_back(block5);
    CHECK(Decode(dxt5, 0, &rgba));
    CHECK(rgba[0 * 4 + 3] == 200 && rgba[1 * 4 + 3] == 60 && rgba[2 * 4 + 3] == (6 * 200 + 60) / 7 &&
          rgba[11 * 4 + 3] == (200 + 6 * 60) / 7);
    // second block, six-value mode
    CHECK(rgba[4 * 4 + 3] == 60 && rgba[5 * 4 + 3] == 200 && rgba[6 * 4 + 3] == (4 * 60 + 200) / 5);
    CHECK(rgba[(8 + 6) * 4 + 3] == 0 && rgba[(8 + 7) * 4 + 3] == 255);
}

void TestUncompressed()
{
    Bytes rgba;
    SourceSpec argb(9, 0x0500, 21, 2, 1, 1);
    Bytes level;
    uint8_t argbBytes[8] = {10, 20, 30, 40, 50, 60, 70, 80};
    level.assign(argbBytes, argbBytes + 8);
    argb.levels.push_back(level);
    CHECK(Decode(argb, 0, &rgba));
    CHECK(Pixel(rgba, 0, 30, 20, 10, 40));
    CHECK(Pixel(rgba, 1, 70, 60, 50, 80));

    SourceSpec xrgb(9, 0x0600, 22, 2, 1, 0);
    xrgb.levels.push_back(level);
    CHECK(Decode(xrgb, 0, &rgba));
    CHECK(Pixel(rgba, 0, 30, 20, 10, 255));

    SourceSpec rgb565(9, 0x0200, 23, 1, 1, 0);
    Bytes p565;
    Put16(p565, 0xf81f);
    rgb565.levels.push_back(p565);
    CHECK(Decode(rgb565, 0, &rgba));
    CHECK(Pixel(rgba, 0, 255, 0, 255, 255));

    SourceSpec argb1555(9, 0x0100, 25, 2, 1, 1);
    Bytes p1555;
    Put16(p1555, 0x7c00);
    Put16(p1555, 0x83e0);
    argb1555.levels.push_back(p1555);
    CHECK(Decode(argb1555, 0, &rgba));
    CHECK(Pixel(rgba, 0, 255, 0, 0, 0));
    CHECK(Pixel(rgba, 1, 0, 255, 0, 255));

    SourceSpec xrgb555(9, 0x0a00, 24, 1, 1, 0);
    Bytes p555;
    Put16(p555, 0x001f);
    xrgb555.levels.push_back(p555);
    CHECK(Decode(xrgb555, 0, &rgba));
    CHECK(Pixel(rgba, 0, 0, 0, 255, 255));

    SourceSpec argb4444(9, 0x0300, 26, 1, 1, 1);
    Bytes p4444;
    Put16(p4444, 0x8f30);
    argb4444.levels.push_back(p4444);
    CHECK(Decode(argb4444, 0, &rgba));
    CHECK(Pixel(rgba, 0, 255, 51, 0, 136));

    SourceSpec lum(9, 0x0400, 50, 1, 1, 0);
    lum.levels.push_back(Bytes(1, 77));
    CHECK(Decode(lum, 0, &rgba));
    CHECK(Pixel(rgba, 0, 77, 77, 77, 255));

    // D3D8 raster formats select the decoder
    SourceSpec d3d8(8, 0x0500, 1, 2, 1, 0);
    d3d8.levels.push_back(level);
    CHECK(Decode(d3d8, 0, &rgba));
    CHECK(Pixel(rgba, 1, 70, 60, 50, 80));

    // Wider rows than needed use the stored pitch
    SourceSpec pitched(9, 0x0600, 22, 1, 2, 0);
    Bytes rows(16, 0);
    rows[8] = 9;
    pitched.levels.push_back(rows);
    CHECK(Decode(pitched, 0, &rgba));
    CHECK(Pixel(rgba, 1, 0, 0, 9, 255));
}

void TestPalettes()
{
    Bytes rgba;
    Bytes palette(256 * 4, 0);
    palette[5 * 4 + 0] = 1;
    palette[5 * 4 + 1] = 2;
    palette[5 * 4 + 2] = 3;
    palette[5 * 4 + 3] = 4;
    SourceSpec pal8(9, 0x2500, 41, 2, 1, 1);
    pal8.palette = palette;
    pal8.levels.push_back(Bytes(2, 5));
    CHECK(Decode(pal8, 0, &rgba));
    CHECK(Pixel(rgba, 0, 1, 2, 3, 4));

    SourceSpec pal8Opaque(8, 0x2600, 0, 2, 1, 0);
    pal8Opaque.palette = palette;
    pal8Opaque.levels.push_back(Bytes(2, 5));
    CHECK(Decode(pal8Opaque, 0, &rgba));
    CHECK(Pixel(rgba, 1, 1, 2, 3, 255));

    SourceSpec pal4(8, 0x4500, 1, 2, 2, 0);
    pal4.palette.assign(palette.begin(), palette.begin() + 32 * 4);
    pal4.levels.push_back(Bytes(4, 5));
    CHECK(Decode(pal4, 0, &rgba));
    CHECK(Pixel(rgba, 3, 1, 2, 3, 4));

    SourceSpec packed(8, 0x4500, 1, 2, 2, 0);
    packed.palette = pal4.palette;
    Bytes nibbles;
    nibbles.push_back(0x50);
    nibbles.push_back(0x05);
    packed.levels.push_back(nibbles);
    CHECK(Decode(packed, 0, &rgba));
    CHECK(Pixel(rgba, 1, 1, 2, 3, 4));
    CHECK(Pixel(rgba, 2, 1, 2, 3, 4));
    CHECK(Pixel(rgba, 0, 0, 0, 0, 0));

    SourceSpec missing(9, 0x2500, 41, 2, 1, 1);
    missing.palette.assign(100, 0);
    missing.levels.push_back(Bytes(2, 5));
    Bytes data = BuildStruct(missing, "short");
    data.resize(88 + 100);
    TexCache::SourceTexture texture;
    CHECK(TexCache::ParseTexture(&data[0], data.size(), &texture) == TexCache::ERR_PALETTE);
}

void TestDownsample()
{
    uint8_t source[2 * 2 * 4] = {10, 20, 30, 255, 11, 21, 31, 255, 12, 22, 32, 255, 13, 23, 33, 255};
    uint8_t out[4];
    TexCache::Downsample(source, 2, 2, false, out);
    CHECK(out[0] == 12 && out[1] == 22 && out[2] == 32 && out[3] == 255);

    // transparent colour does not bleed
    uint8_t mixed[2 * 2 * 4] = {200, 0, 0, 255, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    TexCache::Downsample(mixed, 2, 2, true, out);
    CHECK(out[0] == 200 && out[3] == 64);
    TexCache::Downsample(mixed, 2, 2, false, out);
    CHECK(out[0] == 50);
}

Bytes Solid8888(unsigned width, unsigned height, uint8_t r, uint8_t g, uint8_t b, uint8_t a)
{
    Bytes level(width * height * 4);
    for (unsigned i = 0; i < width * height; i++) {
        level[i * 4 + 0] = b;
        level[i * 4 + 1] = g;
        level[i * 4 + 2] = r;
        level[i * 4 + 3] = a;
    }
    return level;
}

bool ConvertOne(const SourceSpec &spec, TexCache::Buffer *output, TexCache::NativeHeader *header)
{
    Bytes data = BuildStruct(spec, "tex");
    TexCache::SourceTexture texture;
    if (TexCache::ParseTexture(&data[0], data.size(), &texture) != TexCache::OK)
        return false;
    output->Clear();
    if (TexCache::ConvertTexture(texture, output, NULL) != TexCache::OK)
        return false;
    return TexCache::ReadNativeHeader(output->Data(), output->Size(), header) == TexCache::OK;
}

void NativeLevel(const TexCache::Buffer &output, const TexCache::NativeHeader &header, unsigned level, Bytes *rgba)
{
    unsigned w = header.width >> level, h = header.height >> level;
    rgba->assign(w * h * 4, 0);
    uint32_t level0 = TexCache::Level0Bytes(header.gpuFormat, header.width, header.height);
    TexCache::DecodeEtc(output.Data() + TexCache::NATIVE_HEADER_BYTES + TexCache::LevelOffset(level0, level), w, h,
                        header.gpuFormat == TexCache::GPU_FORMAT_ETC1A4, &(*rgba)[0]);
    TexCache::FlipRows(&(*rgba)[0], w, h);
}

void TestMips()
{
    TexCache::Buffer output;
    TexCache::NativeHeader header;
    Bytes rgba;

    // valid source level kept, the rest generated
    SourceSpec kept(9, 0x8600, 22, 32, 32, 0);
    kept.levels.push_back(Solid8888(32, 32, 255, 0, 0, 255));
    kept.levels.push_back(Solid8888(16, 16, 0, 255, 0, 255));
    CHECK(ConvertOne(kept, &output, &header));
    CHECK(header.levels == 3 && header.keptLevels == 2 && header.sourceLevels == 2);
    CHECK(header.gpuFormat == TexCache::GPU_FORMAT_ETC1);
    CHECK((header.flags & TexCache::NATIVE_GENERATED_LEVELS) != 0);
    CHECK(header.payloadBytes == 512 + 128 + 32);
    NativeLevel(output, header, 0, &rgba);
    CHECK(rgba[0] > 240 && rgba[1] < 16);
    NativeLevel(output, header, 1, &rgba);
    CHECK(rgba[0] < 16 && rgba[1] > 240);
    NativeLevel(output, header, 2, &rgba);
    CHECK(rgba[0] < 16 && rgba[1] > 240);

    // short source level is replaced
    SourceSpec invalid(9, 0x8600, 22, 32, 32, 0);
    invalid.levels.push_back(Solid8888(32, 32, 255, 0, 0, 255));
    invalid.levels.push_back(Bytes(10, 0));
    CHECK(ConvertOne(invalid, &output, &header));
    CHECK(header.keptLevels == 1);
    NativeLevel(output, header, 1, &rgba);
    CHECK(rgba[0] > 240 && rgba[1] < 16);

    // chain ends when the short side is 8
    SourceSpec wide(9, 0x0600, 22, 64, 16, 0);
    wide.levels.push_back(Solid8888(64, 16, 0, 0, 255, 255));
    CHECK(ConvertOne(wide, &output, &header));
    CHECK(header.levels == 2 && header.width == 64 && header.height == 16);
    CHECK(header.levels == TexCache::MaxLevel(64, 16) + 1);

    SourceSpec large(9, 0x0600, 22, 1024, 512, 0);
    large.levels.push_back(Solid8888(1024, 512, 1, 2, 3, 255));
    CHECK(ConvertOne(large, &output, &header));
    CHECK(header.levels == 7);
    CHECK(header.payloadBytes == TexCache::ChainBytes(1024 * 512 / 2, 7));

    // small sources are replicated up to 8
    SourceSpec small(9, 0x0600, 22, 4, 2, 0);
    Bytes pattern = Solid8888(4, 2, 0, 0, 0, 255);
    pattern[(1 * 4 + 3) * 4 + 2] = 255;
    small.levels.push_back(pattern);
    CHECK(ConvertOne(small, &output, &header));
    CHECK(header.width == 8 && header.height == 8 && header.sourceWidth == 4 && header.sourceHeight == 2);
    CHECK(header.levels == 1 && (header.flags & TexCache::NATIVE_UPSCALED));
    NativeLevel(output, header, 0, &rgba);
    CHECK(rgba[(7 * 8 + 7) * 4] > 200 && rgba[(4 * 8 + 6) * 4] > 200 && rgba[(3 * 8 + 7) * 4] < 50);

    // alpha storage follows the data
    SourceSpec opaqueAlpha(9, 0x0500, 21, 8, 8, 1);
    opaqueAlpha.levels.push_back(Solid8888(8, 8, 9, 9, 9, 247));
    CHECK(ConvertOne(opaqueAlpha, &output, &header));
    CHECK(header.gpuFormat == TexCache::GPU_FORMAT_ETC1);
    CHECK((header.flags & TexCache::NATIVE_DECLARED_ALPHA) && !(header.flags & TexCache::NATIVE_STORED_ALPHA));
    SourceSpec translucent(9, 0x0500, 21, 8, 8, 1);
    translucent.levels.push_back(Solid8888(8, 8, 9, 9, 9, 246));
    CHECK(ConvertOne(translucent, &output, &header));
    CHECK(header.gpuFormat == TexCache::GPU_FORMAT_ETC1A4);
    CHECK(header.payloadBytes == 64);
    NativeLevel(output, header, 0, &rgba);
    CHECK(rgba[3] == 238);
}

// Native rows run bottom first
void TestOrientation()
{
    TexCache::Buffer output;
    TexCache::NativeHeader header;
    SourceSpec split(9, 0x0600, 22, 8, 16, 0);
    Bytes top = Solid8888(8, 8, 255, 0, 0, 255);
    Bytes bottom = Solid8888(8, 8, 0, 0, 255, 255);
    top.insert(top.end(), bottom.begin(), bottom.end());
    split.levels.push_back(top);
    CHECK(ConvertOne(split, &output, &header));
    Bytes raw(8 * 16 * 4);
    TexCache::DecodeEtc(output.Data() + TexCache::NATIVE_HEADER_BYTES, 8, 16, false, &raw[0]);
    CHECK(raw[2] > 240 && raw[0] < 16);
    CHECK(raw[15 * 8 * 4] > 240 && raw[15 * 8 * 4 + 2] < 16);
    Bytes rgba;
    NativeLevel(output, header, 0, &rgba);
    CHECK(rgba[0] > 240 && rgba[2] < 16);
}

void TestEtcReference()
{
    Bytes opaque = Pattern(32, 16, false);
    Bytes encoded(TexCache::EncodedBytes(false, 32, 16));
    TexCache::EncodeEtc(&opaque[0], 32, 16, false, &encoded[0]);
    CHECK(encoded == Hex(TEX3DS_OPAQUE, sizeof(TEX3DS_OPAQUE) / sizeof(TEX3DS_OPAQUE[0])));

    Bytes alpha = Pattern(16, 32, true);
    Bytes encodedAlpha(TexCache::EncodedBytes(true, 16, 32));
    TexCache::EncodeEtc(&alpha[0], 16, 32, true, &encodedAlpha[0]);
    CHECK(encodedAlpha == Hex(TEX3DS_ALPHA, sizeof(TEX3DS_ALPHA) / sizeof(TEX3DS_ALPHA[0])));
}

// Flat blocks locate tiles and block order
void TestEtcLayout()
{
    const unsigned width = 16, height = 16;
    Bytes rgba(width * height * 4);
    for (unsigned y = 0; y < height; y++)
        for (unsigned x = 0; x < width; x++) {
            unsigned block = (y / 4) * 4 + x / 4;
            uint8_t *p = &rgba[(y * width + x) * 4];
            p[0] = (uint8_t)(block * 16);
            p[1] = (uint8_t)(255 - block * 16);
            p[2] = (uint8_t)(block & 1 ? 255 : 0);
            p[3] = (uint8_t)(block * 17);
        }
    Bytes encoded(TexCache::EncodedBytes(true, width, height));
    TexCache::EncodeEtc(&rgba[0], width, height, true, &encoded[0]);
    // memory order: tiles, then Z-ordered 4x4 blocks
    static const unsigned order[16] = {0, 1, 4, 5, 2, 3, 6, 7, 8, 9, 12, 13, 10, 11, 14, 15};
    for (unsigned i = 0; i < 16; i++) {
        const uint8_t *data = &encoded[i * 16];
        CHECK(data[0] == order[i] * 0x11);
        uint8_t packed[8];
        for (int b = 0; b < 8; b++)
            packed[b] = data[8 + 7 - b];
        unsigned int pixels[16];
        rg_etc1::unpack_etc1_block(packed, pixels, false);
        const uint8_t *first = (const uint8_t *)pixels;
        CHECK(abs(first[0] - (int)(order[i] * 16)) <= 8 && abs(first[1] - (int)(255 - order[i] * 16)) <= 8);
    }
    Bytes back(width * height * 4);
    TexCache::DecodeEtc(&encoded[0], width, height, true, &back[0]);
    for (unsigned i = 0; i < width * height; i++)
        CHECK(abs(back[i * 4] - rgba[i * 4]) <= 8 && back[i * 4 + 3] == ((rgba[i * 4 + 3] * 15 + 127) / 255) * 17);
}

std::vector<Bytes> SampleStructs()
{
    std::vector<Bytes> structs;
    SourceSpec dxt1(9, 0x8200, D3DFMT_DXT1, 16, 16, 8);
    dxt1.levels.push_back(Bytes(4 * 4 * 8, 0x5a));
    dxt1.levels.push_back(Bytes(2 * 2 * 8, 0xa5));
    structs.push_back(BuildStruct(dxt1, "first"));
    SourceSpec dxt3(9, 0x0300, D3DFMT_DXT3, 8, 8, 9);
    dxt3.levels.push_back(Bytes(2 * 2 * 16, 0x37));
    structs.push_back(BuildStruct(dxt3, "second"));
    SourceSpec argb(9, 0x0500, 21, 8, 4, 1);
    argb.levels.push_back(Solid8888(8, 4, 1, 2, 3, 128));
    structs.push_back(BuildStruct(argb, "third"));
    return structs;
}

void TestDictionary()
{
    Bytes txd = BuildTxd(SampleStructs());
    TexCache::Buffer first, second;
    unsigned textures = 0;
    TexCache::ConvertStats stats;
    memset(&stats, 0, sizeof(stats));
    CHECK(TexCache::ConvertDictionary(&txd[0], txd.size(), &first, &textures, &stats) == TexCache::OK);
    CHECK(textures == 3 && stats.textures == 3 && stats.sourceFormats[TexCache::PIXEL_DXT1] == 1);
    CHECK(stats.upscaled == 1);
    CHECK(TexCache::ConvertDictionary(&txd[0], txd.size(), &second, NULL, NULL) == TexCache::OK);
    CHECK(first.Size() == second.Size() && !memcmp(first.Data(), second.Data(), first.Size()));

    // native stream: chunk sizes, payload alignment
    const uint8_t *data = first.Data();
    CHECK(TexCache::Read32(data) == TexCache::RW_TEXDICTIONARY);
    CHECK(TexCache::Read32(data + 4) == first.Size() - 12);
    CHECK(TexCache::Read16(data + 24) == 3);
    size_t offset = 28;
    for (unsigned i = 0; i < 3; i++) {
        CHECK(TexCache::Read32(data + offset) == TexCache::RW_TEXTURENATIVE);
        uint32_t nativeLength = TexCache::Read32(data + offset + 4);
        CHECK(TexCache::Read32(data + offset + 12) == TexCache::RW_STRUCT);
        uint32_t structLength = TexCache::Read32(data + offset + 16);
        TexCache::NativeHeader header;
        CHECK(TexCache::ReadNativeHeader(data + offset + 24, structLength, &header) == TexCache::OK);
        CHECK(structLength == TexCache::NATIVE_HEADER_BYTES + header.payloadBytes);
        CHECK((offset + 24 + TexCache::NATIVE_HEADER_BYTES) % 16 == 0);
        CHECK(TexCache::Read32(data + offset + 24 + structLength) == TexCache::RW_EXTENSION);
        offset += 12 + nativeLength;
    }
    CHECK(TexCache::Read32(data + offset) == TexCache::RW_EXTENSION && offset + 12 == first.Size());

    // empty dictionaries convert
    Bytes empty = BuildTxd(std::vector<Bytes>());
    TexCache::Buffer none;
    CHECK(TexCache::ConvertDictionary(&empty[0], empty.size(), &none, &textures, NULL) == TexCache::OK);
    CHECK(textures == 0 && none.Size() == 40);
}

void TestMalformed()
{
    Bytes txd = BuildTxd(SampleStructs());
    for (size_t length = 0; length < txd.size(); length++) {
        TexCache::Buffer output;
        CHECK(TexCache::ConvertDictionary(&txd[0], length, &output, NULL, NULL) != TexCache::OK);
    }
    // deterministic byte corruption must not crash
    uint32_t seed = 12345;
    for (int round = 0; round < 3000; round++) {
        Bytes damaged = txd;
        for (int hit = 0; hit < 1 + round % 4; hit++) {
            seed = seed * 1103515245 + 12345;
            size_t at = (seed >> 8) % damaged.size();
            seed = seed * 1103515245 + 12345;
            damaged[at] = (uint8_t)(seed >> 16);
        }
        TexCache::Buffer output;
        TexCache::ConvertDictionary(&damaged[0], damaged.size(), &output, NULL, NULL);
    }

    SourceSpec base(9, 0x0600, 22, 8, 8, 0);
    base.levels.push_back(Solid8888(8, 8, 1, 2, 3, 255));
    TexCache::SourceTexture texture;
    Bytes data = BuildStruct(base, "x");
    CHECK(TexCache::ParseTexture(&data[0], data.size(), &texture) == TexCache::OK);
    Bytes bad = data;
    bad[0] = 5;
    CHECK(TexCache::ParseTexture(&bad[0], bad.size(), &texture) == TexCache::ERR_PLATFORM);
    bad = data;
    bad[76] = 99;
    CHECK(TexCache::ParseTexture(&bad[0], bad.size(), &texture) == TexCache::ERR_FORMAT);
    bad = data;
    bad[80] = 12;
    CHECK(TexCache::ParseTexture(&bad[0], bad.size(), &texture) == TexCache::ERR_DIMENSIONS);
    bad = data;
    TexCache::Write16(&bad[80], 2048);
    CHECK(TexCache::ParseTexture(&bad[0], bad.size(), &texture) == TexCache::ERR_DIMENSIONS);
    bad = data;
    bad[85] = 0;
    CHECK(TexCache::ParseTexture(&bad[0], bad.size(), &texture) == TexCache::ERR_LEVEL);
    bad = data;
    TexCache::Write32(&bad[88], 0x7fffffff);
    CHECK(TexCache::ParseTexture(&bad[0], bad.size(), &texture) == TexCache::ERR_TRUNCATED);
    bad = data;
    TexCache::Write32(&bad[88], 16);
    bad.resize(88 + 4 + 16);
    CHECK(TexCache::ParseTexture(&bad[0], bad.size(), &texture) == TexCache::OK);
    TexCache::Buffer output;
    CHECK(TexCache::ConvertTexture(texture, &output, NULL) == TexCache::ERR_LEVEL);
    CHECK(TexCache::ParseTexture(&data[0], 40, &texture) == TexCache::ERR_TRUNCATED);
    bad = data;
    bad[87] = 7;
    bad[0] = 8;
    CHECK(TexCache::ParseTexture(&bad[0], bad.size(), &texture) == TexCache::ERR_FORMAT);

    Bytes notTxd = txd;
    notTxd[0] = 0x10;
    CHECK(TexCache::ConvertDictionary(&notTxd[0], notTxd.size(), &output, NULL, NULL) == TexCache::ERR_CHUNK);
}

void TestNativeHeader()
{
    TexCache::NativeHeader header;
    memset(&header, 0, sizeof(header));
    header.width = 64;
    header.height = 32;
    header.sourceWidth = 64;
    header.sourceHeight = 32;
    header.gpuFormat = TexCache::GPU_FORMAT_ETC1A4;
    header.levels = 3;
    header.payloadBytes = TexCache::ChainBytes(64 * 32, 3);
    strcpy(header.name, "name");
    strcpy(header.mask, "mask");
    Bytes data(TexCache::NATIVE_HEADER_BYTES + header.payloadBytes);
    TexCache::WriteNativeHeader(header, &data[0]);
    TexCache::NativeHeader back;
    CHECK(TexCache::ReadNativeHeader(&data[0], data.size(), &back) == TexCache::OK);
    CHECK(back.width == 64 && back.levels == 3 && !strcmp(back.name, "name") && !strcmp(back.mask, "mask"));
    CHECK(TexCache::ReadNativeHeader(&data[0], data.size() - 1, &back) == TexCache::ERR_TRUNCATED);
    Bytes bad = data;
    bad[0] = 9;
    CHECK(TexCache::ReadNativeHeader(&bad[0], bad.size(), &back) == TexCache::ERR_PLATFORM);
    bad = data;
    bad[84] = 3;
    CHECK(TexCache::ReadNativeHeader(&bad[0], bad.size(), &back) == TexCache::ERR_FORMAT);
    bad = data;
    bad[85] = 4;
    CHECK(TexCache::ReadNativeHeader(&bad[0], bad.size(), &back) == TexCache::ERR_LEVEL);
    bad = data;
    TexCache::Write16(&bad[76], 4);
    CHECK(TexCache::ReadNativeHeader(&bad[0], bad.size(), &back) == TexCache::ERR_DIMENSIONS);
    bad = data;
    TexCache::Write32(&bad[96], 100);
    CHECK(TexCache::ReadNativeHeader(&bad[0], bad.size(), &back) == TexCache::ERR_RANGE);
    CHECK(TexCache::ChainBytes(1024 * 1024 / 2, 8) == (uint32_t)((1024 * 1024 / 2 - ((1024 * 1024 / 2) >> 16)) * 4 / 3));
}

void TestPack()
{
    TexCache::PackHeader header;
    memset(&header, 0, sizeof(header));
    header.formatMajor = TexCache::FORMAT_MAJOR;
    header.conversionMajor = 1;
    header.generator = TexCache::GENERATOR_HOST;
    header.sectionCount = 3;
    header.sectionTableSector = 1;
    header.slotCount = 40;
    header.slotTableSector = 2;
    header.dataSector = 4;
    uint8_t data[TexCache::HEADER_BYTES];
    TexCache::WriteHeader(header, data);
    TexCache::PackHeader back;
    CHECK(TexCache::ReadHeader(data, sizeof(data), &back) == TexCache::OK);
    CHECK(back.slotCount == 40 && back.dataSector == 4 && back.generator == TexCache::GENERATOR_HOST);
    CHECK(TexCache::ReadHeader(data, 100, &back) == TexCache::ERR_TRUNCATED);
    uint8_t bad[TexCache::HEADER_BYTES];
    memcpy(bad, data, sizeof(bad));
    bad[30] ^= 1;
    CHECK(TexCache::ReadHeader(bad, sizeof(bad), &back) == TexCache::ERR_CHECKSUM);
    memcpy(bad, data, sizeof(bad));
    bad[0] = 'X';
    CHECK(TexCache::ReadHeader(bad, sizeof(bad), &back) == TexCache::ERR_MAGIC);
    TexCache::PackHeader future = header;
    future.formatMajor = TexCache::FORMAT_MAJOR + 1;
    TexCache::WriteHeader(future, bad);
    CHECK(TexCache::ReadHeader(bad, sizeof(bad), &back) == TexCache::ERR_VERSION);
    TexCache::PackHeader overlap = header;
    overlap.dataSector = 2;
    TexCache::WriteHeader(overlap, bad);
    CHECK(TexCache::ReadHeader(bad, sizeof(bad), &back) == TexCache::ERR_RANGE);

    TexCache::PackSection section;
    memset(&section, 0, sizeof(section));
    strcpy(section.path, "models/gta3.img");
    section.kind = TexCache::SECTION_IMG;
    section.firstSlot = 7;
    section.slotCount = 9;
    section.sourceBytes = 940064768ull;
    section.sourceDirectoryHash = 0x1122334455667788ull;
    uint8_t sectionData[TexCache::SECTION_BYTES];
    TexCache::WriteSection(section, sectionData);
    TexCache::PackSection sectionBack;
    CHECK(TexCache::ReadSection(sectionData, &sectionBack) == TexCache::OK);
    CHECK(!strcmp(sectionBack.path, "models/gta3.img") && sectionBack.sourceBytes == 940064768ull &&
          sectionBack.sourceDirectoryHash == 0x1122334455667788ull && sectionBack.firstSlot == 7);
    sectionData[3] ^= 1;
    CHECK(TexCache::ReadSection(sectionData, &sectionBack) == TexCache::ERR_CHECKSUM);

    TexCache::PackSlot slot;
    memset(&slot, 0, sizeof(slot));
    strcpy(slot.name, "Vgwsthiway1.TXD");
    slot.sourceSector = 1000;
    slot.sourceSectors = 1263;
    slot.sourceHash = 0xfedcba9876543210ull;
    slot.nativeSector = 50;
    slot.nativeBytes = 4097;
    slot.nativeSectors = 3;
    slot.textureCount = 12;
    slot.state = TexCache::SLOT_CONVERTED;
    uint8_t slotData[TexCache::SLOT_BYTES];
    TexCache::WriteSlot(slot, slotData);
    TexCache::PackSlot slotBack;
    CHECK(TexCache::ReadSlot(slotData, &slotBack) == TexCache::OK);
    CHECK(slotBack.sourceHash == slot.sourceHash && slotBack.textureCount == 12 && TexCache::SlotUsable(slotBack));
    CHECK(TexCache::SlotMatches(slotBack, "vgwsthiway1.txd", 1000, 1263));
    CHECK(!TexCache::SlotMatches(slotBack, "vgwsthiway1.txd", 1001, 1263));
    CHECK(!TexCache::SlotMatches(slotBack, "vgwsthiway1.txd", 1000, 1262));
    CHECK(!TexCache::SlotMatches(slotBack, "vgwsthiway2.txd", 1000, 1263));
    slotBack.nativeSectors = 2;
    CHECK(!TexCache::SlotUsable(slotBack));
    slotBack.nativeSectors = 3;
    slotBack.state = TexCache::SLOT_UNSUPPORTED;
    CHECK(!TexCache::SlotUsable(slotBack));
    uint8_t torn[TexCache::SLOT_BYTES];
    memcpy(torn, slotData, sizeof(torn));
    memset(torn + 32, 0, 16);
    CHECK(TexCache::ReadSlot(torn, &slotBack) == TexCache::ERR_CHECKSUM);
    uint8_t zero[TexCache::SLOT_BYTES] = {0};
    CHECK(TexCache::ReadSlot(zero, &slotBack) == TexCache::ERR_CHECKSUM);

    CHECK(TexCache::Crc32(0, "123456789", 9) == 0xcbf43926u);
    CHECK(TexCache::Fnv1a64(TexCache::FNV_OFFSET, "a", 1) == 0xaf63dc4c8601ec8cull);

    char normalized[64];
    TexCache::NormalizePath(".\\MODELS\\TXD\\LoadScs.TXD", normalized, sizeof(normalized));
    CHECK(!strcmp(normalized, "models/txd/loadscs.txd"));
    CHECK(TexCache::IsTxdName("LOADSCS.TXD") && TexCache::IsTxdName("a.txd") && !TexCache::IsTxdName("a.dff") &&
          !TexCache::IsTxdName("txd"));
}

void TestLookup()
{
    CHECK(TexCache::IsExcludedSource("models/player.img"));
    CHECK(TexCache::IsExcludedSource("models/particle.txd"));
    CHECK(TexCache::IsExcludedSource("models/generic/vehicle.txd"));
    CHECK(!TexCache::IsExcludedSource("models/gta3.img"));
    CHECK(!TexCache::IsExcludedSource("models/generic/wheels.txd"));

    TexCache::PackSlot slots[4];
    memset(slots, 0, sizeof(slots));
    slots[0].sourceSector = 10;
    slots[1].sourceSector = 20;
    slots[2].sourceSector = 20;
    slots[3].sourceSector = 30;
    CHECK(TexCache::FindSlot(slots, 4, 10) == 0);
    CHECK(TexCache::FindSlot(slots, 4, 20) == 1);
    CHECK(TexCache::FindSlot(slots, 4, 30) == 3);
    CHECK(TexCache::FindSlot(slots, 4, 25) == -1);
    CHECK(TexCache::FindSlot(slots, 4, 31) == -1);
    CHECK(TexCache::FindSlot(slots, 0, 10) == -1);
}

void TestImg()
{
    Bytes img;
    const char magic[] = "VER2";
    img.insert(img.end(), magic, magic + 4);
    Put32(img, 2);
    Put32(img, 3);
    Put16(img, 5);
    Put16(img, 0);
    const char first[24] = "one.txd";
    img.insert(img.end(), first, first + 24);
    Put32(img, 8);
    Put16(img, 1);
    Put16(img, 2);
    const char second[24] = "TWO.DFF";
    img.insert(img.end(), second, second + 24);
    uint32_t count;
    CHECK(TexCache::ReadImgCount(&img[0], img.size(), &count) == TexCache::OK && count == 2);
    TexCache::ImgEntry entries[2];
    CHECK(TexCache::ParseImgDirectory(&img[0], img.size(), entries, 2) == TexCache::OK);
    CHECK(entries[0].sector == 3 && entries[0].sectors == 5 && !strcmp(entries[0].name, "one.txd"));
    CHECK(entries[1].sector == 8 && entries[1].sectors == 2);
    CHECK(TexCache::ParseImgDirectory(&img[0], img.size() - 1, entries, 2) == TexCache::ERR_TRUNCATED);
    CHECK(TexCache::ParseImgDirectory(&img[0], img.size(), entries, 1) == TexCache::ERR_RANGE);
    Bytes old = img;
    old[3] = '1';
    CHECK(TexCache::ReadImgCount(&old[0], old.size(), &count) == TexCache::ERR_MAGIC);
    CHECK(TexCache::ReadImgCount(&img[0], 7, &count) == TexCache::ERR_TRUNCATED);
}

void TestMipPolicy()
{
    CHECK(TexCache::IsRadarTextureName("radar00"));
    CHECK(TexCache::IsRadarTextureName("RADAR143"));
    CHECK(!TexCache::IsRadarTextureName("laradarmast"));
    CHECK(!TexCache::IsRadarTextureName("wall01"));

    CHECK(TexCache::LooseUsesMipmaps("models/grass/plant1.txd"));
    CHECK(!TexCache::LooseUsesMipmaps("models/fonts.txd"));
    CHECK(!TexCache::LooseUsesMipmaps("models/hud.txd"));
    CHECK(!TexCache::LooseUsesMipmaps("models/fronten1.txd"));
    CHECK(!TexCache::LooseUsesMipmaps("models/txd/loadscs.txd"));
    CHECK(!TexCache::LooseUsesMipmaps("models/effectspc.txd"));

    // IMG 3D textures keep cached mips; alpha cutouts and radar tiles stay single-level unless authored.
    CHECK(TexCache::CachedMipLevels(5, 1, "cj_brick", true, false, false) == 5);
    CHECK(TexCache::CachedMipLevels(5, 1, "laradarmast", true, false, false) == 5);
    CHECK(TexCache::CachedMipLevels(1, 1, "cj_brick", true, false, false) == 1);
    CHECK(TexCache::CachedMipLevels(5, 1, "mp_carter_cage", true, false, true) == 1);
    CHECK(TexCache::CachedMipLevels(5, 1, "fire_esc_fence", true, false, true) == 1);
    CHECK(TexCache::CachedMipLevels(5, 1, "Gen_Meshfencing", true, false, true) == 1);
    CHECK(TexCache::CachedMipLevels(5, 5, "authored_alpha", true, false, true) == 5);
    CHECK(TexCache::CachedMipLevels(5, 1, "radar00", true, false, false) == 1);
    CHECK(TexCache::CachedMipLevels(5, 1, "radar00", true, false, true) == 1);
    CHECK(TexCache::CachedMipLevels(5, 1, "RADAR143", true, false, false) == 1);
    CHECK(TexCache::CachedMipLevels(5, 5, "RADAR143", true, false, true) == 1);

    // Loose grass keeps cached mips with alpha; loose UI requires authored mip levels.
    CHECK(TexCache::CachedMipLevels(4, 1, "txgrass1_3", false, true, false) == 4);
    CHECK(TexCache::CachedMipLevels(4, 1, "txgrass1_3", false, true, true) == 4);
    CHECK(TexCache::CachedMipLevels(7, 1, "font2", false, false, false) == 1);
    CHECK(TexCache::CachedMipLevels(7, 1, "font2", false, false, true) == 1);
    CHECK(TexCache::CachedMipLevels(4, 1, "radardisc", false, false, true) == 1);
    CHECK(TexCache::CachedMipLevels(7, 1, "back2", false, false, false) == 1);
    CHECK(TexCache::CachedMipLevels(4, 4, "authored", false, false, false) == 4);
    CHECK(TexCache::CachedMipLevels(4, 4, "authored", false, false, true) == 4);
}

}  // namespace

int main()
{
    TexCache::Initialise();
    TestDxt();
    TestUncompressed();
    TestPalettes();
    TestDownsample();
    TestMips();
    TestOrientation();
    TestEtcReference();
    TestEtcLayout();
    TestDictionary();
    TestMalformed();
    TestNativeHeader();
    TestPack();
    TestLookup();
    TestImg();
    TestMipPolicy();
    if (failures) {
        fprintf(stderr, "%d texcache check(s) failed\n", failures);
        return 1;
    }
    printf("texcache: all checks passed\n");
    return 0;
}
