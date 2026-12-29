#ifndef GTASA_3DS_PS2_LOOSE_H
#define GTASA_3DS_PS2_LOOSE_H

#include <stddef.h>
#include <stdint.h>

#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace Ps2 {

static constexpr uint32_t kDefaultRwVersion = 0x1803FFFFu;
static constexpr uint32_t kFrontendPcSize = 32;
static constexpr uint32_t kFrontendPcFiltering = 0x3302u;

using ConvertTxdFn = std::function<bool(const uint8_t *data,
                                        size_t size,
                                        bool plain32,
                                        std::vector<uint8_t> *out,
                                        std::string *err)>;

using ReadDiscFileFn = std::function<bool(const std::string &discPath,
                                          std::vector<uint8_t> *out,
                                          std::string *err)>;

using ReadArchiveEntryFn = std::function<bool(const std::string &entryNameLower,
                                              std::vector<uint8_t> *out,
                                              bool *found,
                                              std::string *err)>;

using WriteOutputFileFn = std::function<bool(const std::string &relOutputPath,
                                             const uint8_t *data,
                                             size_t size,
                                             std::string *err)>;

struct LooseTxdReport {
    size_t dictionariesConverted = 0;
    size_t textures = 0;
    size_t textures4Bit = 0;
    size_t textures8Bit = 0;
    size_t textures32Bit = 0;
    size_t texturesWithAlpha = 0;
    size_t texturesWithMipmaps = 0;
    size_t texturesRenamed = 0;
};

struct LooseTxdOptions {
    bool plain32 = false;
    std::vector<std::pair<std::string, std::string>> renames;
    std::vector<std::string> requiredNames;
    // Optional external TXD converter callback; built-in loose decoder handles fallback cases.
    ConvertTxdFn convertTxd;
};

enum class LooseJobKind {
    DiscTxd,
    Grass,
    FrontendPc,
};

struct LooseManifestEntry {
    LooseJobKind kind = LooseJobKind::DiscTxd;
    std::string origin;
    std::string sourcePath;
    std::string outputPath;
    bool plain32 = false;
    std::vector<std::pair<std::string, std::string>> renames;
    std::vector<std::string> requiredNames;
};

struct DirectCopyEntry {
    std::string discPath;
    std::string outputPath;
};

struct RequiredFileAuditRow {
    std::string path;
    std::string status;
    std::string detail;
};

struct LooseRunRow {
    std::string origin;
    size_t byteSize = 0;
    std::string outputPath;
    std::string sourcePath;
    LooseTxdReport report;
};

struct LooseRunFailure {
    std::string outputPath;
    std::string reason;
};

struct LooseRunResult {
    std::vector<LooseRunRow> rows;
    std::vector<LooseRunFailure> failures;
};

bool IsPlainDictionaryOutput(const std::string &outputPath);
std::string TargetPathForDiscTxd(const std::string &discPath);
bool PlanLooseDictionaries(const std::vector<std::string> &discPaths,
                           std::vector<LooseManifestEntry> *plan,
                           std::string *err = nullptr);

bool IsDirectCopyDiscFile(const std::string &discPath);
std::string CanonicalDirectCopyOutputPath(const std::string &discPath);
std::vector<DirectCopyEntry> PlanDirectCopyFiles(const std::vector<std::string> &discPaths);
const std::vector<std::string> &RequiredGameFiles();
std::vector<RequiredFileAuditRow> AuditRequiredFiles(const std::vector<std::string> &discPaths,
                                                     const std::vector<std::string> &requiredPaths);

bool ConvertLooseTxdBytes(const uint8_t *data,
                          size_t size,
                          const LooseTxdOptions &options,
                          std::vector<uint8_t> *out,
                          LooseTxdReport *report = nullptr,
                          std::string *err = nullptr);

bool ConvertLooseTxdBytes(const uint8_t *data,
                          size_t size,
                          bool plain32,
                          std::vector<uint8_t> *out,
                          std::string *err = nullptr,
                          const ConvertTxdFn &convertTxd = nullptr);

bool BuildGrassPlantTxd(const uint8_t *particleTxd,
                        size_t particleSize,
                        const uint8_t *groundTxd,
                        size_t groundSize,
                        std::vector<uint8_t> *out,
                        LooseTxdReport *report = nullptr,
                        std::string *err = nullptr,
                        bool plain32 = false);

bool BuildGrassPlantTxd(const uint8_t *particleTxd,
                        size_t particleSize,
                        const ReadArchiveEntryFn &readGta3Entry,
                        std::vector<uint8_t> *out,
                        LooseTxdReport *report = nullptr,
                        std::string *err = nullptr,
                        bool plain32 = false);

bool BuildFrontendPcTxd(std::vector<uint8_t> *out,
                        LooseTxdReport *report = nullptr,
                        uint32_t rwVersion = kDefaultRwVersion,
                        std::string *err = nullptr);

bool ExecuteLoosePlan(const std::vector<std::string> &discPaths,
                      const ReadDiscFileFn &readDiscFile,
                      const ReadArchiveEntryFn &readGta3Entry,
                      const WriteOutputFileFn &writeOutputFile,
                      LooseRunResult *result = nullptr,
                      const ConvertTxdFn &convertTxd = nullptr,
                      std::string *err = nullptr);

}  // namespace Ps2

#endif
