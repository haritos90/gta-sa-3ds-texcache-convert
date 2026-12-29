#ifndef GTASA_3DS_TEXCACHE_HOST_H
#define GTASA_3DS_TEXCACHE_HOST_H

#include <stdint.h>
#include <stdio.h>

#include <atomic>
#include <functional>
#include <string>
#include <vector>

namespace TexCacheHost {

const char CACHE_FILE[] = "textures.cache";

enum class ProgressPhase {
    Scanning,
    Converting,
    Finalizing,
    Verifying,
};

struct Progress {
    ProgressPhase phase = ProgressPhase::Scanning;
    unsigned completed = 0;
    unsigned total = 0;
    unsigned converted = 0;
    unsigned reused = 0;
    unsigned textures = 0;
    unsigned unsupported = 0;
    uint64_t sourceBytes = 0;
    uint64_t totalSourceBytes = 0;
    uint64_t cacheBytes = 0;
    double elapsedSeconds = 0.0;
    std::string currentLabel;
};

using ProgressCallback = std::function<void(const Progress &)>;

enum class GameStatus {
    Missing,
    NotDirectory,
    NotGameFolder,
    CleanPC10,
    UnverifiedOrModified,
};

struct GameInspection {
    GameStatus status = GameStatus::Missing;
    std::string normalizedPath;
    std::string suggestedPath;
    bool hasGta3Img = false;
    bool hasMainScm = false;
    bool hasTrakLkup = false;
    bool mainScmMatches10 = false;
    bool trakLkupMatches10 = false;
    unsigned sourceCount = 0;
    std::string detail;
};

struct Options {
    std::string gameDirectory;
    std::string outputDirectory;
    std::vector<std::string> only;
    unsigned jobs = 0;
    bool rebuild = false;
    // ETC1 encoder selection matching TexCache::Encoder values
    int encoder = 0;
    FILE *log = stdout;
    bool verbose = false;
    bool allowOutputInsideGame = false;
    ProgressCallback onProgress;
    std::atomic<bool> *cancel = nullptr;
};

struct SectionSummary {
    std::string path;
    unsigned dictionaries = 0;
    unsigned textures = 0;
    unsigned unsupported = 0;
    uint64_t sourceBytes = 0;
    uint64_t cacheBytes = 0;
    double cpuSeconds = 0;
};

struct Summary {
    std::vector<SectionSummary> sections;
    unsigned dictionaries = 0;
    unsigned converted = 0;
    unsigned reused = 0;
    unsigned unsupported = 0;
    unsigned textures = 0;
    unsigned threads = 0;
    int encoder = 0;
    uint64_t cacheBytes = 0;
    uint32_t largestEntrySectors = 0;
    std::string largestEntry;
    bool upToDate = false;
    double seconds = 0;
    unsigned excluded = 0;
    bool cancelled = false;
};

// Inspect a directory for PC 1.0 game data and suggest fixes.
GameInspection InspectGameDirectory(const std::string &path);

// Query available free bytes on the filesystem containing path.
bool QueryFreeDiskBytes(const std::string &path, uint64_t *freeBytes);

// Strip a trailing textures.cache filename unless it names an existing directory.
std::string NormalizeOutputDirectory(const std::string &path, bool *strippedFilename = nullptr);

// Builds or refreshes <output>/textures.cache
int Convert(const Options &options, Summary *summary);

// Decodes one entry's source and native levels to PNG
int Dump(const std::string &gameDirectory, const std::string &cacheDirectory, const std::string &section,
         const std::string &entry, const std::string &pngDirectory);

bool WritePng(const std::string &path, const uint8_t *rgba, unsigned width, unsigned height);

// Inspect the console generator plan in read-only mode without modifying cache
int Plan(const std::string &gameDirectory, const std::string &cacheDirectory, FILE *log);

// Verify every committed cache entry against a fresh conversion
// - uses the encoder setting recorded in each slot
// - returns 0 when every committed entry matches identically
int Verify(const std::string &gameDirectory, const std::string &cacheFile, unsigned jobs, FILE *log);

int Verify(const std::string &gameDirectory, const std::string &cacheFile, unsigned jobs, FILE *log,
           ProgressCallback onProgress, std::atomic<bool> *cancel = nullptr);

}  // namespace TexCacheHost

#endif
