#include "texcache.h"

#include <stdlib.h>
#include <string.h>

namespace TexCache {

namespace {

const char MAGIC[8] = {'S', 'A', '3', 'D', 'S', 'T', 'X', 'C'};
const uint32_t IMG_HEADER_BYTES = 8;
const uint32_t IMG_ENTRY_BYTES = 32;
const uint32_t MAX_IMG_ENTRIES = 1u << 20;

// CRC-32 tables for four bytes at a time, constant so that any thread may use them:
// - CRC_TABLES[n] advances a byte that n further bytes follow
// - an entry combines the constants of its set bits
#define CRC_BIT(value, bit, constant) (((value) >> (bit)) & 1 ? constant : 0u)
#define CRC_ENTRY(value, b0, b1, b2, b3, b4, b5, b6, b7)                                                              \
    (CRC_BIT(value, 0, b0) ^ CRC_BIT(value, 1, b1) ^ CRC_BIT(value, 2, b2) ^ CRC_BIT(value, 3, b3) ^                   \
     CRC_BIT(value, 4, b4) ^ CRC_BIT(value, 5, b5) ^ CRC_BIT(value, 6, b6) ^ CRC_BIT(value, 7, b7))
#define CRC_ENTRY_0(value)                                                                                             \
    CRC_ENTRY(value, 0x77073096u, 0xee0e612cu, 0x076dc419u, 0x0edb8832u, 0x1db71064u, 0x3b6e20c8u, 0x76dc4190u,        \
              0xedb88320u)
#define CRC_ENTRY_1(value)                                                                                             \
    CRC_ENTRY(value, 0x191b3141u, 0x32366282u, 0x646cc504u, 0xc8d98a08u, 0x4ac21251u, 0x958424a2u, 0xf0794f05u,        \
              0x3b83984bu)
#define CRC_ENTRY_2(value)                                                                                             \
    CRC_ENTRY(value, 0x01c26a37u, 0x0384d46eu, 0x0709a8dcu, 0x0e1351b8u, 0x1c26a370u, 0x384d46e0u, 0x709a8dc0u,        \
              0xe1351b80u)
#define CRC_ENTRY_3(value)                                                                                             \
    CRC_ENTRY(value, 0xb8bc6765u, 0xaa09c88bu, 0x8f629757u, 0xc5b428efu, 0x5019579fu, 0xa032af3eu, 0x9b14583du,        \
              0xed59b63bu)
#define CRC_4(entry, value) entry(value), entry((value) + 1), entry((value) + 2), entry((value) + 3)
#define CRC_16(entry, value)                                                                                           \
    CRC_4(entry, value), CRC_4(entry, (value) + 4), CRC_4(entry, (value) + 8), CRC_4(entry, (value) + 12)
#define CRC_64(entry, value)                                                                                           \
    CRC_16(entry, value), CRC_16(entry, (value) + 16), CRC_16(entry, (value) + 32), CRC_16(entry, (value) + 48)
#define CRC_256(entry) {CRC_64(entry, 0), CRC_64(entry, 64), CRC_64(entry, 128), CRC_64(entry, 192)}

const uint32_t CRC_TABLES[4][256] = {CRC_256(CRC_ENTRY_0), CRC_256(CRC_ENTRY_1), CRC_256(CRC_ENTRY_2),
                                     CRC_256(CRC_ENTRY_3)};

uint64_t SectorsFor(uint64_t bytes)
{
    return (bytes + SECTOR_BYTES - 1) / SECTOR_BYTES;
}

char Lower(char value)
{
    return value >= 'A' && value <= 'Z' ? (char)(value - 'A' + 'a') : value;
}

bool SameName(const char *left, const char *right, size_t bytes)
{
    for (size_t i = 0; i < bytes; i++) {
        if (Lower(left[i]) != Lower(right[i]))
            return false;
        if (!left[i])
            return true;
    }
    return true;
}

uint32_t TableCrc(const uint8_t *data, size_t bytes)
{
    return Crc32(0, data, bytes);
}

}  // namespace

Buffer::Buffer() : data_(NULL), size_(0), capacity_(0), failed_(false) {}

Buffer::~Buffer()
{
    free(data_);
}

bool Buffer::Reserve(size_t bytes)
{
    if (bytes <= capacity_)
        return true;
    size_t capacity = capacity_ ? capacity_ : 4096;
    while (capacity < bytes)
        capacity *= 2;
    uint8_t *data = (uint8_t *)realloc(data_, capacity);
    if (!data) {
        failed_ = true;
        return false;
    }
    data_ = data;
    capacity_ = capacity;
    return true;
}

uint8_t *Buffer::Grow(size_t bytes)
{
    if (!Reserve(size_ + bytes))
        return NULL;
    uint8_t *start = data_ + size_;
    size_ += bytes;
    return start;
}

bool Buffer::Append(const void *data, size_t bytes)
{
    uint8_t *target = Grow(bytes);
    if (!target)
        return false;
    memcpy(target, data, bytes);
    return true;
}

bool Buffer::AppendZeros(size_t bytes)
{
    uint8_t *target = Grow(bytes);
    if (!target)
        return false;
    memset(target, 0, bytes);
    return true;
}

void Buffer::Clear()
{
    size_ = 0;
}

void Buffer::Release()
{
    free(data_);
    data_ = NULL;
    size_ = capacity_ = 0;
}

uint32_t Crc32(uint32_t crc, const void *data, size_t bytes)
{
    const uint8_t *bytesIn = (const uint8_t *)data;
    // One pointer per table spares the ARM11 an index addition per lookup.
    const uint32_t *table0 = CRC_TABLES[0], *table1 = CRC_TABLES[1];
    const uint32_t *table2 = CRC_TABLES[2], *table3 = CRC_TABLES[3];
    crc = ~crc;
    for (; bytes && ((uintptr_t)bytesIn & 3); bytes--)
        crc = (crc >> 8) ^ table0[(crc ^ *bytesIn++) & 255];
    // The word is read in little-endian order, which every target uses.
    for (; bytes >= 4; bytes -= 4, bytesIn += 4) {
        uint32_t word;
        memcpy(&word, bytesIn, sizeof(word));
        crc ^= word;
        crc = table3[crc & 255] ^ table2[(crc >> 8) & 255] ^ table1[(crc >> 16) & 255] ^ table0[crc >> 24];
    }
    for (; bytes; bytes--)
        crc = (crc >> 8) ^ table0[(crc ^ *bytesIn++) & 255];
    return ~crc;
}

uint64_t Fnv1a64(uint64_t hash, const void *data, size_t bytes)
{
    const uint8_t *bytesIn = (const uint8_t *)data;
    for (size_t i = 0; i < bytes; i++) {
        hash ^= bytesIn[i];
        hash *= 0x100000001b3ull;
    }
    return hash;
}

uint16_t Read16(const uint8_t *data)
{
    return (uint16_t)(data[0] | (data[1] << 8));
}

uint32_t Read32(const uint8_t *data)
{
    return (uint32_t)data[0] | ((uint32_t)data[1] << 8) | ((uint32_t)data[2] << 16) | ((uint32_t)data[3] << 24);
}

uint64_t Read64(const uint8_t *data)
{
    return (uint64_t)Read32(data) | ((uint64_t)Read32(data + 4) << 32);
}

void Write16(uint8_t *data, uint16_t value)
{
    data[0] = (uint8_t)value;
    data[1] = (uint8_t)(value >> 8);
}

void Write32(uint8_t *data, uint32_t value)
{
    for (int i = 0; i < 4; i++)
        data[i] = (uint8_t)(value >> (8 * i));
}

void Write64(uint8_t *data, uint64_t value)
{
    Write32(data, (uint32_t)value);
    Write32(data + 4, (uint32_t)(value >> 32));
}

void WriteHeader(const PackHeader &header, uint8_t *output)
{
    memset(output, 0, HEADER_BYTES);
    memcpy(output, MAGIC, sizeof(MAGIC));
    Write16(output + 8, header.formatMajor);
    Write16(output + 10, header.formatMinor);
    Write16(output + 12, header.formatPatch);
    Write16(output + 14, (uint16_t)HEADER_BYTES);
    Write16(output + 16, header.conversionMajor);
    Write16(output + 18, header.conversionMinor);
    Write16(output + 20, header.conversionPatch);
    Write16(output + 22, header.generator);
    Write32(output + 24, SECTOR_BYTES);
    Write32(output + 28, header.sectionCount);
    Write32(output + 32, header.sectionTableSector);
    Write32(output + 36, header.slotCount);
    Write32(output + 40, header.slotTableSector);
    Write32(output + 44, header.dataSector);
    Write32(output + 48, SECTION_BYTES);
    Write32(output + 52, SLOT_BYTES);
    Write32(output + 56, header.flags);
    Write32(output + 60, header.encoders);
    Write32(output + 124, TableCrc(output, 124));
}

int ReadHeader(const uint8_t *data, size_t bytes, PackHeader *header)
{
    memset(header, 0, sizeof(*header));
    if (bytes < HEADER_BYTES)
        return ERR_TRUNCATED;
    if (memcmp(data, MAGIC, sizeof(MAGIC)) != 0)
        return ERR_MAGIC;
    if (Read32(data + 124) != TableCrc(data, 124))
        return ERR_CHECKSUM;
    header->formatMajor = Read16(data + 8);
    header->formatMinor = Read16(data + 10);
    header->formatPatch = Read16(data + 12);
    header->conversionMajor = Read16(data + 16);
    header->conversionMinor = Read16(data + 18);
    header->conversionPatch = Read16(data + 20);
    header->generator = Read16(data + 22);
    header->sectionCount = Read32(data + 28);
    header->sectionTableSector = Read32(data + 32);
    header->slotCount = Read32(data + 36);
    header->slotTableSector = Read32(data + 40);
    header->dataSector = Read32(data + 44);
    header->flags = Read32(data + 56);
    header->encoders = Read32(data + 60);
    if (header->formatMajor != FORMAT_MAJOR)
        return ERR_VERSION;
    if (Read16(data + 14) != HEADER_BYTES || Read32(data + 24) != SECTOR_BYTES || Read32(data + 48) != SECTION_BYTES ||
        Read32(data + 52) != SLOT_BYTES)
        return ERR_FORMAT;
    uint64_t slotStart = (uint64_t)header->sectionTableSector + SectorsFor((uint64_t)header->sectionCount * SECTION_BYTES);
    uint64_t dataStart = (uint64_t)header->slotTableSector + SectorsFor((uint64_t)header->slotCount * SLOT_BYTES);
    if (header->sectionTableSector < 1 || header->slotTableSector < slotStart || header->dataSector < dataStart)
        return ERR_RANGE;
    return OK;
}

void WriteSection(const PackSection &section, uint8_t *output)
{
    memset(output, 0, SECTION_BYTES);
    memcpy(output, section.path, sizeof(section.path));
    output[63] = '\0';
    Write32(output + 64, section.kind);
    Write32(output + 68, section.firstSlot);
    Write32(output + 72, section.slotCount);
    Write32(output + 76, section.sourceEntries);
    Write64(output + 80, section.sourceBytes);
    Write64(output + 88, section.sourceDirectoryHash);
    Write32(output + 124, TableCrc(output, 124));
}

int ReadSection(const uint8_t *data, PackSection *section)
{
    memset(section, 0, sizeof(*section));
    if (Read32(data + 124) != TableCrc(data, 124))
        return ERR_CHECKSUM;
    memcpy(section->path, data, sizeof(section->path));
    section->path[63] = '\0';
    section->kind = Read32(data + 64);
    section->firstSlot = Read32(data + 68);
    section->slotCount = Read32(data + 72);
    section->sourceEntries = Read32(data + 76);
    section->sourceBytes = Read64(data + 80);
    section->sourceDirectoryHash = Read64(data + 88);
    if (section->kind != SECTION_IMG && section->kind != SECTION_LOOSE)
        return ERR_FORMAT;
    return OK;
}

void WriteSlot(const PackSlot &slot, uint8_t *output)
{
    memset(output, 0, SLOT_BYTES);
    memcpy(output, slot.name, sizeof(slot.name));
    Write32(output + 24, slot.sourceSector);
    Write32(output + 28, slot.sourceSectors);
    Write64(output + 32, slot.sourceHash);
    Write32(output + 40, slot.nativeSector);
    Write32(output + 44, slot.nativeSectors);
    Write32(output + 48, slot.nativeBytes);
    Write32(output + 52, slot.nativeCrc);
    Write16(output + 56, slot.textureCount);
    output[58] = slot.state;
    output[59] = slot.status;
    Write32(output + 60, TableCrc(output, 60));
}

int ReadSlot(const uint8_t *data, PackSlot *slot)
{
    memset(slot, 0, sizeof(*slot));
    if (Read32(data + 60) != TableCrc(data, 60))
        return ERR_CHECKSUM;
    memcpy(slot->name, data, sizeof(slot->name));
    slot->sourceSector = Read32(data + 24);
    slot->sourceSectors = Read32(data + 28);
    slot->sourceHash = Read64(data + 32);
    slot->nativeSector = Read32(data + 40);
    slot->nativeSectors = Read32(data + 44);
    slot->nativeBytes = Read32(data + 48);
    slot->nativeCrc = Read32(data + 52);
    slot->textureCount = Read16(data + 56);
    slot->state = data[58];
    slot->status = data[59];
    if (slot->state > SLOT_UNSUPPORTED)
        return ERR_FORMAT;
    return OK;
}

int ReadImgCount(const uint8_t *data, size_t bytes, uint32_t *count)
{
    *count = 0;
    if (bytes < IMG_HEADER_BYTES)
        return ERR_TRUNCATED;
    if (memcmp(data, "VER2", 4) != 0)
        return ERR_MAGIC;
    uint32_t entries = Read32(data + 4);
    if (entries > MAX_IMG_ENTRIES)
        return ERR_RANGE;
    *count = entries;
    return OK;
}

uint32_t ImgDirectoryBytes(uint32_t count)
{
    return IMG_HEADER_BYTES + count * IMG_ENTRY_BYTES;
}

int ParseImgDirectory(const uint8_t *data, size_t bytes, ImgEntry *entries, uint32_t count)
{
    uint32_t stored;
    int status = ReadImgCount(data, bytes, &stored);
    if (status != OK)
        return status;
    if (stored != count)
        return ERR_RANGE;
    if (bytes < ImgDirectoryBytes(count))
        return ERR_TRUNCATED;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *entry = data + IMG_HEADER_BYTES + i * IMG_ENTRY_BYTES;
        uint16_t streaming = Read16(entry + 4);
        uint16_t archive = Read16(entry + 6);
        entries[i].sector = Read32(entry);
        entries[i].sectors = archive ? archive : streaming;
        memcpy(entries[i].name, entry + 8, 24);
        entries[i].name[24] = '\0';
    }
    return OK;
}

bool IsTxdName(const char *name)
{
    const char *dot = strchr(name, '.');
    return dot && Lower(dot[1]) == 't' && Lower(dot[2]) == 'x' && Lower(dot[3]) == 'd';
}

bool SlotMatches(const PackSlot &slot, const char *name, uint32_t sector, uint32_t sectors)
{
    return slot.sourceSector == sector && slot.sourceSectors == sectors && SameName(slot.name, name, sizeof(slot.name));
}

bool SlotUsable(const PackSlot &slot)
{
    return slot.state == SLOT_CONVERTED && slot.nativeSector != 0 && slot.nativeBytes >= 28 &&
           slot.nativeSectors == SectorsFor(slot.nativeBytes);
}

bool SlotInFile(const PackSlot &slot, uint64_t fileBytes)
{
    return ((uint64_t)slot.nativeSector + slot.nativeSectors) * SECTOR_BYTES <= fileBytes;
}

const char *SlotProblem(const PackSlot *slot, uint64_t fileBytes)
{
    if (!slot)
        return "missing or stale entry";
    if (!SlotUsable(*slot))
        return "unusable entry";
    return SlotInFile(*slot, fileBytes) ? NULL : "past the end of the data";
}

int FindSlot(const PackSlot *slots, uint32_t count, uint32_t sector)
{
    uint32_t low = 0, high = count;
    while (low < high) {
        uint32_t middle = low + (high - low) / 2;
        if (slots[middle].sourceSector < sector)
            low = middle + 1;
        else
            high = middle;
    }
    return low < count && slots[low].sourceSector == sector ? (int)low : -1;
}

const PackSlot *MatchSlot(const PackSlot *slots, uint32_t count, const char *name, uint32_t sector, uint32_t sectors)
{
    for (int i = FindSlot(slots, count, sector); i >= 0 && (uint32_t)i < count && slots[i].sourceSector == sector; i++)
        if (SlotMatches(slots[i], name, sector, sectors))
            return &slots[i];
    return NULL;
}

void NormalizePath(const char *path, char *output, size_t bytes)
{
    size_t length = 0;
    while (path[0] == '.' && (path[1] == '/' || path[1] == '\\'))
        path += 2;
    for (; *path && length + 1 < bytes; path++)
        output[length++] = *path == '\\' ? '/' : Lower(*path);
    output[length] = '\0';
}

// Locked by CClothesBuilder, CCustomCarPlateMgr, CCarFXRenderer, CCustomRoadsignMgr
bool IsExcludedSource(const char *normalizedPath)
{
    static const char *const excluded[] = {"models/player.img", "models/generic/vehicle.txd", "models/particle.txd"};
    for (size_t i = 0; i < sizeof(excluded) / sizeof(excluded[0]); i++)
        if (!strcmp(normalizedPath, excluded[i]))
            return true;
    return false;
}

// Radar map tiles (radar00..143) are 2D HUD textures without mipmaps.
bool IsRadarTextureName(const char *name)
{
    if (!name)
        return false;
    static const char prefix[5] = {'r', 'a', 'd', 'a', 'r'};
    for (int i = 0; i < 5; i++)
        if (Lower(name[i]) != prefix[i])
            return false;
    return true;
}

// Loose textures under models/grass/ are 3D and retain mipmaps.
bool LooseUsesMipmaps(const char *normalizedPath)
{
    return normalizedPath && strncmp(normalizedPath, "models/grass/", 13) == 0;
}

// Retain cached mipmaps while clamping 2D tiles and single-level alpha textures.
unsigned CachedMipLevels(unsigned levels, unsigned sourceLevels, const char *name, bool fromImg, bool fromMipLoose,
                         bool storedAlpha)
{
    if (levels <= 1)
        return 1;
    if (fromImg) {
        if (IsRadarTextureName(name) || (storedAlpha && sourceLevels <= 1))
            return 1;
        return levels;
    }
    if (fromMipLoose)
        return levels;
    return sourceLevels > 1 ? levels : 1;
}

}  // namespace TexCache
