#ifndef GTASA_3DS_PS2_TEXTURES_H
#define GTASA_3DS_PS2_TEXTURES_H

#include "ps2_models.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace Ps2 {

constexpr uint32_t PLATFORM_D3D9 = 9;
constexpr uint16_t DEVICE_D3D9 = 2;

constexpr uint32_t RASTER_HAS_HEADERS = 0x20000;
constexpr uint32_t RASTER_MIPMAP = 0x8000;
constexpr uint32_t RASTER_PALETTE_8 = 0x2000;
constexpr uint32_t RASTER_PALETTE_4 = 0x4000;
constexpr uint32_t RASTER_PIXEL_FORMAT_MASK = 0x0F00;
constexpr uint32_t RASTER_DEFAULT = 0x0000;
constexpr uint32_t RASTER_1555 = 0x0100;
constexpr uint32_t RASTER_8888 = 0x0500;
constexpr uint32_t RASTER_888 = 0x0600;
constexpr uint32_t D3D_A8R8G8B8 = 21;
constexpr uint32_t D3D_X8R8G8B8 = 22;
constexpr uint8_t RASTER_TYPE_TEXTURE = 4;
constexpr uint8_t TEXTURE_FLAG_ALPHA = 1;

constexpr size_t TEXTURE_UPLOAD_HEADER = 80;
constexpr uint64_t REGISTER_TRANSFER_SIZE = 0x52;
constexpr uint32_t PS2_OPAQUE_ALPHA = 128;

struct Texture {
    std::string name;
    std::string mask;
    uint32_t filtering = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t depth = 0;
    bool hasPalette = false;
    std::vector<uint8_t> palette;
    std::vector<std::vector<uint8_t>> levels;

    bool HasAlpha() const;
};

// Build the gather table mapping PS2 graphics memory blocks to image rows.
bool BuildBlockOrder(uint32_t width, uint32_t height, std::vector<uint32_t> *order,
                     std::string *error = nullptr);

bool ReadTexture(const Chunk &native, Texture *out, bool tolerateTrailingPadding = false,
                 std::string *error = nullptr);
bool ReadDictionary(const uint8_t *data, size_t size, std::vector<Texture> *textures,
                    uint32_t *versionOut = nullptr, bool tolerateTrailingPadding = false,
                    std::string *error = nullptr);

// Expand level zero pixels into 32-bit BGRA byte order for D3D9 rasters.
std::vector<uint8_t> ExpandTrueColours(const Texture &texture);

Chunk WriteTexture(const Texture &texture, bool plain32, uint32_t version);
std::vector<uint8_t> PackDictionary(const std::vector<Texture> &textures, uint32_t version,
                                    Report *report = nullptr, bool plain32 = false);

// Convert a PlayStation 2 TXD dictionary into PC RenderWare 3.6 D3D9 form.
bool ConvertDictionary(const uint8_t *data, size_t size, std::vector<uint8_t> *out,
                       Report *report = nullptr, bool plain32 = false,
                       std::string *error = nullptr);

}  // namespace Ps2

#endif
