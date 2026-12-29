#ifndef GTASA_3DS_PS2_MODELS_H
#define GTASA_3DS_PS2_MODELS_H

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace Ps2 {

constexpr uint32_t RW_STRUCT = 0x01;
constexpr uint32_t RW_STRING = 0x02;
constexpr uint32_t RW_EXTENSION = 0x03;
constexpr uint32_t RW_TEXTURE = 0x06;
constexpr uint32_t RW_MATERIAL = 0x07;
constexpr uint32_t RW_MATERIAL_LIST = 0x08;
constexpr uint32_t RW_FRAME_LIST = 0x0E;
constexpr uint32_t RW_GEOMETRY = 0x0F;
constexpr uint32_t RW_CLUMP = 0x10;
constexpr uint32_t RW_LIGHT = 0x12;
constexpr uint32_t RW_ATOMIC = 0x14;
constexpr uint32_t RW_NATIVE_TEXTURE = 0x15;
constexpr uint32_t RW_TEX_DICTIONARY = 0x16;
constexpr uint32_t RW_GEOMETRY_LIST = 0x1A;
constexpr uint32_t RW_RIGHT_TO_RENDER = 0x1F;
constexpr uint32_t RW_SKY_MIPMAP = 0x110;
constexpr uint32_t RW_SKIN = 0x116;
constexpr uint32_t RW_MATERIAL_EFFECTS = 0x120;
constexpr uint32_t RW_SKY_PIPELINE = 0x131;
constexpr uint32_t RW_SKY_STRIP_FLAGS = 0x134;
constexpr uint32_t RW_MESH_LIST = 0x50E;
constexpr uint32_t RW_NATIVE_DATA = 0x510;
constexpr uint32_t RW_PIPELINE_ID = 0x253F2F3;
constexpr uint32_t RW_NIGHT_COLOURS = 0x253F2F9;
constexpr uint32_t RW_COLLISION = 0x253F2FA;

constexpr uint32_t PLATFORM_PS2_MODEL = 4;

constexpr uint32_t GEOM_FLAG_STRIP = 0x01;
constexpr uint32_t GEOM_FLAG_POSITIONS = 0x02;
constexpr uint32_t GEOM_FLAG_TEXTURED = 0x04;
constexpr uint32_t GEOM_FLAG_PRELIT = 0x08;
constexpr uint32_t GEOM_FLAG_NORMALS = 0x10;
constexpr uint32_t GEOM_FLAG_NATIVE = 0x01000000;

constexpr uint32_t SKY_BUILDING_PIPE_0 = 0x53F20080;
constexpr uint32_t SKY_BUILDING_PIPE_1 = 0x53F20082;
constexpr uint32_t SKY_REFLECTIVE_PIPE = 0x53F20084;
constexpr uint32_t PC_REFLECTIVE_PIPE = 0x53F2009A;

constexpr int BUILDING_STEPS = 128;
constexpr int OBJECT_STEPS = 1024;
constexpr int TEXCOORD_STEPS = 4096;

struct Chunk {
    uint32_t kind = 0;
    uint32_t version = 0;
    bool isContainer = false;
    std::vector<uint8_t> data;
    std::vector<Chunk> children;

    static Chunk Leaf(uint32_t kind, uint32_t version, std::vector<uint8_t> data = {});
    static Chunk Container(uint32_t kind, uint32_t version, std::vector<Chunk> children = {});

    Chunk *Child(uint32_t kind);
    const Chunk *Child(uint32_t kind) const;
    std::vector<Chunk *> All(uint32_t kind);
    std::vector<const Chunk *> All(uint32_t kind) const;

    uint32_t PayloadSize() const;
    void PackInto(std::vector<uint8_t> &out) const;
    std::vector<uint8_t> Pack() const;
};

struct Report {
    std::map<std::string, uint64_t> counts;

    void Add(const std::string &name, uint64_t number = 1);
    void Merge(const Report &other);
    uint64_t Get(const std::string &name) const;
};

using ContainerPredicate = bool (*)(uint32_t kind);
bool IsModelContainer(uint32_t kind);
bool IsTextureContainer(uint32_t kind);
bool IsNoContainer(uint32_t kind);

bool ParseChunks(const uint8_t *data, size_t offset, size_t end, ContainerPredicate isContainer,
                 std::vector<Chunk> *out, std::string *error = nullptr);
bool ParseFile(const uint8_t *data, size_t size, ContainerPredicate isContainer,
               std::vector<Chunk> *out, std::string *error = nullptr);

int PickSteps(uint32_t pipeline, bool skinned);

// Convert one PlayStation 2 native DFF model to PC RenderWare 3.6 form.
bool ConvertModel(const uint8_t *data, size_t size, std::vector<uint8_t> *out,
                  Report *report = nullptr, std::string *error = nullptr);

struct ArchiveConversionOptions {
    bool clothes = false;
    unsigned jobs = 0;
    std::function<void(uint32_t done, uint32_t total, const std::string &entryName)> onProgress;
    std::atomic<bool> *cancel = nullptr;
};

struct ArchiveConversionResult {
    Report report;
    std::map<std::string, std::string> failures;
    uint32_t entriesWritten = 0;
    bool cancelled = false;
};

// Convert an IMG v2 archive in parallel while preserving deterministic entry order.
bool ConvertArchive(const std::string &imagePath, uint64_t archiveOffset,
                    const std::string &targetPath, const ArchiveConversionOptions &options,
                    ArchiveConversionResult *result, std::string *error = nullptr);

}  // namespace Ps2

#endif
