#ifndef GTASA_3DS_PS2_PIPELINE_H
#define GTASA_3DS_PS2_PIPELINE_H

#include "ps2/ps2_audio.h"
#include "ps2/ps2_disc.h"
#include "ps2/ps2_loose.h"
#include "ps2/ps2_models.h"
#include "ps2/ps2_texts.h"
#include "texcache_host.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace Ps2 {

enum class PipelineStage {
    Validating,
    CopyingFiles,
    ConvertingArchives,
    ConvertingLooseTextures,
    ConvertingTexts,
    ConvertingAudio,
    Auditing,
    GeneratingTexCache,
};

const char *PipelineStageName(PipelineStage stage);

struct PipelineProgress {
    PipelineStage stage = PipelineStage::Validating;
    uint32_t completed = 0;
    uint32_t total = 0;
    uint64_t bytesWritten = 0;
    double elapsedSeconds = 0.0;
    std::string currentLabel;
};

using PipelineProgressCallback = std::function<void(const PipelineProgress &)>;
using PipelineWarningCallback = std::function<void(const std::string &)>;

struct PipelineOptions {
    std::string isoPath;
    std::string outputDirectory;
    unsigned jobs = 0;
    int encoder = 0;
    bool skipTexCache = false;
    bool verbose = false;
    FILE *log = nullptr;
    PipelineProgressCallback onProgress;
    TexCacheHost::ProgressCallback onTexCacheProgress;
    PipelineWarningCallback onWarning;
    std::atomic<bool> *cancel = nullptr;
};

struct ArchiveStageSummary {
    std::string path;
    uint32_t entriesWritten = 0;
    Report report;
    std::map<std::string, std::string> failures;
};

struct PipelineSummary {
    DiscInfo disc;
    uint32_t directFilesCopied = 0;
    uint64_t directBytesCopied = 0;
    std::vector<ArchiveStageSummary> archives;
    uint32_t looseDictionaries = 0;
    uint32_t looseTextures = 0;
    std::vector<GxtConvertStats> texts;
    Ps2Audio::Summary audio;
    uint32_t auditRequiredTotal = 0;
    uint32_t auditPresent = 0;
    uint32_t auditMissingLanguages = 0;
    std::vector<std::string> auditMissingRequired;
    std::vector<RequiredFileAuditRow> auditRows;
    bool texCacheBuilt = false;
    TexCacheHost::Summary texCache;
    std::map<std::string, std::string> failures;
    bool cancelled = false;
    double seconds = 0.0;
};

// Return true when path is a regular file with an ISO suffix or ISO 9660 header.
bool IsIsoInputPath(const std::string &path);

// Convert a PlayStation 2 disc image into a 3DS-ready game folder.
bool ConvertIsoToFolder(const PipelineOptions &opts, PipelineSummary *summary,
                        std::string *error = nullptr);

}  // namespace Ps2

#endif
