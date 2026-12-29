#include "ps2_models.h"

#include "ps2_disc.h"
#include "ps2_textures.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <exception>
#include <limits>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>

namespace Ps2 {

namespace {

constexpr uint8_t VIF_FMT_FLOAT2 = 0x4;
constexpr uint8_t VIF_FMT_SHORT2 = 0x5;
constexpr uint8_t VIF_FMT_FLOAT3 = 0x8;
constexpr uint8_t VIF_FMT_BYTE3 = 0xA;
constexpr uint8_t VIF_FMT_FLOAT4 = 0xC;
constexpr uint8_t VIF_FMT_SHORT4 = 0xD;
constexpr uint8_t VIF_FMT_BYTE4 = 0xE;

constexpr uint32_t DMA_REFE = 0;
constexpr uint32_t DMA_CNT = 1;
constexpr uint32_t DMA_REF = 3;
constexpr uint32_t DMA_REFS = 4;
constexpr uint32_t DMA_RET = 6;
constexpr uint32_t DMA_END = 7;

constexpr uint8_t VIF_SET_COUNT = 0x04;
constexpr uint8_t VIF_MSCAL = 0x14;
constexpr uint8_t VIF_MSCALF = 0x15;
constexpr uint8_t VIF_MSCNT = 0x17;
constexpr uint8_t VIF_MASK = 0x20;
constexpr uint8_t VIF_ROW = 0x30;
constexpr uint8_t VIF_COLUMN = 0x31;
constexpr uint8_t VIF_MPG = 0x4A;
constexpr uint8_t VIF_DIRECT = 0x50;
constexpr uint8_t VIF_DIRECTHL = 0x51;

constexpr int SLOT_POSITION = 0;
constexpr int SLOT_TEXCOORD = 1;
constexpr int SLOT_COLOUR = 2;
constexpr int SLOT_NORMAL = 3;
constexpr int SLOT_WEIGHT = 4;

constexpr uint16_t SKIP_TRIANGLE = 0x8000;
constexpr size_t ARCHIVE_WINDOW = 256;
constexpr unsigned MAX_WORKER_THREADS = 64;
constexpr unsigned MAX_CHUNK_DEPTH = 64;

void SetError(std::string *error, const std::string &message)
{
    if (error)
        *error = message;
}

std::string HexFormat(uint64_t value)
{
    char buf[32];
    std::snprintf(buf, sizeof(buf), "0x%llx", static_cast<unsigned long long>(value));
    return std::string(buf);
}

uint16_t ReadU16LE(const uint8_t *p)
{
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

int16_t ReadI16LE(const uint8_t *p)
{
    return static_cast<int16_t>(ReadU16LE(p));
}

uint32_t ReadU32LE(const uint8_t *p)
{
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

float BitsToFloat(uint32_t bits)
{
    float v = 0.0f;
    std::memcpy(&v, &bits, sizeof(v));
    return v;
}

uint32_t FloatToBits(float v)
{
    uint32_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    return bits;
}

uint32_t NormFloatBits(uint32_t bits)
{
    return bits == 0x80000000u ? 0u : bits;
}

bool IsFloatNaN(uint32_t bits)
{
    return (bits & 0x7FFFFFFFu) > 0x7F800000u;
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

void AppendF32LE(std::vector<uint8_t> &out, float v)
{
    AppendU32LE(out, FloatToBits(v));
}

bool VifFormatInfo(uint8_t kind, uint8_t *parts, uint8_t *compBytes)
{
    switch (kind) {
        case VIF_FMT_FLOAT2:
            *parts = 2;
            *compBytes = 4;
            return true;
        case VIF_FMT_SHORT2:
            *parts = 2;
            *compBytes = 2;
            return true;
        case VIF_FMT_FLOAT3:
            *parts = 3;
            *compBytes = 4;
            return true;
        case VIF_FMT_BYTE3:
            *parts = 3;
            *compBytes = 1;
            return true;
        case VIF_FMT_FLOAT4:
            *parts = 4;
            *compBytes = 4;
            return true;
        case VIF_FMT_SHORT4:
            *parts = 4;
            *compBytes = 2;
            return true;
        case VIF_FMT_BYTE4:
            *parts = 4;
            *compBytes = 1;
            return true;
        default:
            return false;
    }
}

bool IsPlainVifCommand(uint8_t command)
{
    switch (command) {
        case 0x00:
        case 0x01:
        case 0x02:
        case 0x03:
        case 0x04:
        case 0x05:
        case 0x06:
        case 0x07:
        case 0x10:
        case 0x11:
        case 0x13:
            return true;
        default:
            return false;
    }
}

struct SlotRef {
    bool present = false;
    uint8_t kind = 0;
    uint16_t number = 0;
    uint64_t offset = 0;
};

struct Batch {
    uint16_t count = 0;
    std::array<SlotRef, 16> slots{};
};

bool ValidateBatch(size_t dataSize, uint16_t count,
                   const std::array<SlotRef, 16> &slots, Batch *out, std::string *error)
{
    const uint64_t dataSize64 = static_cast<uint64_t>(dataSize);
    for (int slot = 0; slot < 16; ++slot) {
        if (!slots[slot].present)
            continue;
        uint8_t parts = 0;
        uint8_t compBytes = 0;
        VifFormatInfo(slots[slot].kind, &parts, &compBytes);
        if (slots[slot].number < count) {
            SetError(error, "slot " + std::to_string(slot) + " holds " +
                                std::to_string(slots[slot].number) + " of " +
                                std::to_string(count) + " vertices");
            return false;
        }
        const uint64_t stride = static_cast<uint64_t>(parts) * compBytes;
        const uint64_t needed = static_cast<uint64_t>(count) * stride;
        if (slots[slot].offset > dataSize64 || needed > dataSize64 - slots[slot].offset) {
            SetError(error, "vertex data lies outside the mesh");
            return false;
        }
    }
    if (!slots[SLOT_POSITION].present) {
        SetError(error, "a batch has no positions");
        return false;
    }
    out->count = count;
    out->slots = slots;
    return true;
}

bool ParseMeshBatches(const uint8_t *data, size_t dataSize, std::vector<Batch> *batches,
                      std::string *error)
{
    batches->clear();
    std::array<SlotRef, 16> slots{};
    int lastSlot = -1;
    int32_t pendingCount = -1;

    auto hasAnySlot = [&]() -> bool {
        for (const SlotRef &slot : slots) {
            if (slot.present)
                return true;
        }
        return false;
    };

    auto commitSetCount = [&](uint16_t immediate) -> bool {
        if (hasAnySlot()) {
            Batch batch;
            if (!ValidateBatch(dataSize, immediate, slots, &batch, error))
                return false;
            batches->push_back(batch);
            slots = {};
            lastSlot = -1;
            pendingCount = -1;
        } else {
            pendingCount = static_cast<int32_t>(immediate);
        }
        return true;
    };

    auto commitVuRun = [&]() -> bool {
        if (!hasAnySlot())
            return true;
        if (pendingCount < 0) {
            SetError(error, "VU program start without a vertex count");
            return false;
        }
        Batch batch;
        if (!ValidateBatch(dataSize, static_cast<uint16_t>(pendingCount), slots, &batch, error))
            return false;
        batches->push_back(batch);
        slots = {};
        lastSlot = -1;
        pendingCount = -1;
        return true;
    };

    auto runCommands = [&](size_t offset, size_t end, bool inTag, bool *deferredSetCount,
                           uint16_t *deferredCount, bool *deferredRun) -> bool {
        while (offset + 4 <= end) {
            const uint32_t word = ReadU32LE(data + offset);
            offset += 4;
            const uint8_t command = static_cast<uint8_t>((word >> 24) & 0x7Fu);
            const uint16_t number = static_cast<uint16_t>((word >> 16) & 0xFFu);
            const uint16_t immediate = static_cast<uint16_t>(word & 0xFFFFu);
            if (command >= 0x60) {
                const uint8_t kind = command & 0x0Fu;
                uint8_t parts = 0;
                uint8_t compBytes = 0;
                if (!VifFormatInfo(kind, &parts, &compBytes)) {
                    SetError(error, "unknown vertex format " + HexFormat(kind));
                    return false;
                }
                const uint16_t actualCount = number != 0 ? number : 256;
                lastSlot = immediate & 0x0F;
                slots[lastSlot] = SlotRef{true, kind, actualCount, offset};
                const size_t payload =
                    (static_cast<size_t>(actualCount) * parts * compBytes + 3) & ~size_t(3);
                if (!inTag) {
                    if (payload > end - offset) {
                        SetError(error, "VIF unpack payload extends past its packet");
                        return false;
                    }
                    offset += payload;
                }
            } else if (command == VIF_SET_COUNT) {
                if (inTag && lastSlot >= 0) {
                    *deferredSetCount = true;
                    *deferredCount = immediate;
                } else if (!commitSetCount(immediate)) {
                    return false;
                }
            } else if (command == VIF_MSCAL || command == VIF_MSCALF || command == VIF_MSCNT) {
                if (inTag && lastSlot >= 0) {
                    *deferredRun = true;
                } else if (!commitVuRun()) {
                    return false;
                }
            } else if (command == VIF_MASK) {
                if (4u > end - offset) {
                    SetError(error, "truncated VIF STMASK operand");
                    return false;
                }
                offset += 4;
            } else if (command == VIF_ROW || command == VIF_COLUMN) {
                if (16u > end - offset) {
                    SetError(error, "truncated VIF STROW/STCOL operand");
                    return false;
                }
                offset += 16;
            } else if (command == VIF_MPG) {
                const size_t skip = static_cast<size_t>(number != 0 ? number : 256u) * 8u;
                if (skip > end - offset) {
                    SetError(error, "truncated VIF MPG payload");
                    return false;
                }
                offset += skip;
            } else if (command == VIF_DIRECT || command == VIF_DIRECTHL) {
                const size_t skip = static_cast<size_t>(immediate != 0 ? immediate : 65536u) * 16u;
                if (skip > end - offset) {
                    SetError(error, "truncated VIF DIRECT payload");
                    return false;
                }
                offset += skip;
            } else if (!IsPlainVifCommand(command)) {
                SetError(error, "unknown VIF command " + HexFormat(command));
                return false;
            }
        }
        return true;
    };

    size_t position = 0;
    while (position + 16 <= dataSize) {
        const uint32_t tag = ReadU32LE(data + position);
        const uint32_t address = ReadU32LE(data + position + 4);
        const uint32_t quads = tag & 0xFFFFu;
        const uint32_t kind = (tag >> 28) & 7u;

        if (kind == DMA_REF || kind == DMA_REFS || kind == DMA_REFE) {
            // Reset lastSlot per reference tag so earlier unpacks cannot mask a missing one.
            lastSlot = -1;
            bool deferredSetCount = false;
            uint16_t deferredCount = 0;
            bool deferredRun = false;
            if (!runCommands(position + 8, position + 16, true, &deferredSetCount, &deferredCount,
                             &deferredRun)) {
                return false;
            }
            const uint64_t refStart = static_cast<uint64_t>(address) * 16u;
            const uint64_t refBytes = static_cast<uint64_t>(quads) * 16u;
            if (lastSlot >= 0) {
                if (refStart > dataSize || refBytes > dataSize - refStart) {
                    SetError(error, "DMA reference extends past the mesh");
                    return false;
                }
                uint8_t parts = 0;
                uint8_t compBytes = 0;
                VifFormatInfo(slots[lastSlot].kind, &parts, &compBytes);
                const uint64_t unpackPayload =
                    (static_cast<uint64_t>(slots[lastSlot].number) * parts * compBytes + 3u) &
                    ~uint64_t(3u);
                if (unpackPayload > refBytes) {
                    SetError(error, "DMA reference is shorter than its unpack command");
                    return false;
                }
                slots[lastSlot].offset = refStart;
                // Commit tag-header batch triggers only after the referenced offset is resolved.
                if (deferredSetCount && !commitSetCount(deferredCount))
                    return false;
                if (deferredRun && !commitVuRun())
                    return false;
            } else if (kind == DMA_REF || kind == DMA_REFS) {
                SetError(error, "data reference without an unpack command");
                return false;
            } else if (quads > 0) {
                if (refStart > dataSize || refBytes > dataSize - refStart) {
                    SetError(error, "DMA reference extends past the mesh");
                    return false;
                }
                bool unusedSet = false;
                uint16_t unusedCount = 0;
                bool unusedRun = false;
                if (!runCommands(static_cast<size_t>(refStart),
                                 static_cast<size_t>(refStart + refBytes), false, &unusedSet,
                                 &unusedCount, &unusedRun)) {
                    return false;
                }
            }
            position += 16;
            if (kind == DMA_REFE)
                break;
        } else if (kind == DMA_CNT || kind == DMA_RET || kind == DMA_END) {
            const uint64_t bodyBytes = static_cast<uint64_t>(quads) * 16u;
            if (bodyBytes > dataSize - (position + 16)) {
                SetError(error, "vertex data lies outside the mesh");
                return false;
            }
            bool unusedSet = false;
            uint16_t unusedCount = 0;
            bool unusedRun = false;
            if (!runCommands(position + 8, position + 16 + static_cast<size_t>(bodyBytes), false,
                             &unusedSet, &unusedCount, &unusedRun)) {
                return false;
            }
            position += 16 + static_cast<size_t>(bodyBytes);
            if (kind != DMA_CNT)
                break;
        } else {
            SetError(error, "unknown DMA tag " + HexFormat(tag));
            return false;
        }
    }
    return true;
}

struct NativeMeshSlice {
    const uint8_t *data = nullptr;
    size_t size = 0;
};

bool ExtractNativeMeshes(const Chunk &chunk, std::vector<NativeMeshSlice> *meshes,
                         std::string *error)
{
    meshes->clear();
    const std::vector<uint8_t> &data = chunk.data;
    if (data.size() < 16 || ReadU32LE(data.data() + 12) != PLATFORM_PS2_MODEL) {
        SetError(error, "the native geometry is not the PlayStation 2's");
        return false;
    }
    size_t offset = 16;
    while (offset + 8 <= data.size()) {
        const uint32_t size = ReadU32LE(data.data() + offset);
        offset += 8;
        if (size > data.size() - offset) {
            SetError(error, "vertex data lies outside the mesh");
            return false;
        }
        meshes->push_back(NativeMeshSlice{data.data() + offset, size});
        offset += size;
    }
    return true;
}

struct VertexKey {
    uint8_t posType = 0;
    uint8_t uvCount = 0;
    uint8_t uvIsFloat = 0;
    uint8_t hasColour = 0;
    uint8_t hasNormal = 0;
    uint8_t hasWeight = 0;
    int16_t posI[3] = {0, 0, 0};
    uint32_t posF[3] = {0, 0, 0};
    int16_t uvI[4] = {0, 0, 0, 0};
    uint32_t uvF[4] = {0, 0, 0, 0};
    int32_t colour[4] = {0, 0, 0, 0};
    int8_t normal[3] = {0, 0, 0};
    uint32_t weightBits[4] = {0, 0, 0, 0};

    bool operator==(const VertexKey &other) const
    {
        if (posType != other.posType || uvCount != other.uvCount || uvIsFloat != other.uvIsFloat ||
            hasColour != other.hasColour || hasNormal != other.hasNormal ||
            hasWeight != other.hasWeight) {
            return false;
        }
        if (posType == 0) {
            if (posI[0] != other.posI[0] || posI[1] != other.posI[1] || posI[2] != other.posI[2])
                return false;
        } else {
            for (int i = 0; i < 3; ++i) {
                if (NormFloatBits(posF[i]) != NormFloatBits(other.posF[i]))
                    return false;
            }
        }
        if (uvCount > 0) {
            if (!uvIsFloat) {
                for (int i = 0; i < uvCount; ++i) {
                    if (uvI[i] != other.uvI[i])
                        return false;
                }
            } else {
                for (int i = 0; i < uvCount; ++i) {
                    if (NormFloatBits(uvF[i]) != NormFloatBits(other.uvF[i]))
                        return false;
                }
            }
        }
        if (hasColour) {
            for (int i = 0; i < 4; ++i) {
                if (colour[i] != other.colour[i])
                    return false;
            }
        }
        if (hasNormal) {
            if (normal[0] != other.normal[0] || normal[1] != other.normal[1] ||
                normal[2] != other.normal[2]) {
                return false;
            }
        }
        if (hasWeight) {
            for (int i = 0; i < 4; ++i) {
                if (NormFloatBits(weightBits[i]) != NormFloatBits(other.weightBits[i]))
                    return false;
            }
        }
        return true;
    }
};

struct VertexKeyHash {
    static void Mix(size_t &h, uint32_t v)
    {
        h ^= static_cast<size_t>(v) + 0x9e3779b9u + (h << 6) + (h >> 2);
    }

    size_t operator()(const VertexKey &k) const
    {
        size_t h = (static_cast<size_t>(k.posType) << 0) | (static_cast<size_t>(k.uvCount) << 4) |
                   (static_cast<size_t>(k.uvIsFloat) << 8) |
                   (static_cast<size_t>(k.hasColour) << 10) |
                   (static_cast<size_t>(k.hasNormal) << 11) |
                   (static_cast<size_t>(k.hasWeight) << 12);
        if (k.posType == 0) {
            Mix(h, static_cast<uint16_t>(k.posI[0]) |
                       (static_cast<uint32_t>(static_cast<uint16_t>(k.posI[1])) << 16));
            Mix(h, static_cast<uint16_t>(k.posI[2]));
        } else {
            Mix(h, NormFloatBits(k.posF[0]));
            Mix(h, NormFloatBits(k.posF[1]));
            Mix(h, NormFloatBits(k.posF[2]));
        }
        if (k.uvCount > 0) {
            if (!k.uvIsFloat) {
                for (int i = 0; i < k.uvCount; ++i)
                    Mix(h, static_cast<uint16_t>(k.uvI[i]));
            } else {
                for (int i = 0; i < k.uvCount; ++i)
                    Mix(h, NormFloatBits(k.uvF[i]));
            }
        }
        if (k.hasColour) {
            for (int i = 0; i < 4; ++i)
                Mix(h, static_cast<uint32_t>(k.colour[i]));
        }
        if (k.hasNormal) {
            Mix(h, static_cast<uint8_t>(k.normal[0]) |
                       (static_cast<uint32_t>(static_cast<uint8_t>(k.normal[1])) << 8) |
                       (static_cast<uint32_t>(static_cast<uint8_t>(k.normal[2])) << 16));
        }
        if (k.hasWeight) {
            for (int i = 0; i < 4; ++i)
                Mix(h, NormFloatBits(k.weightBits[i]));
        }
        return h;
    }
};

class Vertices {
public:
    Vertices(uint32_t flags, uint32_t layers, bool night, bool skinned, int steps)
        : prelit_((flags & GEOM_FLAG_PRELIT) != 0),
          normals_((flags & GEOM_FLAG_NORMALS) != 0),
          layers_(layers),
          night_(night),
          skinned_(skinned),
          steps_(steps)
    {
    }

    bool AddBatch(const uint8_t *meshData, const Batch &batch, std::vector<uint32_t> *indices,
                  std::vector<uint8_t> *skipped, std::string *error)
    {
        const uint16_t count = batch.count;
        indices->clear();
        indices->reserve(count);
        skipped->assign(count, 0);

        const SlotRef &posSlot = batch.slots[SLOT_POSITION];
        const SlotRef &uvSlot = batch.slots[SLOT_TEXCOORD];
        const SlotRef *third = batch.slots[SLOT_COLOUR].present ? &batch.slots[SLOT_COLOUR] : nullptr;
        const SlotRef *fourth = batch.slots[SLOT_NORMAL].present ? &batch.slots[SLOT_NORMAL] : nullptr;
        const SlotRef *weighted = batch.slots[SLOT_WEIGHT].present ? &batch.slots[SLOT_WEIGHT] : nullptr;

        if (skinned_ && fourth && fourth->kind == VIF_FMT_FLOAT4) {
            weighted = fourth;
            fourth = nullptr;
        }
        if (prelit_) {
            if (!third) {
                SetError(error, "a prelit geometry has no colours");
                return false;
            }
            if (night_ && third->kind != VIF_FMT_SHORT4)
                lacksNight_ = true;
        }
        const SlotRef *normalSource = nullptr;
        if (normals_) {
            const SlotRef *source = fourth;
            if (!source && !prelit_ && third && third->kind == VIF_FMT_BYTE4)
                source = third;
            if (source && (source->kind == VIF_FMT_BYTE4 || source->kind == VIF_FMT_BYTE3))
                normalSource = source;
            else
                lacksNormals_ = true;
        }
        if (skinned_ && !weighted) {
            SetError(error, "a skinned geometry has no weights");
            return false;
        }

        const bool hasUv = layers_ > 0 && uvSlot.present;
        uint8_t uvParts = 0;
        uint8_t uvCompBytes = 0;
        if (hasUv)
            VifFormatInfo(uvSlot.kind, &uvParts, &uvCompBytes);

        for (uint16_t i = 0; i < count; ++i) {
            VertexKey key;
            if (posSlot.kind == VIF_FMT_SHORT4) {
                const uint8_t *p = meshData + posSlot.offset + static_cast<size_t>(i) * 8;
                key.posType = 0;
                key.posI[0] = ReadI16LE(p);
                key.posI[1] = ReadI16LE(p + 2);
                key.posI[2] = ReadI16LE(p + 4);
                const uint16_t w = ReadU16LE(p + 6);
                (*skipped)[i] = (w & SKIP_TRIANGLE) != 0 ? 1 : 0;
            } else if (posSlot.kind == VIF_FMT_FLOAT3) {
                const uint8_t *p = meshData + posSlot.offset + static_cast<size_t>(i) * 12;
                key.posType = 1;
                key.posF[0] = ReadU32LE(p);
                key.posF[1] = ReadU32LE(p + 4);
                key.posF[2] = ReadU32LE(p + 8);
            } else {
                SetError(error, "unsupported position vertex format " + HexFormat(posSlot.kind));
                return false;
            }

            if (hasUv) {
                const size_t stride = static_cast<size_t>(uvParts) * uvCompBytes;
                const uint8_t *p = meshData + uvSlot.offset + static_cast<size_t>(i) * stride;
                key.uvCount = uvParts;
                if (uvSlot.kind == VIF_FMT_SHORT2 || uvSlot.kind == VIF_FMT_SHORT4) {
                    key.uvIsFloat = 0;
                    for (uint8_t c = 0; c < uvParts; ++c)
                        key.uvI[c] = ReadI16LE(p + c * 2);
                } else if (uvSlot.kind == VIF_FMT_FLOAT2 || uvSlot.kind == VIF_FMT_FLOAT4) {
                    key.uvIsFloat = 1;
                    for (uint8_t c = 0; c < uvParts; ++c)
                        key.uvF[c] = ReadU32LE(p + c * 4);
                } else {
                    SetError(error, "unsupported texcoord vertex format " + HexFormat(uvSlot.kind));
                    return false;
                }
            }

            if (prelit_) {
                key.hasColour = 1;
                if (third->kind == VIF_FMT_BYTE4) {
                    const uint8_t *p = meshData + third->offset + static_cast<size_t>(i) * 4;
                    for (int c = 0; c < 4; ++c)
                        key.colour[c] = p[c];
                } else if (third->kind == VIF_FMT_SHORT4) {
                    const uint8_t *p = meshData + third->offset + static_cast<size_t>(i) * 8;
                    for (int c = 0; c < 4; ++c)
                        key.colour[c] = ReadI16LE(p + c * 2);
                } else {
                    SetError(error, "unsupported colour vertex format " + HexFormat(third->kind));
                    return false;
                }
            }

            if (normalSource) {
                key.hasNormal = 1;
                const size_t stride = normalSource->kind == VIF_FMT_BYTE4 ? 4 : 3;
                const uint8_t *p = meshData + normalSource->offset + static_cast<size_t>(i) * stride;
                key.normal[0] = static_cast<int8_t>(p[0]);
                key.normal[1] = static_cast<int8_t>(p[1]);
                key.normal[2] = static_cast<int8_t>(p[2]);
            }

            if (skinned_) {
                if (weighted->kind != VIF_FMT_FLOAT4) {
                    SetError(error, "unsupported skin weight format " + HexFormat(weighted->kind));
                    return false;
                }
                key.hasWeight = 1;
                const uint8_t *p = meshData + weighted->offset + static_cast<size_t>(i) * 16;
                for (int c = 0; c < 4; ++c)
                    key.weightBits[c] = ReadU32LE(p + c * 4);
            }

            bool hasNaN = false;
            if (key.posType == 1) {
                hasNaN = IsFloatNaN(key.posF[0]) || IsFloatNaN(key.posF[1]) || IsFloatNaN(key.posF[2]);
            }
            if (!hasNaN && key.uvCount > 0 && key.uvIsFloat) {
                for (int c = 0; c < key.uvCount; ++c) {
                    if (IsFloatNaN(key.uvF[c]))
                        hasNaN = true;
                }
            }
            if (!hasNaN && key.hasWeight) {
                for (int c = 0; c < 4; ++c) {
                    if (IsFloatNaN(key.weightBits[c]))
                        hasNaN = true;
                }
            }

            uint32_t number = 0;
            if (hasNaN) {
                // IEEE NaN values never compare equal, so keep each NaN vertex distinct.
                number = static_cast<uint32_t>(table_.size());
                table_.push_back(key);
            } else {
                auto it = index_.find(key);
                if (it == index_.end()) {
                    number = static_cast<uint32_t>(table_.size());
                    index_.emplace(key, number);
                    table_.push_back(key);
                } else {
                    number = it->second;
                }
            }
            indices->push_back(number);
        }
        return true;
    }

    const std::vector<VertexKey> &Table() const { return table_; }
    bool LacksNight() const { return lacksNight_; }
    bool LacksNormals() const { return lacksNormals_; }
    int Steps() const { return steps_; }

private:
    bool prelit_ = false;
    bool normals_ = false;
    uint32_t layers_ = 0;
    bool night_ = false;
    bool skinned_ = false;
    int steps_ = OBJECT_STEPS;
    bool lacksNight_ = false;
    bool lacksNormals_ = false;
    std::unordered_map<VertexKey, uint32_t, VertexKeyHash> index_;
    std::vector<VertexKey> table_;
};

struct Triangle {
    uint16_t a;
    uint16_t b;
    uint16_t c;
};

class Strip {
public:
    void Add(const std::vector<uint32_t> &batch, const std::vector<uint8_t> &skipped)
    {
        size_t first = 2;
        while (first < batch.size()) {
            if (skipped[first]) {
                ++first;
                continue;
            }
            size_t last = first;
            while (last + 1 < batch.size() && !skipped[last + 1])
                ++last;
            AppendRun(batch, first, last);
            first = last + 1;
        }
    }

    const std::vector<uint32_t> &Indices() const { return indices_; }
    const std::vector<Triangle> &Triangles() const { return triangles_; }

private:
    void AppendRun(const std::vector<uint32_t> &batch, size_t first, size_t last)
    {
        for (size_t end = first; end <= last; ++end) {
            const uint32_t a = batch[end - 2];
            const uint32_t b = batch[end - 1];
            const uint32_t c = batch[end];
            if (a != b && b != c && a != c) {
                if ((end & 1u) == 0)
                    triangles_.push_back(Triangle{static_cast<uint16_t>(a), static_cast<uint16_t>(b),
                                                  static_cast<uint16_t>(c)});
                else
                    triangles_.push_back(Triangle{static_cast<uint16_t>(b), static_cast<uint16_t>(a),
                                                  static_cast<uint16_t>(c)});
            }
        }

        const size_t odd = first & 1u;
        const uint32_t run0 = batch[first - 2];
        const uint32_t run1 = batch[first - 1];
        if (indices_.size() >= 2 && indices_[indices_.size() - 2] == run0 &&
            indices_[indices_.size() - 1] == run1 && (indices_.size() & 1u) == odd) {
            for (size_t k = first; k <= last; ++k)
                indices_.push_back(batch[k]);
            return;
        }
        if (!indices_.empty()) {
            // Repeat boundary indices to stitch separate strip runs with degenerate triangles.
            indices_.push_back(indices_.back());
            indices_.push_back(run0);
        }
        if ((indices_.size() & 1u) != odd)
            indices_.push_back(run0);
        for (size_t k = first - 2; k <= last; ++k)
            indices_.push_back(batch[k]);
    }

    std::vector<uint32_t> indices_;
    std::vector<Triangle> triangles_;
};

bool WeightsAndBones(const uint32_t rawBits[4], uint8_t bonesOut[4], float weightsOut[4],
                     std::string *error)
{
    double weights[4] = {0.0, 0.0, 0.0, 0.0};
    int bones[4] = {0, 0, 0, 0};
    int count = 0;

    // Decode bone indices stored in the low ten mantissa bits of each float.
    for (int i = 0; i < 4; ++i) {
        const uint32_t bits = rawBits[i];
        const float rawWeight = BitsToFloat(bits);
        if (!std::isfinite(rawWeight)) {
            SetError(error, "a skinned vertex has a non-finite weight");
            return false;
        }
        const double weight = static_cast<double>(BitsToFloat(bits & ~0x3FFu));
        if (!std::isfinite(weight)) {
            SetError(error, "a skinned vertex has a non-finite decoded weight");
            return false;
        }
        const int bone = static_cast<int>((bits & 0x3FFu) / 4u) - 1;
        if (weight > 0.0 && bone >= 0) {
            weights[count] = weight;
            bones[count] = bone;
            ++count;
        }
    }

    double total = 0.0;
    for (int i = 0; i < count; ++i)
        total += weights[i];
    if (!std::isfinite(total)) {
        SetError(error, "a skinned vertex has a non-finite weight total");
        return false;
    }
    if (total == 0.0) {
        bonesOut[0] = bonesOut[1] = bonesOut[2] = bonesOut[3] = 0;
        weightsOut[0] = 1.0f;
        weightsOut[1] = weightsOut[2] = weightsOut[3] = 0.0f;
        return true;
    }

    for (int i = 0; i < 4; ++i) {
        bonesOut[i] = static_cast<uint8_t>(i < count ? bones[i] : 0);
        weightsOut[i] = static_cast<float>(i < count ? (weights[i] / total) : 0.0);
    }
    return true;
}

void UnitNormal(const int8_t raw[3], float out[3])
{
    const double x = static_cast<double>(raw[0]);
    const double y = static_cast<double>(raw[1]);
    const double z = static_cast<double>(raw[2]);
    const double length = std::sqrt(x * x + y * y + z * z);
    if (length == 0.0) {
        out[0] = out[1] = out[2] = 0.0f;
    } else {
        out[0] = static_cast<float>(x / length);
        out[1] = static_cast<float>(y / length);
        out[2] = static_cast<float>(z / length);
    }
}

bool ConvertSkin(const Chunk &chunk, const Vertices &vertices, std::vector<uint8_t> *out,
                 std::string *error)
{
    const std::vector<uint8_t> &data = chunk.data;
    if (data.size() < 20 || ReadU32LE(data.data() + 12) != PLATFORM_PS2_MODEL) {
        SetError(error, "the skin is not the PlayStation 2's");
        return false;
    }
    const uint8_t bones = data[16];
    const uint8_t used = data[17];
    const uint8_t weights = data[18];
    const size_t usedOffset = 20;
    const size_t matrixOffset = usedOffset + used;
    const size_t matrixBytes = static_cast<size_t>(bones) * 64;
    if (matrixOffset > data.size() || matrixBytes > data.size() - matrixOffset) {
        SetError(error, "the skin has no complete set of matrices");
        return false;
    }

    const auto &table = vertices.Table();
    std::vector<uint8_t> boneIndices;
    boneIndices.reserve(table.size() * 4);
    std::vector<uint8_t> weightValues;
    weightValues.reserve(table.size() * 16);

    for (const VertexKey &vertex : table) {
        if (!vertex.hasWeight) {
            SetError(error, "a skinned vertex has no weights");
            return false;
        }
        uint8_t boneRow[4];
        float weightRow[4];
        if (!WeightsAndBones(vertex.weightBits, boneRow, weightRow, error))
            return false;
        for (int c = 0; c < 4; ++c) {
            if (boneRow[c] >= bones) {
                SetError(error, "a vertex names a bone that the skin does not have");
                return false;
            }
            boneIndices.push_back(boneRow[c]);
        }
        for (int c = 0; c < 4; ++c)
            AppendF32LE(weightValues, weightRow[c]);
    }

    out->clear();
    out->reserve(4 + used + boneIndices.size() + weightValues.size() + matrixBytes + 12);
    out->push_back(bones);
    out->push_back(used);
    out->push_back(weights);
    out->push_back(0);
    out->insert(out->end(), data.begin() + usedOffset, data.begin() + matrixOffset);
    out->insert(out->end(), boneIndices.begin(), boneIndices.end());
    out->insert(out->end(), weightValues.begin(), weightValues.end());
    out->insert(out->end(), data.begin() + matrixOffset, data.begin() + matrixOffset + matrixBytes);
    // Bone splitting metadata stays zeroed for plain PC skin geometry.
    out->insert(out->end(), 12, 0);
    return true;
}

bool ConvertGeometry(Chunk &geometry, uint32_t pipeline, Report *report, std::string *error)
{
    Chunk *head = geometry.Child(RW_STRUCT);
    if (!head || head->data.size() < 16) {
        SetError(error, "the geometry has no header");
        return false;
    }
    const uint32_t flags = ReadU32LE(head->data.data());
    const uint32_t triangleCount = ReadU32LE(head->data.data() + 4);
    const uint32_t vertexCount = ReadU32LE(head->data.data() + 8);
    const uint32_t morphs = ReadU32LE(head->data.data() + 12);
    if ((flags & GEOM_FLAG_NATIVE) == 0) {
        SetError(error, "the geometry is not native");
        return false;
    }
    if (morphs != 1 || head->data.size() != 40) {
        SetError(error, "the geometry has more than one shape");
        return false;
    }
    uint8_t sphere[16];
    std::memcpy(sphere, head->data.data() + 16, 16);

    Chunk *extension = geometry.Child(RW_EXTENSION);
    if (!extension) {
        SetError(error, "the geometry has no native data");
        return false;
    }
    Chunk *native = extension->Child(RW_NATIVE_DATA);
    Chunk *meshList = extension->Child(RW_MESH_LIST);
    Chunk *skin = extension->Child(RW_SKIN);
    Chunk *night = extension->Child(RW_NIGHT_COLOURS);
    if (!native || !meshList) {
        SetError(error, "the geometry has no native data");
        return false;
    }
    if (meshList->data.size() < 12) {
        SetError(error, "the geometry has an incomplete mesh list");
        return false;
    }

    const uint32_t layers = (flags >> 16) & 0xFFu;
    const uint32_t meshCount = ReadU32LE(meshList->data.data() + 4);
    if (meshList->data.size() < 12 + static_cast<uint64_t>(meshCount) * 8) {
        SetError(error, "the geometry has an incomplete mesh list");
        return false;
    }
    std::vector<uint32_t> materials(meshCount);
    for (uint32_t m = 0; m < meshCount; ++m) {
        materials[m] = ReadU32LE(meshList->data.data() + 12 + static_cast<size_t>(m) * 8 + 4);
        if (materials[m] > 0xFFFFu) {
            SetError(error, "a mesh material index exceeds 16 bits");
            return false;
        }
    }

    std::vector<NativeMeshSlice> nativeMeshes;
    if (!ExtractNativeMeshes(*native, &nativeMeshes, error))
        return false;
    if (nativeMeshes.size() != meshCount) {
        SetError(error, std::to_string(nativeMeshes.size()) + " native meshes for " +
                            std::to_string(meshCount) + " in the list");
        return false;
    }

    Vertices vertices(flags, layers, night != nullptr, skin != nullptr,
                      PickSteps(pipeline, skin != nullptr));
    std::vector<Strip> strips;
    strips.reserve(meshCount);

    std::vector<Batch> batches;
    std::vector<uint32_t> batchIndices;
    std::vector<uint8_t> batchSkipped;
    for (const NativeMeshSlice &mesh : nativeMeshes) {
        if (!ParseMeshBatches(mesh.data, mesh.size, &batches, error))
            return false;
        Strip strip;
        for (const Batch &batch : batches) {
            if (!vertices.AddBatch(mesh.data, batch, &batchIndices, &batchSkipped, error))
                return false;
            strip.Add(batchIndices, batchSkipped);
        }
        strips.push_back(std::move(strip));
    }

    const size_t count = vertices.Table().size();
    if (count > 0xFFFFu) {
        SetError(error, std::to_string(count) + " vertices do not fit 16-bit indices");
        return false;
    }

    uint32_t outFlags = flags & ~GEOM_FLAG_NATIVE;
    if (vertices.LacksNormals()) {
        outFlags &= ~GEOM_FLAG_NORMALS;
        if (report)
            report->Add("geometries without the normals they announce");
    }
    const bool prelit = (outFlags & GEOM_FLAG_PRELIT) != 0;
    const bool normals = (outFlags & GEOM_FLAG_NORMALS) != 0;

    size_t totalTriangles = 0;
    size_t totalStripIndices = 0;
    for (const Strip &strip : strips) {
        if (strip.Indices().size() > std::numeric_limits<uint32_t>::max()) {
            SetError(error, "geometry strip index count exceeds 32-bit range");
            return false;
        }
        if (strip.Triangles().size() > std::numeric_limits<uint32_t>::max() - totalTriangles ||
            strip.Indices().size() > std::numeric_limits<uint32_t>::max() - totalStripIndices) {
            SetError(error, "geometry triangle or strip count exceeds 32-bit range");
            return false;
        }
        totalTriangles += strip.Triangles().size();
        totalStripIndices += strip.Indices().size();
    }

    std::vector<uint8_t> body;
    const uint64_t bodyEstimate64 =
        16u + (prelit ? static_cast<uint64_t>(count) * 4u : 0u) +
        static_cast<uint64_t>(count) * layers * 8u + static_cast<uint64_t>(totalTriangles) * 8u +
        24u + static_cast<uint64_t>(count) * 12u +
        (normals ? static_cast<uint64_t>(count) * 12u : 0u);
    if (bodyEstimate64 <= static_cast<uint64_t>(std::numeric_limits<size_t>::max()))
        body.reserve(static_cast<size_t>(bodyEstimate64));

    AppendU32LE(body, outFlags);
    AppendU32LE(body, static_cast<uint32_t>(totalTriangles));
    AppendU32LE(body, static_cast<uint32_t>(count));
    AppendU32LE(body, 1);

    const auto &table = vertices.Table();
    if (prelit) {
        for (const VertexKey &vertex : table) {
            for (int c = 0; c < 4; ++c)
                body.push_back(static_cast<uint8_t>(vertex.colour[c] & 0xFF));
        }
    }

    for (uint32_t layer = 0; layer < layers; ++layer) {
        const uint32_t need = 2u * layer + 2u;
        for (const VertexKey &vertex : table) {
            if (2u * layer + 1u >= 4u || vertex.uvCount < need) {
                AppendF32LE(body, 0.0f);
                AppendF32LE(body, 0.0f);
            } else if (!vertex.uvIsFloat) {
                AppendF32LE(body, static_cast<float>(static_cast<double>(vertex.uvI[2 * layer]) /
                                                     TEXCOORD_STEPS));
                AppendF32LE(body, static_cast<float>(static_cast<double>(vertex.uvI[2 * layer + 1]) /
                                                     TEXCOORD_STEPS));
            } else {
                AppendU32LE(body, vertex.uvF[2 * layer]);
                AppendU32LE(body, vertex.uvF[2 * layer + 1]);
            }
        }
    }

    for (size_t m = 0; m < strips.size(); ++m) {
        const uint16_t material = static_cast<uint16_t>(materials[m]);
        for (const Triangle &tri : strips[m].Triangles()) {
            AppendU16LE(body, tri.b);
            AppendU16LE(body, tri.a);
            AppendU16LE(body, material);
            AppendU16LE(body, tri.c);
        }
    }

    body.insert(body.end(), sphere, sphere + 16);
    AppendU32LE(body, 1);
    AppendU32LE(body, normals ? 1u : 0u);

    const double invSteps = 1.0 / static_cast<double>(vertices.Steps());
    for (const VertexKey &vertex : table) {
        if (vertex.posType == 0) {
            AppendF32LE(body, static_cast<float>(static_cast<double>(vertex.posI[0]) * invSteps));
            AppendF32LE(body, static_cast<float>(static_cast<double>(vertex.posI[1]) * invSteps));
            AppendF32LE(body, static_cast<float>(static_cast<double>(vertex.posI[2]) * invSteps));
        } else {
            AppendU32LE(body, vertex.posF[0]);
            AppendU32LE(body, vertex.posF[1]);
            AppendU32LE(body, vertex.posF[2]);
        }
    }

    if (normals) {
        for (const VertexKey &vertex : table) {
            float n[3];
            UnitNormal(vertex.normal, n);
            AppendF32LE(body, n[0]);
            AppendF32LE(body, n[1]);
            AppendF32LE(body, n[2]);
        }
    }
    head->data = std::move(body);

    std::vector<uint8_t> stripData;
    const uint64_t stripEstimate64 =
        12u + static_cast<uint64_t>(meshCount) * 8u + static_cast<uint64_t>(totalStripIndices) * 4u;
    if (stripEstimate64 <= static_cast<uint64_t>(std::numeric_limits<size_t>::max()))
        stripData.reserve(static_cast<size_t>(stripEstimate64));
    AppendU32LE(stripData, 1);
    AppendU32LE(stripData, meshCount);
    AppendU32LE(stripData, static_cast<uint32_t>(totalStripIndices));
    for (size_t m = 0; m < strips.size(); ++m) {
        const auto &indices = strips[m].Indices();
        AppendU32LE(stripData, static_cast<uint32_t>(indices.size()));
        AppendU32LE(stripData, materials[m]);
        for (uint32_t idx : indices)
            AppendU32LE(stripData, idx);
    }
    meshList->data = std::move(stripData);

    std::vector<Chunk> kept;
    kept.reserve(extension->children.size());
    for (Chunk &child : extension->children) {
        if (child.kind == RW_NATIVE_DATA || child.kind == RW_SKY_STRIP_FLAGS)
            continue;
        if (child.kind == RW_SKIN) {
            std::vector<uint8_t> convertedSkin;
            if (!ConvertSkin(child, vertices, &convertedSkin, error))
                return false;
            child.data = std::move(convertedSkin);
        } else if (child.kind == RW_NIGHT_COLOURS) {
            if (!prelit || vertices.LacksNight()) {
                if (report)
                    report->Add("geometries without packed night colours");
                continue;
            }
            std::vector<uint8_t> nightData;
            nightData.reserve(4 + count * 4);
            AppendU32LE(nightData, 1);
            for (const VertexKey &vertex : table) {
                for (int c = 0; c < 4; ++c)
                    nightData.push_back(
                        static_cast<uint8_t>((static_cast<uint32_t>(vertex.colour[c]) >> 8) & 0xFFu));
            }
            child.data = std::move(nightData);
        }
        kept.push_back(std::move(child));
    }
    extension->children = std::move(kept);

    if (report) {
        report->Add("geometries");
        report->Add("vertices", count);
        report->Add("stated vertices", vertexCount);
        report->Add("triangles", totalTriangles);
        report->Add("stated triangles", triangleCount);
        report->Add("strip indices", totalStripIndices);
        if (count > vertexCount)
            report->Add("geometries with more vertices than stated");
    }
    return true;
}

bool ConvertTextureReference(Chunk &texture, std::string *error)
{
    Chunk *head = texture.Child(RW_STRUCT);
    if (!head || head->data.size() < 2) {
        SetError(error, "the texture reference has no valid header");
        return false;
    }
    std::vector<uint8_t> trimmed;
    trimmed.reserve(4);
    trimmed.insert(trimmed.end(), head->data.begin(), head->data.begin() + 2);
    trimmed.push_back(0);
    trimmed.push_back(0);
    head->data = std::move(trimmed);
    Chunk *extension = texture.Child(RW_EXTENSION);
    if (extension) {
        auto &children = extension->children;
        children.erase(std::remove_if(children.begin(), children.end(),
                                      [](const Chunk &c) { return c.kind == RW_SKY_MIPMAP; }),
                       children.end());
    }
    return true;
}

bool ConvertMaterials(Chunk &geometry, std::string *error)
{
    Chunk *materials = geometry.Child(RW_MATERIAL_LIST);
    if (!materials) {
        SetError(error, "the geometry has no material list");
        return false;
    }
    for (Chunk *material : materials->All(RW_MATERIAL)) {
        Chunk *extension = material->Child(RW_EXTENSION);
        if (extension) {
            auto &children = extension->children;
            children.erase(
                std::remove_if(children.begin(), children.end(),
                               [](const Chunk &c) { return c.kind == RW_RIGHT_TO_RENDER; }),
                children.end());
        }
        for (Chunk *texture : material->All(RW_TEXTURE)) {
            if (!ConvertTextureReference(*texture, error))
                return false;
        }
    }
    return true;
}

bool AtomicPipeline(const Chunk &atomic, uint32_t *pipelineOut, std::string *error)
{
    *pipelineOut = 0;
    const Chunk *extension = atomic.Child(RW_EXTENSION);
    if (!extension)
        return true;
    for (const Chunk *child : extension->All(RW_RIGHT_TO_RENDER)) {
        if (child->data.size() < 8) {
            SetError(error, "a right-to-render chunk is truncated");
            return false;
        }
        if (ReadU32LE(child->data.data()) == RW_SKY_PIPELINE) {
            *pipelineOut = ReadU32LE(child->data.data() + 4);
            return true;
        }
    }
    return true;
}

bool ConvertAtomic(Chunk &atomic, bool skinned, bool reflective, std::string *error)
{
    Chunk *extension = atomic.Child(RW_EXTENSION);
    if (!extension) {
        SetError(error, "an atomic has no extension");
        return false;
    }
    std::vector<Chunk> children;
    children.reserve(extension->children.size() + 2);
    bool hasEffects = false;
    for (Chunk &child : extension->children) {
        if (child.kind == RW_RIGHT_TO_RENDER)
            continue;
        if (child.kind == RW_MATERIAL_EFFECTS)
            hasEffects = true;
        children.push_back(std::move(child));
    }

    const uint32_t version = atomic.version;
    if (skinned) {
        std::vector<uint8_t> payload;
        AppendU32LE(payload, RW_SKIN);
        AppendU32LE(payload, 1);
        children.insert(children.begin(), Chunk::Leaf(RW_RIGHT_TO_RENDER, version, std::move(payload)));
    } else if (hasEffects) {
        std::vector<uint8_t> payload;
        AppendU32LE(payload, RW_MATERIAL_EFFECTS);
        AppendU32LE(payload, 0);
        children.insert(children.begin(), Chunk::Leaf(RW_RIGHT_TO_RENDER, version, std::move(payload)));
    }
    if (reflective) {
        std::vector<uint8_t> payload;
        AppendU32LE(payload, PC_REFLECTIVE_PIPE);
        children.push_back(Chunk::Leaf(RW_PIPELINE_ID, version, std::move(payload)));
    }
    extension->children = std::move(children);
    return true;
}

unsigned char ToLowerAsciiChar(unsigned char c)
{
    if (c >= 'A' && c <= 'Z')
        return static_cast<unsigned char>(c + ('a' - 'A'));
    return c;
}

bool EndsWithIgnoreCase(const std::string &value, const char *suffix)
{
    const size_t suffixLen = std::strlen(suffix);
    if (value.size() < suffixLen)
        return false;
    const size_t start = value.size() - suffixLen;
    for (size_t i = 0; i < suffixLen; ++i) {
        const unsigned char a = static_cast<unsigned char>(value[start + i]);
        const unsigned char b = static_cast<unsigned char>(suffix[i]);
        if (ToLowerAsciiChar(a) != ToLowerAsciiChar(b))
            return false;
    }
    return true;
}

unsigned ResolveThreads(unsigned requested)
{
    unsigned count = requested != 0 ? requested : std::max(1u, std::thread::hardware_concurrency());
    if (count < 1)
        count = 1;
    if (count > MAX_WORKER_THREADS)
        count = MAX_WORKER_THREADS;
    return count;
}

struct ConvertedEntry {
    std::string name;
    std::vector<uint8_t> data;
    Report report;
    std::string error;
    bool ok = false;
    bool ready = false;
};

void ProcessArchiveEntry(const Archive &archive, const ArchiveEntry &entry, bool clothes,
                         ConvertedEntry *out)
{
    out->name = entry.name;
    out->data.clear();
    out->report.counts.clear();
    out->error.clear();
    out->ok = false;

    std::vector<uint8_t> raw;
    if (!archive.ReadEntry(entry, &raw, &out->error))
        return;

    if (EndsWithIgnoreCase(entry.name, ".dff") && !clothes) {
        if (!ConvertModel(raw.data(), raw.size(), &out->data, &out->report, &out->error))
            return;
    } else if (EndsWithIgnoreCase(entry.name, ".txd")) {
        if (!ConvertDictionary(raw.data(), raw.size(), &out->data, &out->report, clothes,
                               &out->error)) {
            return;
        }
    } else {
        out->data = std::move(raw);
        out->report.Add("other entries kept");
    }
    out->ok = true;
}

bool ParseChunksDepth(const uint8_t *data, size_t offset, size_t end,
                      ContainerPredicate isContainer, unsigned depth, std::vector<Chunk> *out,
                      std::string *error)
{
    if (depth > MAX_CHUNK_DEPTH) {
        SetError(error, "RenderWare chunk nesting exceeds maximum depth");
        return false;
    }
    out->clear();
    while (offset + 12 <= end) {
        const uint32_t kind = ReadU32LE(data + offset);
        const uint32_t size = ReadU32LE(data + offset + 4);
        const uint32_t version = ReadU32LE(data + offset + 8);
        if (kind == 0 && size == 0)
            break;
        const size_t headerOffset = offset;
        offset += 12;
        if (size > end - offset) {
            SetError(error, "chunk " + HexFormat(kind) + " at " + HexFormat(headerOffset) +
                                " is longer than its parent");
            return false;
        }
        if (isContainer && isContainer(kind)) {
            std::vector<Chunk> children;
            if (!ParseChunksDepth(data, offset, offset + size, isContainer, depth + 1, &children,
                                  error)) {
                return false;
            }
            out->push_back(Chunk::Container(kind, version, std::move(children)));
        } else {
            out->push_back(Chunk::Leaf(
                kind, version, std::vector<uint8_t>(data + offset, data + offset + size)));
        }
        offset += size;
    }
    return true;
}

bool CheckChunkSize32(const Chunk &chunk, uint64_t *payloadOut)
{
    if (!chunk.isContainer) {
        if (chunk.data.size() > std::numeric_limits<uint32_t>::max())
            return false;
        *payloadOut = static_cast<uint64_t>(chunk.data.size());
        return true;
    }
    uint64_t total = 0;
    for (const Chunk &child : chunk.children) {
        uint64_t childPayload = 0;
        if (!CheckChunkSize32(child, &childPayload))
            return false;
        if (childPayload > std::numeric_limits<uint32_t>::max() - 12u ||
            12u + childPayload > std::numeric_limits<uint32_t>::max() - total) {
            return false;
        }
        total += 12u + childPayload;
    }
    *payloadOut = total;
    return true;
}

}  // namespace

Chunk Chunk::Leaf(uint32_t kind, uint32_t version, std::vector<uint8_t> data)
{
    Chunk c;
    c.kind = kind;
    c.version = version;
    c.isContainer = false;
    c.data = std::move(data);
    return c;
}

Chunk Chunk::Container(uint32_t kind, uint32_t version, std::vector<Chunk> children)
{
    Chunk c;
    c.kind = kind;
    c.version = version;
    c.isContainer = true;
    c.children = std::move(children);
    return c;
}

Chunk *Chunk::Child(uint32_t targetKind)
{
    for (Chunk &child : children) {
        if (child.kind == targetKind)
            return &child;
    }
    return nullptr;
}

const Chunk *Chunk::Child(uint32_t targetKind) const
{
    for (const Chunk &child : children) {
        if (child.kind == targetKind)
            return &child;
    }
    return nullptr;
}

std::vector<Chunk *> Chunk::All(uint32_t targetKind)
{
    std::vector<Chunk *> out;
    for (Chunk &child : children) {
        if (child.kind == targetKind)
            out.push_back(&child);
    }
    return out;
}

std::vector<const Chunk *> Chunk::All(uint32_t targetKind) const
{
    std::vector<const Chunk *> out;
    for (const Chunk &child : children) {
        if (child.kind == targetKind)
            out.push_back(&child);
    }
    return out;
}

uint32_t Chunk::PayloadSize() const
{
    if (!isContainer)
        return static_cast<uint32_t>(data.size());
    uint32_t total = 0;
    for (const Chunk &child : children)
        total += 12 + child.PayloadSize();
    return total;
}

void Chunk::PackInto(std::vector<uint8_t> &out) const
{
    const uint32_t payloadSize = PayloadSize();
    AppendU32LE(out, kind);
    AppendU32LE(out, payloadSize);
    AppendU32LE(out, version);
    if (!isContainer) {
        out.insert(out.end(), data.begin(), data.end());
    } else {
        for (const Chunk &child : children)
            child.PackInto(out);
    }
}

std::vector<uint8_t> Chunk::Pack() const
{
    std::vector<uint8_t> out;
    out.reserve(12 + PayloadSize());
    PackInto(out);
    return out;
}

void Report::Add(const std::string &name, uint64_t number)
{
    counts[name] += number;
}

void Report::Merge(const Report &other)
{
    for (const auto &kv : other.counts)
        counts[kv.first] += kv.second;
}

uint64_t Report::Get(const std::string &name) const
{
    auto it = counts.find(name);
    return it != counts.end() ? it->second : 0;
}

bool IsModelContainer(uint32_t kind)
{
    switch (kind) {
        case RW_EXTENSION:
        case RW_TEXTURE:
        case RW_MATERIAL:
        case RW_MATERIAL_LIST:
        case RW_FRAME_LIST:
        case RW_GEOMETRY:
        case RW_CLUMP:
        case RW_LIGHT:
        case RW_ATOMIC:
        case RW_GEOMETRY_LIST:
            return true;
        default:
            return false;
    }
}

bool IsTextureContainer(uint32_t kind)
{
    return kind == RW_TEX_DICTIONARY || kind == RW_NATIVE_TEXTURE;
}

bool IsNoContainer(uint32_t)
{
    return false;
}

bool ParseChunks(const uint8_t *data, size_t offset, size_t end, ContainerPredicate isContainer,
                 std::vector<Chunk> *out, std::string *error)
{
    return ParseChunksDepth(data, offset, end, isContainer, 0, out, error);
}

bool ParseFile(const uint8_t *data, size_t size, ContainerPredicate isContainer,
               std::vector<Chunk> *out, std::string *error)
{
    out->clear();
    if (size < 12)
        return true;

    // Stop before trailing sector padding that may carry leftover bytes from other files.
    const uint32_t version = ReadU32LE(data + 8);
    size_t end = 0;
    while (end + 12 <= size && ReadU32LE(data + end + 8) == version) {
        const uint32_t chunkSize = ReadU32LE(data + end + 4);
        if (static_cast<uint64_t>(chunkSize) > size - (end + 12))
            break;
        end += 12 + chunkSize;
    }
    return ParseChunks(data, 0, end, isContainer, out, error);
}

int PickSteps(uint32_t pipeline, bool skinned)
{
    if (!skinned && (pipeline == SKY_BUILDING_PIPE_0 || pipeline == SKY_BUILDING_PIPE_1))
        return BUILDING_STEPS;
    return OBJECT_STEPS;
}

bool ConvertModel(const uint8_t *data, size_t size, std::vector<uint8_t> *out, Report *report,
                  std::string *error)
{
    if (!out) {
        SetError(error, "output model buffer is null");
        return false;
    }

    std::vector<Chunk> chunks;
    if (!ParseFile(data, size, IsModelContainer, &chunks, error))
        return false;

    std::vector<Chunk *> clumps;
    for (Chunk &chunk : chunks) {
        if (chunk.kind == RW_CLUMP)
            clumps.push_back(&chunk);
    }
    if (clumps.empty()) {
        SetError(error, "the file holds no model");
        return false;
    }

    for (Chunk *clump : clumps) {
        Chunk *geomList = clump->Child(RW_GEOMETRY_LIST);
        std::vector<Chunk *> geometries = geomList ? geomList->All(RW_GEOMETRY) : std::vector<Chunk *>{};

        std::map<uint32_t, uint32_t> pipelines;
        std::map<uint32_t, bool> skinned;
        for (size_t i = 0; i < geometries.size(); ++i) {
            Chunk *ext = geometries[i]->Child(RW_EXTENSION);
            if (!ext) {
                SetError(error, "geometry " + std::to_string(i) + " has no extension");
                return false;
            }
            skinned[static_cast<uint32_t>(i)] = ext->Child(RW_SKIN) != nullptr;
        }

        std::vector<Chunk *> atomics = clump->All(RW_ATOMIC);
        for (Chunk *atomic : atomics) {
            Chunk *head = atomic->Child(RW_STRUCT);
            if (!head || head->data.size() < 16) {
                SetError(error, "an atomic has no header");
                return false;
            }
            const uint32_t number = ReadU32LE(head->data.data() + 4);
            if (number >= geometries.size()) {
                SetError(error, "an atomic references an out-of-range geometry");
                return false;
            }
            uint32_t pipe = 0;
            if (!AtomicPipeline(*atomic, &pipe, error))
                return false;
            pipelines[number] = pipe;
        }

        const Chunk *clumpExt = clump->Child(RW_EXTENSION);
        const Chunk *collisionOwner = clumpExt ? clumpExt : clump;
        const bool vehicle = collisionOwner->Child(RW_COLLISION) != nullptr;

        for (size_t i = 0; i < geometries.size(); ++i) {
            const uint32_t key = static_cast<uint32_t>(i);
            const auto pipeIt = pipelines.find(key);
            const uint32_t pipeline = pipeIt != pipelines.end() ? pipeIt->second : 0;
            if (!ConvertGeometry(*geometries[i], pipeline, report, error))
                return false;
            if (!ConvertMaterials(*geometries[i], error))
                return false;
        }

        for (Chunk *atomic : atomics) {
            const uint32_t number = ReadU32LE(atomic->Child(RW_STRUCT)->data.data() + 4);
            const auto pipeIt = pipelines.find(number);
            const uint32_t pipeline = pipeIt != pipelines.end() ? pipeIt->second : 0;
            const auto skinIt = skinned.find(number);
            const bool isSkinned = skinIt != skinned.end() && skinIt->second;
            // Reflective map atomics get PC pipeline tags while vehicles carry collision chunks.
            const bool reflective = !vehicle && pipeline == SKY_REFLECTIVE_PIPE;
            if (!ConvertAtomic(*atomic, isSkinned, reflective, error))
                return false;
            if (reflective && report)
                report->Add("reflective map atomics");
        }
    }

    if (report)
        report->Add("models converted");

    uint64_t totalBytes64 = 0;
    for (const Chunk &chunk : chunks) {
        uint64_t payload64 = 0;
        if (!CheckChunkSize32(chunk, &payload64) ||
            payload64 > std::numeric_limits<uint64_t>::max() - 12u ||
            12u + payload64 > std::numeric_limits<uint64_t>::max() - totalBytes64) {
            SetError(error, "converted model exceeds 32-bit RenderWare chunk size");
            return false;
        }
        totalBytes64 += 12u + payload64;
    }
    if (totalBytes64 > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
        SetError(error, "converted model exceeds addressable memory");
        return false;
    }
    out->clear();
    out->reserve(static_cast<size_t>(totalBytes64));
    for (const Chunk &chunk : chunks)
        chunk.PackInto(*out);
    return true;
}

bool ConvertArchive(const std::string &imagePath, uint64_t archiveOffset,
                    const std::string &targetPath, const ArchiveConversionOptions &options,
                    ArchiveConversionResult *result, std::string *error)
{
    if (!result) {
        SetError(error, "archive conversion result is null");
        return false;
    }
    *result = ArchiveConversionResult{};

    Archive source;
    if (!source.Open(imagePath, archiveOffset, error))
        return false;
    const std::vector<ArchiveEntry> entries = source.Entries();
    const uint32_t total = static_cast<uint32_t>(entries.size());

    ArchiveWriter writer;
    if (!writer.Open(targetPath, total, error))
        return false;

    const unsigned threads = ResolveThreads(options.jobs);
    if (threads <= 1 || total <= 1) {
        ConvertedEntry item;
        for (uint32_t i = 0; i < total; ++i) {
            if (options.cancel && options.cancel->load(std::memory_order_relaxed)) {
                result->cancelled = true;
                writer.Abort();
                return false;
            }
            ProcessArchiveEntry(source, entries[i], options.clothes, &item);
            if (!item.ok) {
                result->failures[item.name] = item.error;
            } else {
                if (!writer.Add(item.name, item.data, error)) {
                    writer.Abort();
                    return false;
                }
                result->report.Merge(item.report);
            }
            if (options.onProgress)
                options.onProgress(i + 1, total, entries[i].name);
        }
    } else {
        source.Close();
        const size_t windowSize = std::min<size_t>(
            total, std::max<size_t>(ARCHIVE_WINDOW, static_cast<size_t>(threads) * 4));
        std::vector<ConvertedEntry> window(windowSize);

        std::mutex mutex;
        std::condition_variable cvWorker;
        std::condition_variable cvWriter;
        uint32_t nextClaim = 0;
        uint32_t nextWrite = 0;
        unsigned activeWorkers = 0;
        bool fatalAbort = false;
        std::string fatalError;

        auto workerFn = [&]() {
            struct WorkerExitGuard {
                std::mutex &m;
                unsigned &active;
                std::condition_variable &cvW;
                ~WorkerExitGuard()
                {
                    {
                        std::lock_guard<std::mutex> lock(m);
                        --active;
                    }
                    cvW.notify_all();
                }
            } exitGuard{mutex, activeWorkers, cvWriter};

            try {
                Archive workerArchive;
                std::string openError;
                if (!workerArchive.Open(imagePath, archiveOffset, &openError)) {
                    std::lock_guard<std::mutex> lock(mutex);
                    if (!fatalAbort) {
                        fatalAbort = true;
                        fatalError = openError;
                    }
                    cvWorker.notify_all();
                    cvWriter.notify_all();
                    return;
                }

                while (true) {
                    uint32_t idx = 0;
                    {
                        std::unique_lock<std::mutex> lock(mutex);
                        while (!cvWorker.wait_for(lock, std::chrono::milliseconds(50), [&]() {
                            return fatalAbort ||
                                   (options.cancel &&
                                    options.cancel->load(std::memory_order_relaxed)) ||
                                   nextClaim >= total ||
                                   (nextClaim - nextWrite) < windowSize;
                        })) {
                        }
                        if (fatalAbort ||
                            (options.cancel && options.cancel->load(std::memory_order_relaxed)) ||
                            nextClaim >= total) {
                            return;
                        }
                        idx = nextClaim++;
                    }

                    ConvertedEntry local;
                    ProcessArchiveEntry(workerArchive, entries[idx], options.clothes, &local);

                    {
                        std::lock_guard<std::mutex> lock(mutex);
                        ConvertedEntry &slot = window[idx % windowSize];
                        slot = std::move(local);
                        slot.ready = true;
                    }
                    cvWriter.notify_one();
                }
            } catch (const std::exception &ex) {
                std::lock_guard<std::mutex> lock(mutex);
                if (!fatalAbort) {
                    fatalAbort = true;
                    fatalError = std::string("archive worker failed: ") + ex.what();
                }
                cvWorker.notify_all();
                cvWriter.notify_all();
            } catch (...) {
                std::lock_guard<std::mutex> lock(mutex);
                if (!fatalAbort) {
                    fatalAbort = true;
                    fatalError = "archive worker failed with unknown exception";
                }
                cvWorker.notify_all();
                cvWriter.notify_all();
            }
        };

        std::vector<std::thread> pool;
        pool.reserve(threads);
        struct PoolJoinGuard {
            std::vector<std::thread> &threads;
            std::mutex &m;
            bool &abortFlag;
            std::condition_variable &cvW;
            ~PoolJoinGuard()
            {
                {
                    std::lock_guard<std::mutex> lock(m);
                    abortFlag = true;
                }
                cvW.notify_all();
                for (std::thread &worker : threads) {
                    if (worker.joinable())
                        worker.join();
                }
            }
        } poolGuard{pool, mutex, fatalAbort, cvWorker};
        bool spawnFailed = false;
        std::string spawnError;
        for (unsigned t = 0; t < threads; ++t) {
            {
                std::lock_guard<std::mutex> lock(mutex);
                ++activeWorkers;
            }
            try {
                pool.emplace_back(workerFn);
            } catch (const std::exception &ex) {
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    --activeWorkers;
                    if (!fatalAbort) {
                        fatalAbort = true;
                        fatalError = std::string("failed to start archive worker thread: ") + ex.what();
                    }
                    spawnError = fatalError;
                }
                spawnFailed = true;
                cvWorker.notify_all();
                cvWriter.notify_all();
                break;
            } catch (...) {
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    --activeWorkers;
                    if (!fatalAbort) {
                        fatalAbort = true;
                        fatalError = "failed to start archive worker thread";
                    }
                    spawnError = fatalError;
                }
                spawnFailed = true;
                cvWorker.notify_all();
                cvWriter.notify_all();
                break;
            }
        }
        if (spawnFailed) {
            for (std::thread &worker : pool) {
                if (worker.joinable())
                    worker.join();
            }
            writer.Abort();
            SetError(error, spawnError);
            return false;
        }

        bool writeOk = true;
        std::string writeError;
        while (nextWrite < total) {
            ConvertedEntry current;
            {
                std::unique_lock<std::mutex> lock(mutex);
                while (!cvWriter.wait_for(lock, std::chrono::milliseconds(50), [&]() {
                    return fatalAbort ||
                           (options.cancel && options.cancel->load(std::memory_order_relaxed)) ||
                           window[nextWrite % windowSize].ready ||
                           activeWorkers == 0;
                })) {
                }
                if (fatalAbort) {
                    writeOk = false;
                    writeError = fatalError;
                    break;
                }
                if (options.cancel && options.cancel->load(std::memory_order_relaxed)) {
                    result->cancelled = true;
                    writeOk = false;
                    break;
                }
                ConvertedEntry &slot = window[nextWrite % windowSize];
                if (!slot.ready) {
                    if (options.cancel && options.cancel->load(std::memory_order_relaxed)) {
                        result->cancelled = true;
                    } else {
                        writeError = fatalError.empty() ? "archive worker exited before completing slot"
                                                        : fatalError;
                    }
                    writeOk = false;
                    break;
                }
                current = std::move(slot);
                slot = ConvertedEntry{};
                ++nextWrite;
            }
            cvWorker.notify_one();

            if (!current.ok) {
                result->failures[current.name] = current.error;
            } else {
                if (!writer.Add(current.name, current.data, &writeError)) {
                    writeOk = false;
                    std::lock_guard<std::mutex> lock(mutex);
                    fatalAbort = true;
                    cvWorker.notify_all();
                    break;
                }
                result->report.Merge(current.report);
            }
            if (options.onProgress)
                options.onProgress(nextWrite, total, current.name);
        }

        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!writeOk)
                fatalAbort = true;
            cvWorker.notify_all();
        }
        for (std::thread &worker : pool)
            worker.join();

        if (!writeOk) {
            writer.Abort();
            if (!result->cancelled)
                SetError(error, writeError);
            return false;
        }
    }

    const uint32_t written = writer.WrittenCount();
    if (!writer.SetExpectedCount(written, error)) {
        writer.Abort();
        return false;
    }
    if (!writer.Close(error))
        return false;

    result->entriesWritten = written;
    result->report.Add("entries", written);
    return true;
}

}  // namespace Ps2
