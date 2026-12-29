#include "ps2_textures.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <utility>

namespace Ps2 {

namespace {

constexpr uint32_t MAX_TEXTURE_DIM = 0xFFFFu;
constexpr uint64_t MAX_SWIZZLE_PIXELS = 16u * 1024u * 1024u;
constexpr size_t MAX_BLOCK_ORDER_CACHE_ENTRIES = 32u;
constexpr size_t MAX_BLOCK_ORDER_CACHE_BYTES = 64u * 1024u * 1024u;
constexpr size_t MAX_MIP_LEVELS = 255u;

void SetError(std::string *error, const std::string &message)
{
    if (error)
        *error = message;
}

uint32_t ReadU32LE(const uint8_t *p)
{
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t ReadU64LE(const uint8_t *p)
{
    return static_cast<uint64_t>(ReadU32LE(p)) |
           (static_cast<uint64_t>(ReadU32LE(p + 4)) << 32);
}

void AppendU16LE(std::vector<uint8_t> &out, uint16_t v)
{
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
}

void AppendU32LE(std::vector<uint8_t> &out, uint32_t v)
{
    out.push_back(static_cast<uint8_t>(v & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
}

std::string HexFormat(uint32_t value)
{
    char buf[16];
    std::snprintf(buf, sizeof(buf), "0x%x", value);
    return std::string(buf);
}

std::string ExtractText(const std::vector<uint8_t> &data)
{
    if (data.empty())
        return std::string();
    size_t len = 0;
    while (len < data.size() && data[len] != 0)
        ++len;
    return std::string(reinterpret_cast<const char *>(data.data()), len);
}

uint8_t ScaleAlpha(uint8_t value)
{
    const uint32_t scaled = (static_cast<uint32_t>(value) * 255u + 64u) / PS2_OPAQUE_ALPHA;
    return static_cast<uint8_t>(scaled > 255u ? 255u : scaled);
}

std::vector<uint8_t> ConvertAlpha(const uint8_t *colours, size_t size)
{
    std::vector<uint8_t> out(colours, colours + size);
    for (size_t i = 3; i < out.size(); i += 4)
        out[i] = ScaleAlpha(out[i]);
    return out;
}

std::vector<uint8_t> SplitNibbles(const uint8_t *data, size_t size)
{
    std::vector<uint8_t> out(size * 2);
    for (size_t i = 0; i < size; ++i) {
        out[i * 2] = data[i] & 0x0Fu;
        out[i * 2 + 1] = data[i] >> 4;
    }
    return out;
}

std::vector<uint8_t> PackNibbles(const std::vector<uint8_t> &indices)
{
    const size_t outSize = (indices.size() + 1u) / 2u;
    std::vector<uint8_t> out(outSize);
    for (size_t i = 0; i < outSize; ++i) {
        const uint8_t low = indices[i * 2] & 0x0Fu;
        const uint8_t high = (i * 2 + 1 < indices.size()) ? (indices[i * 2 + 1] & 0x0Fu) : 0u;
        out[i] = static_cast<uint8_t>(low | (high << 4));
    }
    return out;
}

bool GetCachedBlockOrder(uint32_t width, uint32_t height,
                         std::shared_ptr<const std::vector<uint32_t>> *out, std::string *error)
{
    using CacheKey = std::pair<uint32_t, uint32_t>;
    static std::mutex cacheMutex;
    static std::map<CacheKey, std::shared_ptr<const std::vector<uint32_t>>> cache;
    static std::deque<CacheKey> fifoOrder;
    static size_t cachedBytes = 0;

    const CacheKey key(width, height);
    {
        std::lock_guard<std::mutex> lock(cacheMutex);
        auto it = cache.find(key);
        if (it != cache.end()) {
            *out = it->second;
            return true;
        }
    }

    auto built = std::make_shared<std::vector<uint32_t>>();
    if (!BuildBlockOrder(width, height, built.get(), error))
        return false;

    const size_t entryBytes = built->size() * sizeof(uint32_t);
    std::lock_guard<std::mutex> lock(cacheMutex);
    auto existing = cache.find(key);
    if (existing != cache.end()) {
        *out = existing->second;
        return true;
    }
    if (entryBytes <= MAX_BLOCK_ORDER_CACHE_BYTES) {
        while (!fifoOrder.empty() &&
               (cache.size() >= MAX_BLOCK_ORDER_CACHE_ENTRIES ||
                cachedBytes + entryBytes > MAX_BLOCK_ORDER_CACHE_BYTES)) {
            const CacheKey victimKey = fifoOrder.front();
            fifoOrder.pop_front();
            auto victim = cache.find(victimKey);
            if (victim != cache.end()) {
                cachedBytes -= victim->second->size() * sizeof(uint32_t);
                cache.erase(victim);
            }
        }
        cache.emplace(key, built);
        fifoOrder.push_back(key);
        cachedBytes += entryBytes;
    }
    *out = built;
    return true;
}

bool PaletteEntryBytes(uint32_t depth, uint32_t raster, size_t *entryBytesOut,
                       std::string *error)
{
    const uint32_t pixelFormat = raster & RASTER_PIXEL_FORMAT_MASK;
    if (depth == 32) {
        if (pixelFormat != RASTER_DEFAULT && pixelFormat != RASTER_8888) {
            SetError(error, "unknown 32-bit raster format " + HexFormat(raster));
            return false;
        }
        if (entryBytesOut)
            *entryBytesOut = 0;
        return true;
    }
    if (depth != 4 && depth != 8) {
        SetError(error, "unknown picture depth " + std::to_string(depth));
        return false;
    }
    if (pixelFormat == RASTER_DEFAULT || pixelFormat == RASTER_8888) {
        if (entryBytesOut)
            *entryBytesOut = 4;
        return true;
    }
    if (pixelFormat == RASTER_1555) {
        if (entryBytesOut)
            *entryBytesOut = 2;
        return true;
    }
    SetError(error, "unknown " + std::to_string(depth) + "-bit raster format " + HexFormat(raster));
    return false;
}

std::vector<uint8_t> Decode1555Palette(const uint8_t *data, size_t count)
{
    std::vector<uint8_t> out(count * 4u);
    for (size_t i = 0; i < count; ++i) {
        const uint16_t pixel =
            static_cast<uint16_t>(data[i * 2u]) | (static_cast<uint16_t>(data[i * 2u + 1u]) << 8);
        const size_t base = i * 4u;
        out[base] = static_cast<uint8_t>((pixel << 3) & 0xF8u);
        out[base + 1] = static_cast<uint8_t>((pixel >> 2) & 0xF8u);
        out[base + 2] = static_cast<uint8_t>((pixel >> 7) & 0xF8u);
        out[base + 3] = (pixel & 0x8000u) ? 255u : 0u;
    }
    return out;
}

bool ReadPalette(const uint8_t *data, size_t size, uint32_t depth, uint32_t raster,
                 std::vector<uint8_t> *palette, std::string *error)
{
    size_t entryBytes = 0;
    if (!PaletteEntryBytes(depth, raster, &entryBytes, error))
        return false;
    const size_t count = (depth == 4) ? 16u : 256u;
    const size_t need = count * entryBytes;
    if (size < need) {
        SetError(error, "a " + std::to_string(depth) + "-bit palette is too short");
        return false;
    }
    if (depth == 4) {
        if (entryBytes == 2) {
            *palette = Decode1555Palette(data, 16u);
            return true;
        }
        *palette = ConvertAlpha(data, 64);
        return true;
    }
    // PS2 256-colour palettes are uploaded in CSM1 order with swapped middle blocks.
    if (entryBytes == 2) {
        std::vector<uint8_t> ordered(512u);
        for (uint32_t index = 0; index < 256; ++index) {
            const uint32_t src = (index & ~0x18u) | ((index & 8u) << 1) | ((index & 16u) >> 1);
            std::memcpy(ordered.data() + static_cast<size_t>(index) * 2u,
                        data + static_cast<size_t>(src) * 2u, 2u);
        }
        *palette = Decode1555Palette(ordered.data(), 256u);
        return true;
    }
    std::vector<uint8_t> unswizzled(1024);
    for (uint32_t index = 0; index < 256; ++index) {
        const uint32_t src = (index & ~0x18u) | ((index & 8u) << 1) | ((index & 16u) >> 1);
        std::memcpy(unswizzled.data() + static_cast<size_t>(index) * 4,
                    data + static_cast<size_t>(src) * 4, 4);
    }
    for (size_t i = 3; i < unswizzled.size(); i += 4)
        unswizzled[i] = ScaleAlpha(unswizzled[i]);
    *palette = std::move(unswizzled);
    return true;
}

bool ReadUpload(const uint8_t *data, size_t dataSize, size_t offset, uint32_t *across,
                uint32_t *down, const uint8_t **pixels, size_t *pixelBytes, size_t *nextOffset,
                std::string *error)
{
    if (offset > dataSize || dataSize - offset < TEXTURE_UPLOAD_HEADER) {
        SetError(error, "a picture is longer than its texture");
        return false;
    }
    const uint64_t regSize = ReadU64LE(data + offset + 16 + 16);
    const uint64_t regCode = ReadU64LE(data + offset + 16 + 24);
    if (regCode != REGISTER_TRANSFER_SIZE) {
        SetError(error, "a picture has no transfer size");
        return false;
    }
    const uint32_t quads = ReadU32LE(data + offset + 64) & 0x7FFFu;
    const size_t start = offset + TEXTURE_UPLOAD_HEADER;
    const size_t byteCount = static_cast<size_t>(quads) * 16;
    if (byteCount > dataSize - start) {
        SetError(error, "a picture is longer than its texture");
        return false;
    }
    *across = static_cast<uint32_t>(regSize & 0xFFFu);
    *down = static_cast<uint32_t>((regSize >> 32) & 0xFFFu);
    *pixels = data + start;
    *pixelBytes = byteCount;
    *nextOffset = start + byteCount;
    return true;
}

bool ReadLevel(const uint8_t *pixels, size_t pixelBytes, uint32_t across, uint32_t down,
               uint32_t width, uint32_t height, uint32_t depth, std::vector<uint8_t> *out,
               std::string *error)
{
    if (width == 0 || height == 0 || width > MAX_TEXTURE_DIM || height > MAX_TEXTURE_DIM) {
        SetError(error, "invalid texture level dimensions " + std::to_string(width) + " x " +
                            std::to_string(height));
        return false;
    }
    if (depth == 32) {
        const size_t maxPixels = pixelBytes / 4u;
        if (across < width || down < height || across > maxPixels || height > maxPixels / across) {
            SetError(error, "a 32-bit picture is too short");
            return false;
        }
        if (across == width) {
            const size_t needed = static_cast<size_t>(width) * static_cast<size_t>(height) * 4u;
            *out = ConvertAlpha(pixels, needed);
            return true;
        }
        const size_t stride = static_cast<size_t>(across) * 4u;
        const size_t rowBytes = static_cast<size_t>(width) * 4u;
        std::vector<uint8_t> cropped(rowBytes * static_cast<size_t>(height));
        for (uint32_t y = 0; y < height; ++y) {
            std::memcpy(cropped.data() + static_cast<size_t>(y) * rowBytes,
                        pixels + static_cast<size_t>(y) * stride, rowBytes);
        }
        for (size_t i = 3; i < cropped.size(); i += 4)
            cropped[i] = ScaleAlpha(cropped[i]);
        *out = std::move(cropped);
        return true;
    }

    // Small 4-bit and all 8-bit images upload twiddled at half width and height.
    const bool twiddled =
        (depth == 8) ||
        (((static_cast<uint64_t>(height) * static_cast<uint64_t>(width) * depth) >> 7) < 0x7FFFu);
    const uint64_t fullWidth64 =
        twiddled ? (static_cast<uint64_t>(across) * 2u) : static_cast<uint64_t>(across);
    const uint64_t fullHeight64 =
        twiddled ? (static_cast<uint64_t>(down) * 2u) : static_cast<uint64_t>(down);
    if (fullWidth64 == 0 || fullHeight64 == 0 || fullWidth64 > MAX_TEXTURE_DIM ||
        fullHeight64 > MAX_TEXTURE_DIM) {
        SetError(error, "invalid palettised upload dimensions");
        return false;
    }
    const uint32_t fullWidth = static_cast<uint32_t>(fullWidth64);
    const uint32_t fullHeight = static_cast<uint32_t>(fullHeight64);
    const uint64_t fullPixels = fullWidth64 * fullHeight64;

    std::vector<uint8_t> split;
    const uint8_t *indices = pixels;
    size_t indexCount = pixelBytes;
    if (depth == 4) {
        split = SplitNibbles(pixels, pixelBytes);
        indices = split.data();
        indexCount = split.size();
    }

    if (indexCount != fullPixels || fullWidth < width || fullHeight < height) {
        SetError(error, std::to_string(pixelBytes) + " bytes do not hold " +
                            std::to_string(width) + " x " + std::to_string(height) +
                            " pixels of " + std::to_string(depth) + " bits");
        return false;
    }

    out->resize(static_cast<size_t>(width) * height);
    if (twiddled) {
        if ((fullWidth % 16u) != 0 || (fullHeight % 4u) != 0) {
            SetError(error, "twiddled " + std::to_string(depth) + "-bit upload " +
                                std::to_string(fullWidth) + " x " + std::to_string(fullHeight) +
                                " is not aligned to 16 x 4");
            return false;
        }
        std::shared_ptr<const std::vector<uint32_t>> order;
        if (!GetCachedBlockOrder(fullWidth, fullHeight, &order, error))
            return false;

        const uint32_t *places = order->data();
        if (fullWidth == width) {
            const size_t total = static_cast<size_t>(width) * height;
            for (size_t i = 0; i < total; ++i)
                (*out)[i] = indices[places[i]];
        } else {
            for (uint32_t y = 0; y < height; ++y) {
                const size_t srcRow = static_cast<size_t>(y) * fullWidth;
                const size_t dstRow = static_cast<size_t>(y) * width;
                for (uint32_t x = 0; x < width; ++x)
                    (*out)[dstRow + x] = indices[places[srcRow + x]];
            }
        }
    } else if (fullWidth == width) {
        std::memcpy(out->data(), indices, static_cast<size_t>(width) * height);
    } else {
        for (uint32_t y = 0; y < height; ++y) {
            std::memcpy(out->data() + static_cast<size_t>(y) * width,
                        indices + static_cast<size_t>(y) * fullWidth, width);
        }
    }
    return true;
}

std::vector<uint8_t> SwapRedBlue(const std::vector<uint8_t> &rgba)
{
    std::vector<uint8_t> out(rgba.size());
    for (size_t i = 0; i + 3 < rgba.size(); i += 4) {
        out[i] = rgba[i + 2];
        out[i + 1] = rgba[i + 1];
        out[i + 2] = rgba[i];
        out[i + 3] = rgba[i + 3];
    }
    return out;
}

}  // namespace

bool Texture::HasAlpha() const
{
    if (levels.empty())
        return false;
    if (!hasPalette) {
        for (const std::vector<uint8_t> &level : levels) {
            for (size_t i = 3; i < level.size(); i += 4) {
                if (level[i] < 255)
                    return true;
            }
        }
        return false;
    }
    bool seen[256] = {false};
    for (const std::vector<uint8_t> &level : levels) {
        for (uint8_t index : level) {
            if (!seen[index]) {
                seen[index] = true;
                const size_t alphaOffset = static_cast<size_t>(index) * 4 + 3;
                if (alphaOffset < palette.size() && palette[alphaOffset] < 255)
                    return true;
            }
        }
    }
    return false;
}

bool BuildBlockOrder(uint32_t width, uint32_t height, std::vector<uint32_t> *order,
                     std::string *error)
{
    if (!order) {
        SetError(error, "output block order buffer is null");
        return false;
    }
    order->clear();
    if (width == 0 || height == 0 || width > MAX_TEXTURE_DIM || height > MAX_TEXTURE_DIM ||
        (width % 16u) != 0 || (height % 4u) != 0) {
        SetError(error, "invalid swizzle dimensions " + std::to_string(width) + " x " +
                            std::to_string(height));
        return false;
    }
    const uint64_t total = static_cast<uint64_t>(width) * static_cast<uint64_t>(height);
    if (total > MAX_SWIZZLE_PIXELS ||
        total > static_cast<uint64_t>(std::numeric_limits<size_t>::max()) / sizeof(uint32_t)) {
        SetError(error, "swizzle dimensions exceed safety limit " + std::to_string(width) + " x " +
                            std::to_string(height));
        return false;
    }
    order->assign(static_cast<size_t>(total), 0);

    static const int kInside[8] = {0, 16, 2, 18, 17, 1, 19, 3};
    static const int kRowShift[4] = {0, 1, -1, 0};

    for (uint32_t y = 0; y < height; ++y) {
        const uint64_t odd = y & 1u;
        const int64_t shiftedY = static_cast<int64_t>(y) + kRowShift[y % 4u];
        const bool swapBlocks = ((y / 4u) & 1u) != 0;
        for (uint32_t x = 0; x < width; ++x) {
            const uint64_t column = x / 4u;
            const int64_t shift = swapBlocks ? ((column & 1u) == 0 ? 4 : -4) : 0;
            const int64_t targetX = static_cast<int64_t>(x) + shift;
            if (shiftedY < 0 || static_cast<uint64_t>(shiftedY) >= height || targetX < 0 ||
                static_cast<uint64_t>(targetX) >= width) {
                order->clear();
                SetError(error, "invalid swizzle dimensions " + std::to_string(width) + " x " +
                                    std::to_string(height));
                return false;
            }
            const uint64_t target =
                static_cast<uint64_t>(shiftedY) * width + static_cast<uint64_t>(targetX);
            const uint64_t source = static_cast<uint64_t>(kInside[(column % 4u) + 4u * odd]) +
                                    ((static_cast<uint64_t>(x) * 4u) % 16u) +
                                    (static_cast<uint64_t>(x) / 16u) * 32u +
                                    (static_cast<uint64_t>(y) - odd) * width;
            if (target >= total || source >= total) {
                order->clear();
                SetError(error, "swizzle source index out of range");
                return false;
            }
            (*order)[static_cast<size_t>(target)] = static_cast<uint32_t>(source);
        }
    }
    return true;
}

bool ReadTexture(const Chunk &native, Texture *out, bool tolerateTrailingPadding,
                 std::string *error)
{
    std::vector<const Chunk *> parts;
    for (const Chunk &child : native.children) {
        if (child.kind != RW_EXTENSION)
            parts.push_back(&child);
    }
    if (parts.size() != 4 || parts[0]->kind != RW_STRUCT || parts[3]->kind != RW_STRUCT ||
        parts[0]->data.size() < 8 || std::memcmp(parts[0]->data.data(), "PS2\0", 4) != 0) {
        SetError(error, "the texture is not the PlayStation 2's");
        return false;
    }

    const uint32_t filtering = ReadU32LE(parts[0]->data.data() + 4);

    std::vector<Chunk> parsedBody;
    const std::vector<Chunk> *bodyChildren = &parts[3]->children;
    if (!parts[3]->isContainer) {
        if (!ParseChunks(parts[3]->data.data(), 0, parts[3]->data.size(), IsNoContainer,
                         &parsedBody, error)) {
            return false;
        }
        bodyChildren = &parsedBody;
    }
    if (bodyChildren->size() != 2 || (*bodyChildren)[0].kind != RW_STRUCT ||
        (*bodyChildren)[1].kind != RW_STRUCT || (*bodyChildren)[0].data.size() < 56) {
        SetError(error, "the texture is not the PlayStation 2's");
        return false;
    }

    const Chunk &head = (*bodyChildren)[0];
    const Chunk &pixels = (*bodyChildren)[1];
    const uint32_t width = ReadU32LE(head.data.data());
    const uint32_t height = ReadU32LE(head.data.data() + 4);
    const uint32_t depth = ReadU32LE(head.data.data() + 8);
    const uint32_t raster = ReadU32LE(head.data.data() + 12);
    const uint32_t texelBytes = ReadU32LE(head.data.data() + 48);
    const uint32_t paletteBytes = ReadU32LE(head.data.data() + 52);

    if (width == 0 || height == 0 || width > MAX_TEXTURE_DIM || height > MAX_TEXTURE_DIM) {
        SetError(error, "invalid texture dimensions " + std::to_string(width) + " x " +
                            std::to_string(height));
        return false;
    }

    const std::vector<uint8_t> &data = pixels.data;
    if ((depth != 4 && depth != 8 && depth != 32) || (raster & RASTER_HAS_HEADERS) == 0 ||
        texelBytes == 0 || data.size() != static_cast<uint64_t>(texelBytes) + paletteBytes) {
        SetError(error, "unknown picture form: " + std::to_string(depth) + " bits, raster " +
                            HexFormat(raster));
        return false;
    }
    size_t entryBytes = 0;
    if (!PaletteEntryBytes(depth, raster, &entryBytes, error))
        return false;
    if (depth <= 8) {
        const size_t need = (depth == 4 ? 16u : 256u) * entryBytes;
        if (static_cast<uint64_t>(paletteBytes) < TEXTURE_UPLOAD_HEADER + need) {
            SetError(error, "a " + std::to_string(depth) + "-bit palette is too short");
            return false;
        }
    }

    Texture tex;
    tex.name = ExtractText(parts[1]->data);
    tex.mask = ExtractText(parts[2]->data);
    tex.filtering = filtering;
    tex.width = width;
    tex.height = height;
    tex.depth = depth;

    const size_t texelLimit = std::min<size_t>(data.size(), static_cast<size_t>(texelBytes));
    size_t offset = 0;
    while (offset < texelLimit) {
        if (tex.levels.size() >= MAX_MIP_LEVELS) {
            SetError(error, "a texture has too many mipmap levels");
            return false;
        }
        uint32_t across = 0;
        uint32_t down = 0;
        const uint8_t *upload = nullptr;
        size_t uploadBytes = 0;
        size_t nextOffset = 0;
        if (!ReadUpload(data.data(), texelLimit, offset, &across, &down, &upload, &uploadBytes,
                        &nextOffset, error)) {
            return false;
        }
        const size_t levelIndex = tex.levels.size();
        const uint32_t levelW =
            levelIndex >= 32 ? 1u : std::max<uint32_t>(1u, width >> levelIndex);
        const uint32_t levelH =
            levelIndex >= 32 ? 1u : std::max<uint32_t>(1u, height >> levelIndex);
        std::vector<uint8_t> level;
        if (!ReadLevel(upload, uploadBytes, across, down, levelW, levelH, depth, &level, error))
            return false;
        tex.levels.push_back(std::move(level));
        offset = nextOffset;

        if (tolerateTrailingPadding && (raster & RASTER_MIPMAP) == 0 && offset < texelLimit) {
            // Trailing padding on loose single-level textures must not hide another upload.
            const bool hasNextHeader =
                texelLimit - offset >= TEXTURE_UPLOAD_HEADER &&
                ReadU64LE(data.data() + offset + 16 + 24) == REGISTER_TRANSFER_SIZE;
            if (!hasNextHeader)
                break;
        }
    }

    if (tex.levels.size() > 1 && (raster & RASTER_MIPMAP) == 0) {
        SetError(error, "a picture without levels holds several");
        return false;
    }
    if (tex.levels.empty()) {
        SetError(error, "a texture has no image levels");
        return false;
    }

    if (depth <= 8) {
        const uint64_t paletteStart64 = static_cast<uint64_t>(texelBytes) + TEXTURE_UPLOAD_HEADER;
        if (paletteStart64 > data.size()) {
            SetError(error, "a picture is longer than its texture");
            return false;
        }
        const size_t paletteStart = static_cast<size_t>(paletteStart64);
        if (!ReadPalette(data.data() + paletteStart, data.size() - paletteStart, depth, raster,
                         &tex.palette, error)) {
            return false;
        }
        tex.hasPalette = true;
    }

    *out = std::move(tex);
    return true;
}

bool ReadDictionary(const uint8_t *data, size_t size, std::vector<Texture> *textures,
                    uint32_t *versionOut, bool tolerateTrailingPadding, std::string *error)
{
    if (!textures) {
        SetError(error, "output texture list is null");
        return false;
    }
    textures->clear();

    std::vector<Chunk> chunks;
    if (!ParseFile(data, size, IsTextureContainer, &chunks, error))
        return false;
    if (chunks.empty() || chunks[0].kind != RW_TEX_DICTIONARY) {
        SetError(error, "the file holds no texture dictionary");
        return false;
    }

    if (versionOut)
        *versionOut = ReadU32LE(data + 8);

    Chunk &dictionary = chunks[0];
    std::vector<Chunk *> natives = dictionary.All(RW_NATIVE_TEXTURE);
    if (natives.size() > 0xFFFFu) {
        SetError(error, "texture dictionary holds too many textures");
        return false;
    }
    textures->reserve(natives.size());
    for (Chunk *native : natives) {
        std::vector<Chunk *> structs;
        for (Chunk &child : native->children) {
            if (child.kind == RW_STRUCT)
                structs.push_back(&child);
        }
        if (structs.size() < 2) {
            SetError(error, "the texture is not the PlayStation 2's");
            return false;
        }
        Chunk *body = structs.back();
        body->isContainer = true;
        if (!ParseChunks(body->data.data(), 0, body->data.size(), IsNoContainer, &body->children,
                         error)) {
            return false;
        }
        Texture tex;
        if (!ReadTexture(*native, &tex, tolerateTrailingPadding, error))
            return false;
        textures->push_back(std::move(tex));
    }
    return true;
}

std::vector<uint8_t> ExpandTrueColours(const Texture &texture)
{
    if (texture.levels.empty())
        return {};
    if (!texture.hasPalette)
        return SwapRedBlue(texture.levels[0]);

    const std::vector<uint8_t> &indices = texture.levels[0];
    std::vector<uint8_t> out(indices.size() * 4);
    for (size_t i = 0; i < indices.size(); ++i) {
        const size_t src = static_cast<size_t>(indices[i]) * 4;
        if (src + 3 < texture.palette.size()) {
            out[i * 4] = texture.palette[src + 2];
            out[i * 4 + 1] = texture.palette[src + 1];
            out[i * 4 + 2] = texture.palette[src];
            out[i * 4 + 3] = texture.palette[src + 3];
        }
    }
    return out;
}

Chunk WriteTexture(const Texture &texture, bool plain32, uint32_t version)
{
    const bool alpha = texture.HasAlpha();
    uint32_t raster = alpha ? RASTER_8888 : RASTER_888;
    const uint32_t d3dFormat = alpha ? D3D_A8R8G8B8 : D3D_X8R8G8B8;

    uint8_t depth = 32;
    std::vector<uint8_t> palette;
    std::vector<std::vector<uint8_t>> levels;

    if (plain32 || !texture.hasPalette) {
        depth = 32;
        if (plain32) {
            levels.push_back(ExpandTrueColours(texture));
        } else {
            levels.reserve(texture.levels.size());
            for (const auto &level : texture.levels)
                levels.push_back(SwapRedBlue(level));
        }
    } else if (texture.depth == 4) {
        // PC RenderWare reads 32 RGBA palette entries before a 4-bit raster.
        depth = 4;
        raster |= RASTER_PALETTE_4;
        palette = texture.palette;
        if (palette.size() < 128)
            palette.resize(128, 0);
        levels.reserve(texture.levels.size());
        for (const auto &level : texture.levels)
            levels.push_back(PackNibbles(level));
    } else {
        depth = 8;
        raster |= RASTER_PALETTE_8;
        palette = texture.palette;
        levels = texture.levels;
    }

    if (levels.size() > 1)
        raster |= RASTER_MIPMAP;

    size_t bodySize = 88 + palette.size();
    for (const auto &level : levels)
        bodySize += 4 + level.size();

    std::vector<uint8_t> body;
    body.reserve(bodySize);

    AppendU32LE(body, PLATFORM_D3D9);
    AppendU32LE(body, texture.filtering);

    uint8_t nameField[32] = {0};
    const size_t nameCopy = std::min<size_t>(texture.name.size(), 31);
    std::memcpy(nameField, texture.name.data(), nameCopy);
    body.insert(body.end(), nameField, nameField + 32);

    uint8_t maskField[32] = {0};
    const size_t maskCopy = std::min<size_t>(texture.mask.size(), 31);
    std::memcpy(maskField, texture.mask.data(), maskCopy);
    body.insert(body.end(), maskField, maskField + 32);

    AppendU32LE(body, raster);
    AppendU32LE(body, d3dFormat);
    AppendU16LE(body, static_cast<uint16_t>(texture.width));
    AppendU16LE(body, static_cast<uint16_t>(texture.height));
    body.push_back(depth);
    body.push_back(static_cast<uint8_t>(levels.size()));
    body.push_back(RASTER_TYPE_TEXTURE);
    body.push_back(alpha ? TEXTURE_FLAG_ALPHA : 0);

    body.insert(body.end(), palette.begin(), palette.end());
    for (const auto &level : levels) {
        AppendU32LE(body, static_cast<uint32_t>(level.size()));
        body.insert(body.end(), level.begin(), level.end());
    }

    std::vector<Chunk> nativeChildren;
    nativeChildren.reserve(2);
    nativeChildren.push_back(Chunk::Leaf(RW_STRUCT, version, std::move(body)));
    nativeChildren.push_back(Chunk::Leaf(RW_EXTENSION, version));
    return Chunk::Container(RW_NATIVE_TEXTURE, version, std::move(nativeChildren));
}

std::vector<uint8_t> PackDictionary(const std::vector<Texture> &textures, uint32_t version,
                                    Report *report, bool plain32)
{
    std::vector<Chunk> children;
    children.reserve(textures.size() + 2);

    std::vector<uint8_t> header;
    header.reserve(4);
    AppendU16LE(header, static_cast<uint16_t>(textures.size()));
    AppendU16LE(header, DEVICE_D3D9);
    children.push_back(Chunk::Leaf(RW_STRUCT, version, std::move(header)));

    for (const Texture &texture : textures) {
        children.push_back(WriteTexture(texture, plain32, version));
        if (report) {
            report->Add("textures");
            report->Add("textures of " + std::to_string(texture.depth) + " bits");
            if (texture.HasAlpha())
                report->Add("textures with alpha");
            if (texture.levels.size() > 1)
                report->Add("textures with levels of their own");
        }
    }
    children.push_back(Chunk::Leaf(RW_EXTENSION, version));
    if (report)
        report->Add("dictionaries converted");

    return Chunk::Container(RW_TEX_DICTIONARY, version, std::move(children)).Pack();
}

bool ConvertDictionary(const uint8_t *data, size_t size, std::vector<uint8_t> *out, Report *report,
                       bool plain32, std::string *error)
{
    if (!out) {
        SetError(error, "output dictionary buffer is null");
        return false;
    }
    std::vector<Texture> textures;
    uint32_t version = 0;
    if (!ReadDictionary(data, size, &textures, &version, false, error))
        return false;
    *out = PackDictionary(textures, version, report, plain32);
    return true;
}

}  // namespace Ps2
