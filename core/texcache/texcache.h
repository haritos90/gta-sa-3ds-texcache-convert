#ifndef GTASA_3DS_TEXCACHE_H
#define GTASA_3DS_TEXCACHE_H

// Native texture cache: layout and shared conversion.
// - Portable C++98; the host tool and console share it.

#include <stddef.h>
#include <stdint.h>

namespace TexCache {

const uint32_t SECTOR_BYTES = 2048;
// Format 2.0.0 stores rows bottom-first and 2.1.0 records per-entry encoders.
const uint16_t FORMAT_MAJOR = 2;
const uint16_t FORMAT_MINOR = 1;
const uint16_t FORMAT_PATCH = 0;
const uint16_t CONVERSION_MAJOR = 2;
const uint16_t CONVERSION_MINOR = 0;
const uint16_t CONVERSION_PATCH = 0;

const uint32_t HEADER_BYTES = 128;
const uint32_t SECTION_BYTES = 128;
const uint32_t SLOT_BYTES = 64;
const uint32_t NATIVE_HEADER_BYTES = 108;
const uint32_t NATIVE_PLATFORM = 0x5344334e;  // "N3DS"
const uint32_t RW_LIBRARY_STAMP = 0x1803ffff;  // RenderWare 3.6.0.3

const uint32_t RW_STRUCT = 0x01;
const uint32_t RW_EXTENSION = 0x03;
const uint32_t RW_TEXTURENATIVE = 0x15;
const uint32_t RW_TEXDICTIONARY = 0x16;

const uint8_t GPU_FORMAT_ETC1 = 0x0c;
const uint8_t GPU_FORMAT_ETC1A4 = 0x0d;

const unsigned MIN_SIZE = 8;
const unsigned MAX_SIZE = 1024;
const unsigned MAX_LEVELS = 11;
const unsigned MAX_SOURCE_LEVELS = 16;

enum Status {
    OK = 0,
    ERR_TRUNCATED,
    ERR_CHUNK,
    ERR_PLATFORM,
    ERR_FORMAT,
    ERR_DIMENSIONS,
    ERR_LEVEL,
    ERR_PALETTE,
    ERR_MEMORY,
    ERR_MAGIC,
    ERR_VERSION,
    ERR_CHECKSUM,
    ERR_RANGE,
    ERR_CANCELLED,
    ERR_INCOMPLETE,
    ERR_NO_SPACE,
};

const char *StatusText(int status);

enum SectionKind {
    SECTION_IMG = 1,
    SECTION_LOOSE = 2,
};

enum SlotState {
    SLOT_EMPTY = 0,
    SLOT_CONVERTED = 1,
    SLOT_UNSUPPORTED = 2,
};

enum NativeFlags {
    NATIVE_DECLARED_ALPHA = 1,
    NATIVE_STORED_ALPHA = 2,
    NATIVE_GENERATED_LEVELS = 4,
    NATIVE_UPSCALED = 8,
};

enum HeaderFlags {
    HEADER_CANONICAL = 1,
};

enum Generator {
    GENERATOR_HOST = 1,
    GENERATOR_CONSOLE = 2,
};

struct PackHeader {
    uint16_t formatMajor, formatMinor, formatPatch;
    uint16_t conversionMajor, conversionMinor, conversionPatch;
    uint16_t generator;
    uint32_t sectionCount;
    uint32_t sectionTableSector;
    uint32_t slotCount;
    uint32_t slotTableSector;
    uint32_t dataSector;
    uint32_t flags;
    // Bitmask of encoder settings present in cached entries:
    // - 0 in format 2.0.x: medium entries only
    uint32_t encoders;
};

struct PackSection {
    char path[64];
    uint32_t kind;
    uint32_t firstSlot;
    uint32_t slotCount;
    uint32_t sourceEntries;
    uint64_t sourceBytes;
    uint64_t sourceDirectoryHash;
};

struct PackSlot {
    char name[24];
    uint32_t sourceSector;
    uint32_t sourceSectors;
    uint64_t sourceHash;
    uint32_t nativeSector;
    uint32_t nativeSectors;
    uint32_t nativeBytes;
    uint32_t nativeCrc;
    uint16_t textureCount;
    uint8_t state;
    // Holds Status when unsupported or Encoder index when converted.
    uint8_t status;
};

struct NativeHeader {
    uint32_t filterAddressing;
    char name[32];
    char mask[32];
    uint32_t rasterFormat;
    uint16_t width, height;
    uint16_t sourceWidth, sourceHeight;
    uint8_t gpuFormat;
    uint8_t levels;
    uint8_t sourceLevels;
    uint8_t flags;
    uint8_t keptLevels;
    uint8_t sourcePlatform;
    uint32_t sourceD3DFormat;
    uint32_t payloadBytes;
};

struct ImgEntry {
    char name[25];
    uint32_t sector;
    uint32_t sectors;
};

// Source pixel formats after parsing
enum PixelFormat {
    PIXEL_UNKNOWN = 0,
    PIXEL_DXT1,
    PIXEL_DXT2,
    PIXEL_DXT3,
    PIXEL_DXT4,
    PIXEL_DXT5,
    PIXEL_8888,
    PIXEL_888,
    PIXEL_565,
    PIXEL_1555,
    PIXEL_555,
    PIXEL_4444,
    PIXEL_LUM8,
    PIXEL_PAL8,
    PIXEL_PAL4,
    PIXEL_COUNT,
};

const char *PixelFormatName(int format);

struct SourceTexture {
    uint32_t platform;
    uint32_t filterAddressing;
    char name[32];
    char mask[32];
    uint32_t rasterFormat;
    uint32_t d3dFormat;
    unsigned width, height;
    unsigned depth;
    unsigned levels;
    unsigned flags;
    int pixelFormat;
    bool declaredAlpha;
    const uint8_t *palette;
    unsigned paletteEntries;
    const uint8_t *levelData[MAX_SOURCE_LEVELS];
    uint32_t levelBytes[MAX_SOURCE_LEVELS];
};

struct ConvertStats {
    unsigned textures;
    unsigned etc1;
    unsigned etc1a4;
    unsigned keptLevels;
    unsigned generatedLevels;
    unsigned upscaled;
    unsigned sourceFormats[PIXEL_COUNT];
    uint64_t payloadBytes;
    // Total texels encoded across all mipmap levels.
    uint64_t pixels;
};

// Growable byte buffer without exceptions
class Buffer {
public:
    Buffer();
    ~Buffer();
    bool Reserve(size_t bytes);
    bool Append(const void *data, size_t bytes);
    bool AppendZeros(size_t bytes);
    uint8_t *Grow(size_t bytes);
    void Clear();
    void Release();
    uint8_t *Data() { return data_; }
    const uint8_t *Data() const { return data_; }
    size_t Size() const { return size_; }
    bool Failed() const { return failed_; }

private:
    Buffer(const Buffer &);
    Buffer &operator=(const Buffer &);
    uint8_t *data_;
    size_t size_;
    size_t capacity_;
    bool failed_;
};

// Call once before converting on any thread
void Initialise();

uint32_t Crc32(uint32_t crc, const void *data, size_t bytes);
const uint64_t FNV_OFFSET = 0xcbf29ce484222325ull;
uint64_t Fnv1a64(uint64_t hash, const void *data, size_t bytes);

uint16_t Read16(const uint8_t *data);
uint32_t Read32(const uint8_t *data);
uint64_t Read64(const uint8_t *data);
void Write16(uint8_t *data, uint16_t value);
void Write32(uint8_t *data, uint32_t value);
void Write64(uint8_t *data, uint64_t value);

// citro3d mip chain arithmetic
unsigned MaxLevel(unsigned width, unsigned height);
uint32_t LevelOffset(uint32_t level0Bytes, unsigned level);
uint32_t ChainBytes(uint32_t level0Bytes, unsigned levels);
uint32_t Level0Bytes(uint8_t gpuFormat, unsigned width, unsigned height);

// Source parsing and decoding
int ParseTexture(const uint8_t *data, size_t bytes, SourceTexture *texture);
uint32_t SourceLevelBytes(const SourceTexture &texture, unsigned level);
int DecodeLevel(const SourceTexture &texture, unsigned level, uint8_t *rgba);

// Mip generation: halves a level with a 2x2 box
void Downsample(const uint8_t *source, unsigned width, unsigned height, bool alpha, uint8_t *destination);

// Native levels store the bottom row first
void FlipRows(uint8_t *rgba, unsigned width, unsigned height);

// ETC1 block encoder presets shared by host and console:
// - medium: rg_etc1 medium quality (default)
// - low: rg_etc1 low quality
// - fast: PackEtc1Fast with configurable refinement threshold
enum Encoder {
    ENCODER_MEDIUM = 0,
    ENCODER_LOW = 1,
    ENCODER_FAST_WORST = 2,
    ENCODER_FAST_NONE = 3,
    ENCODER_FAST_ALL = 4,
    ENCODER_COUNT
};
const char *EncoderName(int encoder);

// Asked between blocks of pixels, since one dictionary can take a minute:
// - may wait before it returns; false cancels the conversion
typedef bool (*ConvertProceed)();

// PICA200 tiled ETC1 or ETC1A4, memory row order
// - false: cancelled, the output is not complete
uint32_t EncodedBytes(bool alpha, unsigned width, unsigned height);
bool EncodeEtc(const uint8_t *rgba, unsigned width, unsigned height, bool alpha, uint8_t *output,
               int encoder = ENCODER_MEDIUM, ConvertProceed proceed = NULL);
void DecodeEtc(const uint8_t *data, unsigned width, unsigned height, bool alpha, uint8_t *rgba);

// Decoded texture mipmap chain prepared for ETC1 block encoding:
// - chain: malloc'd RGBA, rows bottom first
// - header: as stored, payload size included
struct PreparedTexture {
    NativeHeader header;
    uint8_t *chain;
    size_t chainPixels;
    size_t levelOffsets[MAX_LEVELS];
};
int PrepareTexture(const SourceTexture &texture, PreparedTexture *prepared);
bool EncodePrepared(const PreparedTexture &prepared, uint8_t *payload, int encoder, ConvertProceed proceed = NULL);
void FreePrepared(PreparedTexture *prepared);

// One native texture: header plus payload
int ConvertTexture(const SourceTexture &texture, Buffer *output, ConvertStats *stats, int encoder = ENCODER_MEDIUM,
                   ConvertProceed proceed = NULL);

// A whole TXD chunk stream into a native one
int ConvertDictionary(const uint8_t *data, size_t bytes, Buffer *output, unsigned *textures, ConvertStats *stats,
                      int encoder = ENCODER_MEDIUM, ConvertProceed proceed = NULL);

// Chunks and texture heads of a native dictionary
// - finds the blank rest that a stopped copy leaves
// - pixels are not read
int CheckDictionary(const uint8_t *data, size_t bytes);

// Native texture header
void WriteNativeHeader(const NativeHeader &header, uint8_t *output);
int ReadNativeHeader(const uint8_t *data, size_t bytes, NativeHeader *header);

// Pack tables
void WriteHeader(const PackHeader &header, uint8_t *output);
int ReadHeader(const uint8_t *data, size_t bytes, PackHeader *header);
void WriteSection(const PackSection &section, uint8_t *output);
int ReadSection(const uint8_t *data, PackSection *section);
void WriteSlot(const PackSlot &slot, uint8_t *output);
int ReadSlot(const uint8_t *data, PackSlot *slot);

// IMG VER2 directories
int ReadImgCount(const uint8_t *data, size_t bytes, uint32_t *count);
int ParseImgDirectory(const uint8_t *data, size_t bytes, ImgEntry *entries, uint32_t count);
uint32_t ImgDirectoryBytes(uint32_t count);
bool IsTxdName(const char *name);

// Cheap identity check against a live directory entry
bool SlotMatches(const PackSlot &slot, const char *name, uint32_t sector, uint32_t sectors);
bool SlotUsable(const PackSlot &slot);
// The whole entry lies inside a file of this size
bool SlotInFile(const PackSlot &slot, uint64_t fileBytes);

// First slot at a source sector, or -1
int FindSlot(const PackSlot *slots, uint32_t count, uint32_t sector);
// The slot of a live directory entry, or NULL
const PackSlot *MatchSlot(const PackSlot *slots, uint32_t count, const char *name, uint32_t sector, uint32_t sectors);
// Why the source is read instead of a slot's entry, or NULL
const char *SlotProblem(const PackSlot *slot, uint64_t fileBytes);

void NormalizePath(const char *path, char *output, size_t bytes);

// Sources the game locks for CPU reads
bool IsExcludedSource(const char *normalizedPath);

// Determine mipmap retention policy for cached IMG and loose textures.
bool IsRadarTextureName(const char *name);
bool LooseUsesMipmaps(const char *normalizedPath);
unsigned CachedMipLevels(unsigned levels, unsigned sourceLevels, const char *name, bool fromImg, bool fromMipLoose,
                         bool storedAlpha);

}  // namespace TexCache

#endif
