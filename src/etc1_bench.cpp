// Benchmark comparing ETC1 encoders on sampled texture dictionaries
// - level 0 of each texture in sampled dictionaries
// - fast encoder against rg_etc1 low and medium, one thread
// - speed, PSNR per channel, worst block; optional PNG crops

#include "etc1_fast.h"
#include "rg_etc1.h"
#include "texcache.h"
#include "texcache_host.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <chrono>
#include <string>
#include <vector>

namespace {

const uint32_t CHUNK_HEADER_BYTES = 12;

struct Texture {
    std::string name;
    unsigned width, height;
    size_t firstBlock;
};

struct Sample {
    std::vector<Texture> textures;
    // 16 RGBA words per block, row by row
    std::vector<uint32_t> blocks;
    // Only these textures, first of each name
    std::vector<std::string> only;
    // Print the textures, encode nothing
    bool list = false;
    // Blocks kept per dictionary, 0 for all
    size_t perDictionary = 0;
};

bool Wanted(Sample *sample, const char *name, const char *dictionary, const TexCache::SourceTexture &texture)
{
    if (sample->list) {
        printf("%s %s %ux%u %s%s\n", dictionary, name, texture.width, texture.height,
               TexCache::PixelFormatName(texture.pixelFormat), texture.declaredAlpha ? " alpha" : "");
        return false;
    }
    if (sample->only.empty())
        return true;
    for (size_t i = 0; i < sample->only.size(); i++) {
        if (sample->only[i] == name) {
            sample->only[i].clear();
            return true;
        }
    }
    return false;
}

struct Encoder {
    const char *name;
    // -1 fast, else rg_etc1 quality
    int quality;
    unsigned refineAbove;
    bool grey;
};

const Encoder ENCODERS[] = {
    {"fast none", -1, TexCache::ETC1_FAST_REFINE_NONE, true},
    {"fast worst", -1, TexCache::ETC1_FAST_REFINE_WORST, true},
    {"fast all", -1, TexCache::ETC1_FAST_REFINE_ALL, true},
    {"fast worst near", -1, TexCache::ETC1_FAST_REFINE_WORST, false},
    {"rg_etc1 low", rg_etc1::cLowQuality, 0, false},
    {"rg_etc1 medium", rg_etc1::cMediumQuality, 0, false},
};
const int ENCODER_COUNT = 6;
// Crops: source, fast worst, low, medium
const int CROP_PANELS[4] = {-1, 1, 4, 5};
const int CROP_PANEL_COUNT = 4;

bool ReadChunk(const uint8_t *data, size_t end, size_t offset, uint32_t *type, uint32_t *length)
{
    if (offset > end || end - offset < CHUNK_HEADER_BYTES)
        return false;
    *type = TexCache::Read32(data + offset);
    *length = TexCache::Read32(data + offset + 4);
    return *length <= end - offset - CHUNK_HEADER_BYTES;
}

// Level 0 of each texture as 4x4 blocks
void AddDictionary(const uint8_t *data, size_t bytes, const char *dictionary, Sample *sample)
{
    uint32_t type, length;
    if (!ReadChunk(data, bytes, 0, &type, &length) || type != TexCache::RW_TEXDICTIONARY)
        return;
    size_t end = CHUNK_HEADER_BYTES + length;
    size_t offset = CHUNK_HEADER_BYTES;
    while (ReadChunk(data, end, offset, &type, &length)) {
        size_t next = offset + CHUNK_HEADER_BYTES + length;
        uint32_t structType, structLength;
        if (type == TexCache::RW_TEXTURENATIVE &&
            ReadChunk(data, next, offset + CHUNK_HEADER_BYTES, &structType, &structLength) &&
            structType == TexCache::RW_STRUCT) {
            TexCache::SourceTexture texture;
            const uint8_t *body = data + offset + 2 * CHUNK_HEADER_BYTES;
            if (TexCache::ParseTexture(body, structLength, &texture) == TexCache::OK && texture.width >= 4 &&
                texture.height >= 4 && !(texture.width & 3) && !(texture.height & 3) &&
                Wanted(sample, texture.name, dictionary, texture)) {
                std::vector<uint8_t> rgba((size_t)texture.width * texture.height * 4);
                if (TexCache::DecodeLevel(texture, 0, rgba.data()) == TexCache::OK) {
                    Texture entry;
                    entry.name = texture.name;
                    entry.width = texture.width;
                    entry.height = texture.height;
                    entry.firstBlock = sample->blocks.size() / 16;
                    for (unsigned by = 0; by < texture.height; by += 4)
                        for (unsigned bx = 0; bx < texture.width; bx += 4)
                            for (unsigned y = 0; y < 4; y++)
                                for (unsigned x = 0; x < 4; x++) {
                                    uint32_t word;
                                    memcpy(&word, &rgba[((by + y) * texture.width + bx + x) * 4], 4);
                                    sample->blocks.push_back(word);
                                }
                    sample->textures.push_back(entry);
                }
            }
        }
        offset = next;
    }
}

bool LoadSample(const char *imgPath, unsigned stride, Sample *sample)
{
#ifdef _WIN32
    HANDLE file = CreateFileA(imgPath, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return false;
    LARGE_INTEGER info;
    if (!GetFileSizeEx(file, &info) || info.QuadPart <= 0 || (uint64_t)info.QuadPart > (uint64_t)~(size_t)0) {
        CloseHandle(file);
        return false;
    }
    size_t bytes = (size_t)info.QuadPart;
    HANDLE mapping = CreateFileMappingA(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (!mapping) {
        CloseHandle(file);
        return false;
    }
    void *mapped = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0);
    if (!mapped) {
        CloseHandle(mapping);
        CloseHandle(file);
        return false;
    }
    const uint8_t *data = (const uint8_t *)mapped;
#else
    int file = open(imgPath, O_RDONLY);
    if (file < 0)
        return false;
    struct stat info;
    if (fstat(file, &info) != 0) {
        close(file);
        return false;
    }
    size_t bytes = (size_t)info.st_size;
    void *mapped = mmap(NULL, bytes, PROT_READ, MAP_PRIVATE, file, 0);
    close(file);
    if (mapped == MAP_FAILED)
        return false;
    const uint8_t *data = (const uint8_t *)mapped;
#endif
    uint32_t count = 0;
    bool ok = TexCache::ReadImgCount(data, bytes, &count) == TexCache::OK;
    std::vector<TexCache::ImgEntry> entries(count);
    ok = ok && TexCache::ParseImgDirectory(data, bytes, entries.data(), count) == TexCache::OK;
    unsigned dictionaries = 0;
    for (uint32_t i = 0; ok && i < count; i++) {
        if (!TexCache::IsTxdName(entries[i].name))
            continue;
        if (dictionaries++ % stride)
            continue;
        uint64_t start = (uint64_t)entries[i].sector * TexCache::SECTOR_BYTES;
        uint64_t length = (uint64_t)entries[i].sectors * TexCache::SECTOR_BYTES;
        size_t first = sample->blocks.size() / 16;
        if (start + length <= bytes)
            AddDictionary(data + start, (size_t)length, entries[i].name, sample);
        // The console sample: a quota per dictionary
        if (sample->perDictionary && sample->blocks.size() / 16 > first + sample->perDictionary) {
            size_t kept = first + sample->perDictionary;
            sample->blocks.resize(kept * 16);
            while (!sample->textures.empty() && sample->textures.back().firstBlock >= kept)
                sample->textures.pop_back();
        }
    }
#ifdef _WIN32
    UnmapViewOfFile(mapped);
    CloseHandle(mapping);
    CloseHandle(file);
#else
    munmap(mapped, bytes);
#endif
    return ok;
}

void Encode(const Encoder &encoder, const uint32_t *pixels, uint8_t *block)
{
    if (encoder.quality < 0) {
        TexCache::PackEtc1Fast(block, pixels, encoder.refineAbove, encoder.grey);
        return;
    }
    rg_etc1::etc1_pack_params params;
    params.clear();
    params.m_quality = (rg_etc1::etc1_quality)encoder.quality;
    params.m_dithering = false;
    rg_etc1::pack_etc1_block(block, pixels, params);
}

struct Errors {
    double channel[3];
    uint32_t worstBlock;
    size_t worstIndex;
    // Every block's squared error
    std::vector<uint32_t> blockErrors;
};

// RMS per sample of the worst share of blocks
double WorstRms(const Errors &errors, double share)
{
    std::vector<uint32_t> sorted(errors.blockErrors);
    std::sort(sorted.begin(), sorted.end());
    size_t count = (size_t)(sorted.size() * share);
    count = count ? count : 1;
    double sum = 0;
    for (size_t i = sorted.size() - count; i < sorted.size(); i++)
        sum += sorted[i];
    return sqrt(sum / count / 48.0);
}

Errors Measure(const Sample &sample, const std::vector<uint8_t> &packed)
{
    Errors errors;
    errors.channel[0] = errors.channel[1] = errors.channel[2] = 0;
    errors.worstBlock = 0;
    errors.worstIndex = 0;
    errors.blockErrors.reserve(sample.blocks.size() / 16);
    size_t blocks = sample.blocks.size() / 16;
    for (size_t i = 0; i < blocks; i++) {
        uint32_t decoded[16];
        rg_etc1::unpack_etc1_block(&packed[i * 8], decoded, false);
        const uint8_t *source = (const uint8_t *)&sample.blocks[i * 16];
        const uint8_t *result = (const uint8_t *)decoded;
        uint32_t blockError = 0;
        for (int p = 0; p < 16; p++) {
            for (int c = 0; c < 3; c++) {
                int d = source[p * 4 + c] - result[p * 4 + c];
                errors.channel[c] += d * d;
                blockError += (uint32_t)(d * d);
            }
        }
        errors.blockErrors.push_back(blockError);
        if (blockError > errors.worstBlock) {
            errors.worstBlock = blockError;
            errors.worstIndex = i;
        }
    }
    return errors;
}

double Psnr(double squared, double samples)
{
    return squared > 0 ? 10.0 * log10(255.0 * 255.0 * samples / squared) : 99.0;
}

const Texture &TextureOf(const Sample &sample, size_t block)
{
    size_t low = 0, high = sample.textures.size();
    while (high - low > 1) {
        size_t middle = (low + high) / 2;
        if (sample.textures[middle].firstBlock <= block)
            low = middle;
        else
            high = middle;
    }
    return sample.textures[low];
}

// One pixel of a panel: source or decoded
// - drawn over grey by the source alpha
void CropPixel(const Sample &sample, const std::vector<std::vector<uint8_t> > &packed, const Texture &texture,
               int panel, unsigned x, unsigned y, uint8_t *target)
{
    size_t block = texture.firstBlock + (y / 4) * (texture.width / 4) + x / 4;
    unsigned p = (y & 3) * 4 + (x & 3);
    uint32_t pixels[16];
    if (CROP_PANELS[panel] < 0)
        memcpy(pixels, &sample.blocks[block * 16], sizeof(pixels));
    else
        rg_etc1::unpack_etc1_block(&packed[CROP_PANELS[panel]][block * 8], pixels, false);
    const uint8_t *colour = (const uint8_t *)&pixels[p];
    unsigned alpha = ((const uint8_t *)&sample.blocks[block * 16 + p])[3];
    for (int c = 0; c < 3; c++)
        target[c] = (uint8_t)((colour[c] * alpha + 128 * (255 - alpha) + 127) / 255);
    target[3] = 255;
}

// The panels side by side over a window, scaled up
bool WriteWindow(const Sample &sample, const std::vector<std::vector<uint8_t> > &packed, const Texture &texture,
                 unsigned x0, unsigned y0, unsigned w, unsigned h, unsigned scale, const std::string &path)
{
    const unsigned gap = 4;
    unsigned outW = (w * CROP_PANEL_COUNT + gap * (CROP_PANEL_COUNT - 1)) * scale, outH = h * scale;
    std::vector<uint8_t> out((size_t)outW * outH * 4, 0);
    for (int panel = 0; panel < CROP_PANEL_COUNT; panel++)
        for (unsigned y = 0; y < h; y++)
            for (unsigned x = 0; x < w; x++) {
                uint8_t rgba[4];
                CropPixel(sample, packed, texture, panel, x0 + x, y0 + y, rgba);
                for (unsigned sy = 0; sy < scale; sy++)
                    for (unsigned sx = 0; sx < scale; sx++) {
                        size_t ox = (panel * (w + gap) + x) * scale + sx, oy = y * scale + sy;
                        memcpy(&out[(oy * outW + ox) * 4], rgba, 4);
                    }
            }
    return TexCacheHost::WritePng(path, out.data(), outW, outH);
}

// Squared RGB error of one decoded block
uint32_t BlockError(const uint32_t *source, const uint8_t *block)
{
    uint32_t decoded[16];
    rg_etc1::unpack_etc1_block(block, decoded, false);
    uint32_t error = 0;
    for (int p = 0; p < 16; p++)
        for (int c = 0; c < 3; c++) {
            int d = ((const uint8_t *)&source[p])[c] - ((const uint8_t *)&decoded[p])[c];
            error += (uint32_t)(d * d);
        }
    return error;
}

// A 48-pixel window around a block
void ZoomWindow(const Texture &texture, size_t block, unsigned *x0, unsigned *y0, unsigned *w, unsigned *h)
{
    const unsigned zoom = 48;
    unsigned bx = (unsigned)(block % (texture.width / 4)) * 4, by = (unsigned)(block / (texture.width / 4)) * 4;
    *w = std::min(zoom, texture.width);
    *h = std::min(zoom, texture.height);
    *x0 = std::min(bx > *w / 2 ? bx - *w / 2 : 0, texture.width - *w);
    *y0 = std::min(by > *h / 2 ? by - *h / 2 : 0, texture.height - *h);
}

// Per texture: the whole at 2x, two zooms at 6x
// - zoom: on the worst fast block
// - diff: where fast loses most to medium
// - panels: source, fast worst, rg_etc1 low, medium
void WriteCrops(const Sample &sample, const std::vector<std::vector<uint8_t> > &packed, const char *directory,
                const std::vector<std::string> &names)
{
    for (size_t n = 0; n < names.size(); n++) {
        for (size_t t = 0; t < sample.textures.size(); t++) {
            const Texture &texture = sample.textures[t];
            if (texture.name != names[n])
                continue;
            unsigned w = texture.width, h = texture.height;
            size_t worst = 0, loss = 0;
            uint32_t worstError = 0;
            int largestLoss = 0;
            for (size_t b = 0; b < (size_t)(w / 4) * (h / 4); b++) {
                size_t block = texture.firstBlock + b;
                uint32_t fast = BlockError(&sample.blocks[block * 16], &packed[CROP_PANELS[1]][block * 8]);
                uint32_t medium = BlockError(&sample.blocks[block * 16], &packed[CROP_PANELS[3]][block * 8]);
                if (fast > worstError) {
                    worstError = fast;
                    worst = b;
                }
                if ((int)fast - (int)medium > largestLoss) {
                    largestLoss = (int)fast - (int)medium;
                    loss = b;
                }
            }
            unsigned x0, y0, zw, zh, dx0, dy0, dw, dh;
            ZoomWindow(texture, worst, &x0, &y0, &zw, &zh);
            ZoomWindow(texture, loss, &dx0, &dy0, &dw, &dh);
            std::string base = std::string(directory) + "/" + texture.name;
            if (WriteWindow(sample, packed, texture, 0, 0, w, h, 2, base + ".png") &&
                WriteWindow(sample, packed, texture, x0, y0, zw, zh, 6, base + "-zoom.png") &&
                WriteWindow(sample, packed, texture, dx0, dy0, dw, dh, 6, base + "-diff.png"))
                printf("crop %s %ux%u, zoom at (%u,%u) worst RMS %.1f, diff at (%u,%u) loss %d\n", base.c_str(), w,
                       h, x0, y0, sqrt(worstError / 48.0), dx0, dy0, largestLoss);
            break;
        }
    }
}

int Usage()
{
    fprintf(stderr,
            "usage: etc1-bench [--stride N] [--per-dictionary N] [--blocks N] [--repeat N] [--only E] [--list]\n"
            "                  [--crops DIR NAME...] IMG\n"
            "  level 0 of every texture of each N-th dictionary (default 64)\n"
            "  --per-dictionary N  the first N blocks of each dictionary\n"
            "  --blocks N  the first N blocks only\n"
            "  console sample: --stride 32 --per-dictionary 768 --blocks 65536\n"
            "  --repeat N  time each encoder N times, keep the fastest\n"
            "  --only E    one encoder: 0 fast none, 1 fast worst, 2 fast all,\n"
            "              3 fast worst with nearest rounding,\n"
            "              4 rg_etc1 low, 5 rg_etc1 medium\n"
            "  --list      print the sampled textures, encode nothing\n"
            "  --crops     these textures only: source, fast worst, low, medium,\n"
            "              whole at 2x; zooms at 6x on the worst fast block\n"
            "              and where fast loses most to medium\n");
    return 2;
}

}  // namespace

int main(int argc, char **argv)
{
    unsigned stride = 64;
    unsigned repeats = 1;
    size_t limit = 0, perDictionary = 0;
    bool list = false;
    int only = -1;
    const char *imgPath = NULL;
    const char *cropDirectory = NULL;
    std::vector<std::string> cropNames;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--stride") && i + 1 < argc) {
            stride = (unsigned)strtoul(argv[++i], NULL, 10);
        } else if (!strcmp(argv[i], "--repeat") && i + 1 < argc) {
            repeats = (unsigned)strtoul(argv[++i], NULL, 10);
        } else if (!strcmp(argv[i], "--only") && i + 1 < argc) {
            only = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--per-dictionary") && i + 1 < argc) {
            perDictionary = (size_t)strtoul(argv[++i], NULL, 10);
        } else if (!strcmp(argv[i], "--blocks") && i + 1 < argc) {
            limit = (size_t)strtoul(argv[++i], NULL, 10);
        } else if (!strcmp(argv[i], "--list")) {
            list = true;
        } else if (!strcmp(argv[i], "--crops") && i + 1 < argc) {
            cropDirectory = argv[++i];
            while (i + 1 < argc && strncmp(argv[i + 1], "--", 2) && i + 2 < argc)
                cropNames.push_back(argv[++i]);
        } else if (!imgPath) {
            imgPath = argv[i];
        } else {
            return Usage();
        }
    }
    if (!imgPath || !stride || !repeats || only >= ENCODER_COUNT)
        return Usage();
    TexCache::Initialise();
    Sample sample;
    sample.list = list;
    sample.perDictionary = perDictionary;
    // Crops: the named textures from every dictionary
    sample.only = cropNames;
    if (!cropNames.empty())
        stride = 1;
    if (!LoadSample(imgPath, stride, &sample)) {
        fprintf(stderr, "etc1-bench: cannot read %s\n", imgPath);
        return 1;
    }
    if (list)
        return 0;
    // The console sample: the first blocks only
    if (limit && sample.blocks.size() / 16 > limit) {
        sample.blocks.resize(limit * 16);
        while (!sample.textures.empty() && sample.textures.back().firstBlock >= limit)
            sample.textures.pop_back();
    }
    size_t blocks = sample.blocks.size() / 16;
    double pixels = (double)blocks * 16;
    printf("sample: %s, every %u-th dictionary, %zu textures, %zu blocks, %.2f Mpx\n", imgPath, stride,
           sample.textures.size(), blocks, pixels / 1e6);
    std::vector<std::vector<uint8_t> > packed(ENCODER_COUNT, std::vector<uint8_t>(blocks * 8));
    for (int e = 0; e < ENCODER_COUNT; e++) {
        if (only >= 0 && e != only)
            continue;
        // Fastest of the repeats
        double seconds = 0;
        for (unsigned r = 0; r < repeats; r++) {
            std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
            for (size_t i = 0; i < blocks; i++)
                Encode(ENCODERS[e], &sample.blocks[i * 16], &packed[e][i * 8]);
            double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
            seconds = r == 0 || elapsed < seconds ? elapsed : seconds;
        }
        Errors errors = Measure(sample, packed[e]);
        uint32_t crc = TexCache::Crc32(0, packed[e].data(), packed[e].size());
        const Texture &worst = TextureOf(sample, errors.worstIndex);
        size_t local = errors.worstIndex - worst.firstBlock;
        printf("%-15s %8.3f s %7.2f Mpx/s  PSNR R %.2f G %.2f B %.2f dB  RMS worst 1%% %.2f 0.1%% %.2f  "
               "worst block %u (RMS %.1f) %s (%zu,%zu)  crc %08x\n",
               ENCODERS[e].name, seconds, pixels / seconds / 1e6, Psnr(errors.channel[0], pixels),
               Psnr(errors.channel[1], pixels), Psnr(errors.channel[2], pixels), WorstRms(errors, 0.01),
               WorstRms(errors, 0.001), errors.worstBlock, sqrt(errors.worstBlock / 48.0), worst.name.c_str(),
               local % (worst.width / 4) * 4, local / (worst.width / 4) * 4, (unsigned)crc);
    }
    if (cropDirectory)
        WriteCrops(sample, packed, cropDirectory, cropNames);
    return 0;
}
