#include "texcache.h"

#include "etc1_fast.h"
#include "rg_etc1.h"

#include <stdlib.h>
#include <string.h>

namespace TexCache {

namespace {

const uint32_t D3DFMT_A8R8G8B8 = 21;
const uint32_t D3DFMT_X8R8G8B8 = 22;
const uint32_t D3DFMT_R5G6B5 = 23;
const uint32_t D3DFMT_X1R5G5B5 = 24;
const uint32_t D3DFMT_A1R5G5B5 = 25;
const uint32_t D3DFMT_A4R4G4B4 = 26;
const uint32_t D3DFMT_P8 = 41;
const uint32_t D3DFMT_L8 = 50;
const uint32_t D3DFMT_DXT1 = 0x31545844;
const uint32_t D3DFMT_DXT2 = 0x32545844;
const uint32_t D3DFMT_DXT3 = 0x33545844;
const uint32_t D3DFMT_DXT4 = 0x34545844;
const uint32_t D3DFMT_DXT5 = 0x35545844;

const uint32_t PLATFORM_D3D8 = 8;
const uint32_t PLATFORM_D3D9 = 9;

const uint32_t RASTER_PIXEL_MASK = 0x0f00;
const uint32_t RASTER_1555 = 0x0100;
const uint32_t RASTER_565 = 0x0200;
const uint32_t RASTER_4444 = 0x0300;
const uint32_t RASTER_LUM8 = 0x0400;
const uint32_t RASTER_8888 = 0x0500;
const uint32_t RASTER_888 = 0x0600;
const uint32_t RASTER_555 = 0x0a00;
const uint32_t RASTER_PAL8 = 0x2000;
const uint32_t RASTER_PAL4 = 0x4000;

const uint32_t SOURCE_HEADER_BYTES = 88;
const uint32_t CHUNK_HEADER_BYTES = 12;

bool PowerOfTwo(unsigned value)
{
    return value && !(value & (value - 1));
}

unsigned LevelSize(unsigned size, unsigned level)
{
    size >>= level;
    return size ? size : 1;
}

bool IsDxt(int format)
{
    return format >= PIXEL_DXT1 && format <= PIXEL_DXT5;
}

int DxtFormat(uint32_t fourcc)
{
    switch (fourcc) {
    case D3DFMT_DXT1:
        return PIXEL_DXT1;
    case D3DFMT_DXT2:
        return PIXEL_DXT2;
    case D3DFMT_DXT3:
        return PIXEL_DXT3;
    case D3DFMT_DXT4:
        return PIXEL_DXT4;
    case D3DFMT_DXT5:
        return PIXEL_DXT5;
    default:
        return PIXEL_UNKNOWN;
    }
}

int RasterPixelFormat(uint32_t rasterFormat)
{
    if (rasterFormat & RASTER_PAL8)
        return PIXEL_PAL8;
    if (rasterFormat & RASTER_PAL4)
        return PIXEL_PAL4;
    switch (rasterFormat & RASTER_PIXEL_MASK) {
    case RASTER_1555:
        return PIXEL_1555;
    case RASTER_565:
        return PIXEL_565;
    case RASTER_4444:
        return PIXEL_4444;
    case RASTER_LUM8:
        return PIXEL_LUM8;
    case RASTER_8888:
        return PIXEL_8888;
    case RASTER_888:
        return PIXEL_888;
    case RASTER_555:
        return PIXEL_555;
    default:
        return PIXEL_UNKNOWN;
    }
}

int D3D9PixelFormat(uint32_t d3dFormat, uint32_t rasterFormat)
{
    if (rasterFormat & (RASTER_PAL8 | RASTER_PAL4))
        return RasterPixelFormat(rasterFormat);
    switch (d3dFormat) {
    case D3DFMT_A8R8G8B8:
        return PIXEL_8888;
    case D3DFMT_X8R8G8B8:
        return PIXEL_888;
    case D3DFMT_R5G6B5:
        return PIXEL_565;
    case D3DFMT_X1R5G5B5:
        return PIXEL_555;
    case D3DFMT_A1R5G5B5:
        return PIXEL_1555;
    case D3DFMT_A4R4G4B4:
        return PIXEL_4444;
    case D3DFMT_L8:
        return PIXEL_LUM8;
    case D3DFMT_P8:
        return PIXEL_PAL8;
    default:
        return DxtFormat(d3dFormat);
    }
}

unsigned BytesPerPixel(int format)
{
    switch (format) {
    case PIXEL_8888:
    case PIXEL_888:
        return 4;
    case PIXEL_565:
    case PIXEL_1555:
    case PIXEL_555:
    case PIXEL_4444:
        return 2;
    default:
        return 1;
    }
}

uint8_t Expand5(unsigned value)
{
    return (uint8_t)((value << 3) | (value >> 2));
}

uint8_t Expand6(unsigned value)
{
    return (uint8_t)((value << 2) | (value >> 4));
}

void Expand565(uint16_t pixel, uint8_t *rgb)
{
    rgb[0] = Expand5((pixel >> 11) & 31);
    rgb[1] = Expand6((pixel >> 5) & 63);
    rgb[2] = Expand5(pixel & 31);
}

// S3TC colour block, interpolation truncated
void DecodeColorBlock(const uint8_t *block, bool fourColor, bool punchThrough, uint8_t pixels[16][4])
{
    uint8_t colors[4][4];
    uint16_t first = Read16(block);
    uint16_t second = Read16(block + 2);
    Expand565(first, colors[0]);
    Expand565(second, colors[1]);
    colors[0][3] = colors[1][3] = 255;
    if (fourColor || first > second) {
        for (int channel = 0; channel < 3; channel++) {
            colors[2][channel] = (uint8_t)((2 * colors[0][channel] + colors[1][channel]) / 3);
            colors[3][channel] = (uint8_t)((colors[0][channel] + 2 * colors[1][channel]) / 3);
        }
        colors[2][3] = colors[3][3] = 255;
    } else {
        for (int channel = 0; channel < 3; channel++) {
            colors[2][channel] = (uint8_t)((colors[0][channel] + colors[1][channel]) / 2);
            colors[3][channel] = 0;
        }
        colors[2][3] = 255;
        colors[3][3] = punchThrough ? 0 : 255;
    }
    uint32_t indices = Read32(block + 4);
    for (int pixel = 0; pixel < 16; pixel++)
        memcpy(pixels[pixel], colors[(indices >> (pixel * 2)) & 3], 4);
}

void DecodeExplicitAlpha(const uint8_t *block, uint8_t pixels[16][4])
{
    for (int pixel = 0; pixel < 16; pixel++) {
        unsigned alpha = (block[pixel / 2] >> ((pixel & 1) * 4)) & 15;
        pixels[pixel][3] = (uint8_t)(alpha * 17);
    }
}

void DecodeInterpolatedAlpha(const uint8_t *block, uint8_t pixels[16][4])
{
    unsigned alpha[8];
    alpha[0] = block[0];
    alpha[1] = block[1];
    if (alpha[0] > alpha[1]) {
        for (unsigned i = 1; i < 7; i++)
            alpha[i + 1] = ((7 - i) * alpha[0] + i * alpha[1]) / 7;
    } else {
        for (unsigned i = 1; i < 5; i++)
            alpha[i + 1] = ((5 - i) * alpha[0] + i * alpha[1]) / 5;
        alpha[6] = 0;
        alpha[7] = 255;
    }
    uint64_t bits = 0;
    for (int i = 0; i < 6; i++)
        bits |= (uint64_t)block[2 + i] << (8 * i);
    for (int pixel = 0; pixel < 16; pixel++)
        pixels[pixel][3] = (uint8_t)alpha[(bits >> (3 * pixel)) & 7];
}

void DecodeDxt(const SourceTexture &texture, const uint8_t *data, unsigned width, unsigned height, uint8_t *rgba)
{
    int format = texture.pixelFormat;
    unsigned blockBytes = format == PIXEL_DXT1 ? 8 : 16;
    unsigned blocksWide = (width + 3) / 4;
    for (unsigned by = 0; by < (height + 3) / 4; by++) {
        for (unsigned bx = 0; bx < blocksWide; bx++) {
            const uint8_t *block = data + (by * blocksWide + bx) * blockBytes;
            uint8_t pixels[16][4];
            if (format == PIXEL_DXT1) {
                DecodeColorBlock(block, false, texture.declaredAlpha, pixels);
            } else {
                DecodeColorBlock(block + 8, true, false, pixels);
                if (format == PIXEL_DXT2 || format == PIXEL_DXT3)
                    DecodeExplicitAlpha(block, pixels);
                else
                    DecodeInterpolatedAlpha(block, pixels);
            }
            for (unsigned py = 0; py < 4; py++) {
                for (unsigned px = 0; px < 4; px++) {
                    unsigned x = bx * 4 + px;
                    unsigned y = by * 4 + py;
                    if (x < width && y < height)
                        memcpy(rgba + (y * width + x) * 4, pixels[py * 4 + px], 4);
                }
            }
        }
    }
}

void DecodePixel(const SourceTexture &texture, const uint8_t *source, uint8_t *output)
{
    uint16_t pixel;
    switch (texture.pixelFormat) {
    case PIXEL_8888:
    case PIXEL_888:
        output[0] = source[2];
        output[1] = source[1];
        output[2] = source[0];
        output[3] = texture.pixelFormat == PIXEL_8888 ? source[3] : 255;
        break;
    case PIXEL_565:
        Expand565(Read16(source), output);
        output[3] = 255;
        break;
    case PIXEL_1555:
    case PIXEL_555:
        pixel = Read16(source);
        output[0] = Expand5((pixel >> 10) & 31);
        output[1] = Expand5((pixel >> 5) & 31);
        output[2] = Expand5(pixel & 31);
        output[3] = texture.pixelFormat == PIXEL_1555 && !(pixel & 0x8000) ? 0 : 255;
        break;
    case PIXEL_4444:
        pixel = Read16(source);
        output[0] = (uint8_t)(((pixel >> 8) & 15) * 17);
        output[1] = (uint8_t)(((pixel >> 4) & 15) * 17);
        output[2] = (uint8_t)((pixel & 15) * 17);
        output[3] = (uint8_t)(((pixel >> 12) & 15) * 17);
        break;
    case PIXEL_LUM8:
        output[0] = output[1] = output[2] = source[0];
        output[3] = 255;
        break;
    default:
        memcpy(output, texture.palette + (source[0] & (texture.paletteEntries - 1)) * 4, 4);
        break;
    }
}

uint8_t Alpha4(uint8_t alpha)
{
    return (uint8_t)((alpha * 15 + 127) / 255);
}

// Pack one 4x4 block, little-endian
void EncodeBlock(const uint8_t *rgba, unsigned width, unsigned x0, unsigned y0, bool alpha, uint8_t *output,
                 int encoder)
{
    uint8_t block[4 * 4 * 4];
    uint8_t alphaBits[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    for (unsigned y = 0; y < 4; y++) {
        for (unsigned x = 0; x < 4; x++) {
            const uint8_t *pixel = rgba + ((y0 + y) * width + x0 + x) * 4;
            uint8_t *target = block + y * 16 + x * 4;
            target[0] = pixel[0];
            target[1] = pixel[1];
            target[2] = pixel[2];
            target[3] = 255;
            if (alpha)
                alphaBits[2 * x + y / 2] |= (uint8_t)(Alpha4(pixel[3]) << ((y & 1) * 4));
        }
    }
    uint8_t packed[8];
    unsigned int pixels[16];
    memcpy(pixels, block, sizeof(pixels));
    // Same byte order from both encoders
    if (encoder == ENCODER_FAST_WORST) {
        PackEtc1Fast(packed, pixels, ETC1_FAST_REFINE_WORST);
    } else if (encoder == ENCODER_FAST_NONE) {
        PackEtc1Fast(packed, pixels, ETC1_FAST_REFINE_NONE);
    } else if (encoder == ENCODER_FAST_ALL) {
        PackEtc1Fast(packed, pixels, ETC1_FAST_REFINE_ALL);
    } else {
        rg_etc1::etc1_pack_params params;
        params.clear();
        params.m_quality = encoder == ENCODER_LOW ? rg_etc1::cLowQuality : rg_etc1::cMediumQuality;
        params.m_dithering = false;
        rg_etc1::pack_etc1_block(packed, pixels, params);
    }
    if (alpha) {
        memcpy(output, alphaBits, 8);
        output += 8;
    }
    for (int i = 0; i < 8; i++)
        output[i] = packed[7 - i];
}

void DecodeBlock(const uint8_t *data, bool alpha, unsigned width, unsigned x0, unsigned y0, uint8_t *rgba)
{
    const uint8_t *alphaBits = data;
    if (alpha)
        data += 8;
    uint8_t packed[8];
    for (int i = 0; i < 8; i++)
        packed[i] = data[7 - i];
    unsigned int pixels[16];
    rg_etc1::unpack_etc1_block(packed, pixels, false);
    for (unsigned y = 0; y < 4; y++) {
        for (unsigned x = 0; x < 4; x++) {
            uint8_t *target = rgba + ((y0 + y) * width + x0 + x) * 4;
            memcpy(target, (const uint8_t *)pixels + (y * 4 + x) * 4, 3);
            if (alpha) {
                unsigned nibble = (alphaBits[2 * x + y / 2] >> ((y & 1) * 4)) & 15;
                target[3] = (uint8_t)(nibble * 17);
            } else {
                target[3] = 255;
            }
        }
    }
}

void CopyName(char *destination, const uint8_t *source)
{
    memcpy(destination, source, 32);
    destination[31] = '\0';
}

bool ReadChunk(const uint8_t *data, size_t bytes, size_t offset, uint32_t *type, uint32_t *length)
{
    if (offset > bytes || bytes - offset < CHUNK_HEADER_BYTES)
        return false;
    *type = Read32(data + offset);
    *length = Read32(data + offset + 4);
    return *length <= bytes - offset - CHUNK_HEADER_BYTES;
}

bool AppendChunk(Buffer *output, uint32_t type, uint32_t length)
{
    uint8_t header[CHUNK_HEADER_BYTES];
    Write32(header, type);
    Write32(header + 4, length);
    Write32(header + 8, RW_LIBRARY_STAMP);
    return output->Append(header, sizeof(header));
}

}  // namespace

const char *StatusText(int status)
{
    switch (status) {
    case OK:
        return "ok";
    case ERR_TRUNCATED:
        return "truncated data";
    case ERR_CHUNK:
        return "unexpected chunk";
    case ERR_PLATFORM:
        return "unsupported platform";
    case ERR_FORMAT:
        return "unsupported raster format";
    case ERR_DIMENSIONS:
        return "unsupported dimensions";
    case ERR_LEVEL:
        return "invalid level data";
    case ERR_PALETTE:
        return "invalid palette";
    case ERR_MEMORY:
        return "out of memory";
    case ERR_MAGIC:
        return "not a texture cache";
    case ERR_VERSION:
        return "unsupported cache version";
    case ERR_CHECKSUM:
        return "checksum mismatch";
    case ERR_RANGE:
        return "value out of range";
    case ERR_CANCELLED:
        return "cancelled";
    case ERR_INCOMPLETE:
        return "incomplete source";
    case ERR_NO_SPACE:
        return "no space left on device";
    default:
        return "unknown error";
    }
}

const char *EncoderName(int encoder)
{
    static const char *const names[ENCODER_COUNT] = {"medium", "low", "fast-worst", "fast-none", "fast-all"};
    return encoder >= 0 && encoder < ENCODER_COUNT ? names[encoder] : "unknown";
}

const char *PixelFormatName(int format)
{
    static const char *const names[PIXEL_COUNT] = {
        "unknown", "DXT1", "DXT2", "DXT3", "DXT4", "DXT5", "8888", "888", "565", "1555", "555", "4444", "LUM8",
        "PAL8", "PAL4",
    };
    return format >= 0 && format < PIXEL_COUNT ? names[format] : names[0];
}

void Initialise()
{
    rg_etc1::pack_etc1_block_init();
}

unsigned MaxLevel(unsigned width, unsigned height)
{
    unsigned size = width < height ? width : height;
    unsigned level = 0;
    while (size > MIN_SIZE) {
        size >>= 1;
        level++;
    }
    return level;
}

uint32_t LevelOffset(uint32_t level0Bytes, unsigned level)
{
    return level ? ChainBytes(level0Bytes, level) : 0;
}

uint32_t ChainBytes(uint32_t level0Bytes, unsigned levels)
{
    uint32_t total = 0;
    for (unsigned level = 0; level < levels; level++)
        total += level0Bytes >> (2 * level);
    return total;
}

uint32_t Level0Bytes(uint8_t gpuFormat, unsigned width, unsigned height)
{
    return gpuFormat == GPU_FORMAT_ETC1A4 ? width * height : width * height / 2;
}

uint32_t EncodedBytes(bool alpha, unsigned width, unsigned height)
{
    return Level0Bytes(alpha ? GPU_FORMAT_ETC1A4 : GPU_FORMAT_ETC1, width, height);
}

int ParseTexture(const uint8_t *data, size_t bytes, SourceTexture *texture)
{
    memset(texture, 0, sizeof(*texture));
    if (bytes < SOURCE_HEADER_BYTES)
        return ERR_TRUNCATED;
    texture->platform = Read32(data);
    if (texture->platform != PLATFORM_D3D8 && texture->platform != PLATFORM_D3D9)
        return ERR_PLATFORM;
    texture->filterAddressing = Read32(data + 4);
    CopyName(texture->name, data + 8);
    CopyName(texture->mask, data + 40);
    texture->rasterFormat = Read32(data + 72);
    texture->width = Read16(data + 80);
    texture->height = Read16(data + 82);
    texture->depth = data[84];
    texture->levels = data[85];
    texture->flags = data[87];

    uint32_t field = Read32(data + 76);
    if (texture->platform == PLATFORM_D3D9) {
        texture->d3dFormat = field;
        texture->pixelFormat = D3D9PixelFormat(field, texture->rasterFormat);
        texture->declaredAlpha = (texture->flags & 1) != 0 || field == D3DFMT_A8R8G8B8 ||
                                 field == D3DFMT_A1R5G5B5 || field == D3DFMT_A4R4G4B4 ||
                                 (IsDxt(texture->pixelFormat) && texture->pixelFormat != PIXEL_DXT1);
    } else {
        static const uint32_t fourcc[6] = {0, D3DFMT_DXT1, D3DFMT_DXT2, D3DFMT_DXT3, D3DFMT_DXT4, D3DFMT_DXT5};
        unsigned compression = texture->flags;
        if (compression > 5)
            return ERR_FORMAT;
        texture->d3dFormat = fourcc[compression];
        texture->pixelFormat = compression ? DxtFormat(fourcc[compression]) : RasterPixelFormat(texture->rasterFormat);
        texture->declaredAlpha = field != 0 || (IsDxt(texture->pixelFormat) && texture->pixelFormat != PIXEL_DXT1);
    }
    if (texture->pixelFormat == PIXEL_UNKNOWN)
        return ERR_FORMAT;
    if (texture->pixelFormat == PIXEL_888 || texture->pixelFormat == PIXEL_565 ||
        texture->pixelFormat == PIXEL_555 || texture->pixelFormat == PIXEL_LUM8)
        texture->declaredAlpha = false;
    if (!PowerOfTwo(texture->width) || !PowerOfTwo(texture->height) || texture->width > MAX_SIZE ||
        texture->height > MAX_SIZE)
        return ERR_DIMENSIONS;
    if (texture->levels == 0 || texture->levels > MAX_SOURCE_LEVELS)
        return ERR_LEVEL;

    size_t offset = SOURCE_HEADER_BYTES;
    if (texture->pixelFormat == PIXEL_PAL8 || texture->pixelFormat == PIXEL_PAL4) {
        texture->paletteEntries = texture->pixelFormat == PIXEL_PAL8 ? 256 : 32;
        if (bytes - offset < texture->paletteEntries * 4)
            return ERR_PALETTE;
        texture->palette = data + offset;
        offset += texture->paletteEntries * 4;
    }
    for (unsigned level = 0; level < texture->levels; level++) {
        if (bytes - offset < 4)
            return ERR_TRUNCATED;
        uint32_t size = Read32(data + offset);
        offset += 4;
        if (size > bytes - offset)
            return ERR_TRUNCATED;
        texture->levelData[level] = data + offset;
        texture->levelBytes[level] = size;
        offset += size;
    }
    return OK;
}

uint32_t SourceLevelBytes(const SourceTexture &texture, unsigned level)
{
    unsigned width = LevelSize(texture.width, level);
    unsigned height = LevelSize(texture.height, level);
    if (IsDxt(texture.pixelFormat))
        return ((width + 3) / 4) * ((height + 3) / 4) * (texture.pixelFormat == PIXEL_DXT1 ? 8 : 16);
    if (texture.pixelFormat == PIXEL_PAL4)
        return (width * height + 1) / 2;
    return width * height * BytesPerPixel(texture.pixelFormat);
}

int DecodeLevel(const SourceTexture &texture, unsigned level, uint8_t *rgba)
{
    if (level >= texture.levels || texture.levelBytes[level] < SourceLevelBytes(texture, level))
        return ERR_LEVEL;
    unsigned width = LevelSize(texture.width, level);
    unsigned height = LevelSize(texture.height, level);
    const uint8_t *data = texture.levelData[level];
    uint32_t bytes = texture.levelBytes[level];

    if (IsDxt(texture.pixelFormat)) {
        DecodeDxt(texture, data, width, height, rgba);
    } else if (texture.pixelFormat == PIXEL_PAL4 && bytes < width * height) {
        for (unsigned i = 0; i < width * height; i++) {
            unsigned index = (data[i / 2] >> ((i & 1) * 4)) & 15;
            memcpy(rgba + i * 4, texture.palette + index * 4, 4);
        }
    } else {
        unsigned pixelBytes = BytesPerPixel(texture.pixelFormat);
        unsigned pitch = width * pixelBytes;
        if (bytes % height == 0 && bytes / height > pitch)
            pitch = bytes / height;
        for (unsigned y = 0; y < height; y++)
            for (unsigned x = 0; x < width; x++)
                DecodePixel(texture, data + y * pitch + x * pixelBytes, rgba + (y * width + x) * 4);
    }
    if (!texture.declaredAlpha)
        for (unsigned i = 0; i < width * height; i++)
            rgba[i * 4 + 3] = 255;
    return OK;
}

void Downsample(const uint8_t *source, unsigned width, unsigned height, bool alpha, uint8_t *destination)
{
    unsigned outWidth = width / 2;
    unsigned outHeight = height / 2;
    for (unsigned y = 0; y < outHeight; y++) {
        for (unsigned x = 0; x < outWidth; x++) {
            const uint8_t *p[4];
            p[0] = source + ((2 * y) * width + 2 * x) * 4;
            p[1] = p[0] + 4;
            p[2] = p[0] + width * 4;
            p[3] = p[2] + 4;
            uint8_t *out = destination + (y * outWidth + x) * 4;
            unsigned alphaSum = p[0][3] + p[1][3] + p[2][3] + p[3][3];
            for (int channel = 0; channel < 3; channel++) {
                if (alpha && alphaSum) {
                    unsigned sum = 0;
                    for (int i = 0; i < 4; i++)
                        sum += p[i][channel] * p[i][3];
                    out[channel] = (uint8_t)((sum + alphaSum / 2) / alphaSum);
                } else {
                    out[channel] = (uint8_t)((p[0][channel] + p[1][channel] + p[2][channel] + p[3][channel] + 2) / 4);
                }
            }
            out[3] = (uint8_t)((alphaSum + 2) / 4);
        }
    }
}

void FlipRows(uint8_t *rgba, unsigned width, unsigned height)
{
    size_t pitch = (size_t)width * 4;
    for (unsigned y = 0; y < height / 2; y++) {
        uint8_t *top = rgba + y * pitch;
        uint8_t *bottom = rgba + (height - 1 - y) * pitch;
        for (size_t i = 0; i < pitch; i++) {
            uint8_t swap = top[i];
            top[i] = bottom[i];
            bottom[i] = swap;
        }
    }
}

bool EncodeEtc(const uint8_t *rgba, unsigned width, unsigned height, bool alpha, uint8_t *output, int encoder,
               ConvertProceed proceed)
{
    unsigned blockBytes = alpha ? 16 : 8;
    for (unsigned ty = 0; ty < height / 8; ty++)
        for (unsigned tx = 0; tx < width / 8; tx++) {
            if (proceed && !proceed())
                return false;
            for (unsigned block = 0; block < 4; block++) {
                EncodeBlock(rgba, width, tx * 8 + (block & 1) * 4, ty * 8 + (block >> 1) * 4, alpha, output,
                            encoder);
                output += blockBytes;
            }
        }
    return true;
}

void DecodeEtc(const uint8_t *data, unsigned width, unsigned height, bool alpha, uint8_t *rgba)
{
    unsigned blockBytes = alpha ? 16 : 8;
    for (unsigned ty = 0; ty < height / 8; ty++)
        for (unsigned tx = 0; tx < width / 8; tx++)
            for (unsigned block = 0; block < 4; block++) {
                DecodeBlock(data, alpha, width, tx * 8 + (block & 1) * 4, ty * 8 + (block >> 1) * 4, rgba);
                data += blockBytes;
            }
}

void WriteNativeHeader(const NativeHeader &header, uint8_t *output)
{
    memset(output, 0, NATIVE_HEADER_BYTES);
    Write32(output, NATIVE_PLATFORM);
    Write32(output + 4, header.filterAddressing);
    memcpy(output + 8, header.name, 32);
    memcpy(output + 40, header.mask, 32);
    Write32(output + 72, header.rasterFormat);
    Write16(output + 76, header.width);
    Write16(output + 78, header.height);
    Write16(output + 80, header.sourceWidth);
    Write16(output + 82, header.sourceHeight);
    output[84] = header.gpuFormat;
    output[85] = header.levels;
    output[86] = header.sourceLevels;
    output[87] = header.flags;
    output[88] = header.keptLevels;
    output[89] = header.sourcePlatform;
    Write32(output + 92, header.sourceD3DFormat);
    Write32(output + 96, header.payloadBytes);
}

int ReadNativeHeader(const uint8_t *data, size_t bytes, NativeHeader *header)
{
    memset(header, 0, sizeof(*header));
    if (bytes < NATIVE_HEADER_BYTES)
        return ERR_TRUNCATED;
    if (Read32(data) != NATIVE_PLATFORM)
        return ERR_PLATFORM;
    header->filterAddressing = Read32(data + 4);
    CopyName(header->name, data + 8);
    CopyName(header->mask, data + 40);
    header->rasterFormat = Read32(data + 72);
    header->width = Read16(data + 76);
    header->height = Read16(data + 78);
    header->sourceWidth = Read16(data + 80);
    header->sourceHeight = Read16(data + 82);
    header->gpuFormat = data[84];
    header->levels = data[85];
    header->sourceLevels = data[86];
    header->flags = data[87];
    header->keptLevels = data[88];
    header->sourcePlatform = data[89];
    header->sourceD3DFormat = Read32(data + 92);
    header->payloadBytes = Read32(data + 96);
    if (header->gpuFormat != GPU_FORMAT_ETC1 && header->gpuFormat != GPU_FORMAT_ETC1A4)
        return ERR_FORMAT;
    if (!PowerOfTwo(header->width) || !PowerOfTwo(header->height) || header->width < MIN_SIZE ||
        header->height < MIN_SIZE || header->width > MAX_SIZE || header->height > MAX_SIZE)
        return ERR_DIMENSIONS;
    if (header->levels == 0 || header->levels > MaxLevel(header->width, header->height) + 1)
        return ERR_LEVEL;
    if (header->payloadBytes != ChainBytes(Level0Bytes(header->gpuFormat, header->width, header->height), header->levels))
        return ERR_RANGE;
    if (header->payloadBytes > bytes - NATIVE_HEADER_BYTES)
        return ERR_TRUNCATED;
    return OK;
}

// Decode source levels, generate mipmaps, and populate native header before encoding.
int PrepareTexture(const SourceTexture &texture, PreparedTexture *prepared)
{
    memset(prepared, 0, sizeof(*prepared));
    if (texture.levelBytes[0] < SourceLevelBytes(texture, 0))
        return ERR_LEVEL;
    unsigned width = texture.width < MIN_SIZE ? MIN_SIZE : texture.width;
    unsigned height = texture.height < MIN_SIZE ? MIN_SIZE : texture.height;
    bool upscaled = width != texture.width || height != texture.height;
    unsigned levels = MaxLevel(width, height) + 1;

    size_t chainPixels = 0;
    size_t *levelOffsets = prepared->levelOffsets;
    for (unsigned level = 0; level < levels; level++) {
        levelOffsets[level] = chainPixels * 4;
        chainPixels += (size_t)(width >> level) * (height >> level);
    }
    uint8_t *chain = (uint8_t *)malloc(chainPixels * 4);
    uint8_t *small = upscaled ? (uint8_t *)malloc(texture.width * texture.height * 4) : NULL;
    if (!chain || (upscaled && !small)) {
        free(chain);
        free(small);
        return ERR_MEMORY;
    }

    if (upscaled) {
        DecodeLevel(texture, 0, small);
        unsigned stepX = width / texture.width;
        unsigned stepY = height / texture.height;
        for (unsigned y = 0; y < height; y++)
            for (unsigned x = 0; x < width; x++)
                memcpy(chain + (y * width + x) * 4, small + ((y / stepY) * texture.width + x / stepX) * 4, 4);
        free(small);
    } else {
        DecodeLevel(texture, 0, chain);
    }

    unsigned kept = 1;
    bool keeping = !upscaled;
    for (unsigned level = 1; level < levels; level++) {
        uint8_t *target = chain + levelOffsets[level];
        if (keeping && level < texture.levels && texture.levelBytes[level] >= SourceLevelBytes(texture, level)) {
            DecodeLevel(texture, level, target);
            kept++;
        } else {
            keeping = false;
            Downsample(chain + levelOffsets[level - 1], width >> (level - 1), height >> (level - 1),
                       texture.declaredAlpha, target);
        }
    }

    bool alpha = false;
    if (texture.declaredAlpha)
        for (size_t i = 0; i < chainPixels && !alpha; i++)
            alpha = Alpha4(chain[i * 4 + 3]) < 15;

    NativeHeader &header = prepared->header;
    header.filterAddressing = texture.filterAddressing;
    memcpy(header.name, texture.name, 32);
    memcpy(header.mask, texture.mask, 32);
    header.rasterFormat = texture.rasterFormat;
    header.width = (uint16_t)width;
    header.height = (uint16_t)height;
    header.sourceWidth = (uint16_t)texture.width;
    header.sourceHeight = (uint16_t)texture.height;
    header.gpuFormat = alpha ? GPU_FORMAT_ETC1A4 : GPU_FORMAT_ETC1;
    header.levels = (uint8_t)levels;
    header.sourceLevels = (uint8_t)texture.levels;
    header.flags = (uint8_t)((texture.declaredAlpha ? NATIVE_DECLARED_ALPHA : 0) | (alpha ? NATIVE_STORED_ALPHA : 0) |
                             (kept < levels ? NATIVE_GENERATED_LEVELS : 0) | (upscaled ? NATIVE_UPSCALED : 0));
    header.keptLevels = (uint8_t)kept;
    header.sourcePlatform = (uint8_t)texture.platform;
    header.sourceD3DFormat = texture.d3dFormat;
    header.payloadBytes = ChainBytes(Level0Bytes(header.gpuFormat, width, height), levels);
    for (unsigned level = 0; level < levels; level++)
        FlipRows(chain + levelOffsets[level], width >> level, height >> level);
    prepared->chain = chain;
    prepared->chainPixels = chainPixels;
    return OK;
}

bool EncodePrepared(const PreparedTexture &prepared, uint8_t *payload, int encoder, ConvertProceed proceed)
{
    const NativeHeader &header = prepared.header;
    bool alpha = header.gpuFormat == GPU_FORMAT_ETC1A4;
    uint32_t level0 = Level0Bytes(header.gpuFormat, header.width, header.height);
    for (unsigned level = 0; level < header.levels; level++)
        if (!EncodeEtc(prepared.chain + prepared.levelOffsets[level], header.width >> level, header.height >> level,
                       alpha, payload + LevelOffset(level0, level), encoder, proceed))
            return false;
    return true;
}

void FreePrepared(PreparedTexture *prepared)
{
    free(prepared->chain);
    prepared->chain = NULL;
}

int ConvertTexture(const SourceTexture &texture, Buffer *output, ConvertStats *stats, int encoder,
                   ConvertProceed proceed)
{
    PreparedTexture prepared;
    int status = PrepareTexture(texture, &prepared);
    if (status != OK)
        return status;
    const NativeHeader &header = prepared.header;
    uint8_t *target = output->Grow(NATIVE_HEADER_BYTES + header.payloadBytes);
    if (!target) {
        FreePrepared(&prepared);
        return ERR_MEMORY;
    }
    WriteNativeHeader(header, target);
    bool encoded = EncodePrepared(prepared, target + NATIVE_HEADER_BYTES, encoder, proceed);
    FreePrepared(&prepared);
    if (!encoded)
        return ERR_CANCELLED;

    if (stats) {
        bool alpha = header.gpuFormat == GPU_FORMAT_ETC1A4;
        stats->textures++;
        if (alpha)
            stats->etc1a4++;
        else
            stats->etc1++;
        stats->keptLevels += header.keptLevels;
        stats->generatedLevels += header.levels - header.keptLevels;
        if (header.flags & NATIVE_UPSCALED)
            stats->upscaled++;
        stats->sourceFormats[texture.pixelFormat]++;
        stats->payloadBytes += header.payloadBytes;
        stats->pixels += prepared.chainPixels;
    }
    return OK;
}

int ConvertDictionary(const uint8_t *data, size_t bytes, Buffer *output, unsigned *textures, ConvertStats *stats,
                      int encoder, ConvertProceed proceed)
{
    uint32_t type, length;
    if (!ReadChunk(data, bytes, 0, &type, &length))
        return ERR_TRUNCATED;
    if (type != RW_TEXDICTIONARY)
        return ERR_CHUNK;
    size_t end = CHUNK_HEADER_BYTES + length;
    size_t offset = CHUNK_HEADER_BYTES;
    if (!ReadChunk(data, end, offset, &type, &length))
        return ERR_TRUNCATED;
    if (type != RW_STRUCT)
        return ERR_CHUNK;
    if (length < 4)
        return ERR_TRUNCATED;
    unsigned count = Read16(data + offset + CHUNK_HEADER_BYTES);
    offset += CHUNK_HEADER_BYTES + length;

    size_t start = output->Size();
    if (!AppendChunk(output, RW_TEXDICTIONARY, 0) || !AppendChunk(output, RW_STRUCT, 4))
        return ERR_MEMORY;
    uint8_t info[4];
    Write16(info, (uint16_t)count);
    Write16(info + 2, 0);
    if (!output->Append(info, sizeof(info)))
        return ERR_MEMORY;

    ConvertStats local;
    memset(&local, 0, sizeof(local));
    for (unsigned i = 0; i < count; i++) {
        for (;;) {
            if (!ReadChunk(data, end, offset, &type, &length))
                return ERR_TRUNCATED;
            if (type == RW_TEXTURENATIVE)
                break;
            offset += CHUNK_HEADER_BYTES + length;
        }
        size_t nativeEnd = offset + CHUNK_HEADER_BYTES + length;
        size_t structOffset = offset + CHUNK_HEADER_BYTES;
        offset = nativeEnd;
        if (!ReadChunk(data, nativeEnd, structOffset, &type, &length))
            return ERR_TRUNCATED;
        if (type != RW_STRUCT)
            return ERR_CHUNK;

        SourceTexture texture;
        int status = ParseTexture(data + structOffset + CHUNK_HEADER_BYTES, length, &texture);
        if (status != OK)
            return status;
        size_t nativeStart = output->Size();
        if (!AppendChunk(output, RW_TEXTURENATIVE, 0) || !AppendChunk(output, RW_STRUCT, 0))
            return ERR_MEMORY;
        status = ConvertTexture(texture, output, &local, encoder, proceed);
        if (status != OK)
            return status;
        uint32_t structBytes = (uint32_t)(output->Size() - nativeStart - 2 * CHUNK_HEADER_BYTES);
        if (!AppendChunk(output, RW_EXTENSION, 0))
            return ERR_MEMORY;
        Write32(output->Data() + nativeStart + 4, (uint32_t)(output->Size() - nativeStart - CHUNK_HEADER_BYTES));
        Write32(output->Data() + nativeStart + CHUNK_HEADER_BYTES + 4, structBytes);
    }
    if (!AppendChunk(output, RW_EXTENSION, 0))
        return ERR_MEMORY;
    Write32(output->Data() + start + 4, (uint32_t)(output->Size() - start - CHUNK_HEADER_BYTES));

    if (textures)
        *textures = count;
    if (stats) {
        stats->textures += local.textures;
        stats->etc1 += local.etc1;
        stats->etc1a4 += local.etc1a4;
        stats->keptLevels += local.keptLevels;
        stats->generatedLevels += local.generatedLevels;
        stats->upscaled += local.upscaled;
        for (int format = 0; format < PIXEL_COUNT; format++)
            stats->sourceFormats[format] += local.sourceFormats[format];
        stats->payloadBytes += local.payloadBytes;
        stats->pixels += local.pixels;
    }
    return OK;
}

int CheckDictionary(const uint8_t *data, size_t bytes)
{
    uint32_t type, length;
    if (!ReadChunk(data, bytes, 0, &type, &length))
        return ERR_TRUNCATED;
    if (type != RW_TEXDICTIONARY)
        return ERR_CHUNK;
    size_t end = CHUNK_HEADER_BYTES + length;
    size_t offset = CHUNK_HEADER_BYTES;
    if (!ReadChunk(data, end, offset, &type, &length) || type != RW_STRUCT || length != 4)
        return ERR_CHUNK;
    unsigned count = Read16(data + offset + CHUNK_HEADER_BYTES);
    offset += CHUNK_HEADER_BYTES + length;
    for (unsigned i = 0; i < count; i++) {
        if (!ReadChunk(data, end, offset, &type, &length) || type != RW_TEXTURENATIVE)
            return ERR_CHUNK;
        size_t nativeEnd = offset + CHUNK_HEADER_BYTES + length;
        offset += CHUNK_HEADER_BYTES;
        if (!ReadChunk(data, nativeEnd, offset, &type, &length) || type != RW_STRUCT)
            return ERR_CHUNK;
        NativeHeader header;
        int status = ReadNativeHeader(data + offset + CHUNK_HEADER_BYTES, length, &header);
        if (status != OK)
            return status;
        offset += CHUNK_HEADER_BYTES + length;
        // Written after the payload, so it shows that the payload is there
        if (!ReadChunk(data, nativeEnd, offset, &type, &length) || type != RW_EXTENSION)
            return ERR_CHUNK;
        offset = nativeEnd;
    }
    return ReadChunk(data, end, offset, &type, &length) && type == RW_EXTENSION ? OK : ERR_CHUNK;
}

}  // namespace TexCache
