#ifndef GTASA_3DS_PC_DOWNGRADE_PC_DOWNGRADE_H
#define GTASA_3DS_PC_DOWNGRADE_PC_DOWNGRADE_H

#include "jojodiff.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace PcDowngrade {

constexpr char TARGET_EXE_MD5[] = "170b3a9108687b26da2d8901c6948a18";
constexpr char DEFAULT_PATCHES_URL[] =
    "https://github.com/Zalexanninev15/Jetpack-Downgrader/releases/download/2.3.0.1/JPD_WithPatches.zip";
constexpr char DEFAULT_PATCHES_SHA256[] =
    "f5203358d1905ae0598da664addc1b75f98cefee61ea5da39599a78f7f7825a6";
constexpr char DEFAULT_PATCHES_FILE[] = "JPD_WithPatches.zip";

class Md5Hasher {
public:
    Md5Hasher();
    void Reset();
    void Update(const uint8_t *data, size_t bytes);
    void Final(uint8_t digest[16]);
    std::string FinalHex();

private:
    void Transform(const uint8_t block[64]);

    uint32_t state_[4] = {};
    uint8_t buffer_[64] = {};
    size_t buffered_ = 0;
    uint64_t totalBytes_ = 0;
};

class Sha256Hasher {
public:
    Sha256Hasher();
    void Reset();
    void Update(const uint8_t *data, size_t bytes);
    void Final(uint8_t digest[32]);
    std::string FinalHex();

private:
    void Transform(const uint8_t block[64]);

    uint32_t state_[8] = {};
    uint8_t buffer_[64] = {};
    size_t buffered_ = 0;
    uint64_t totalBytes_ = 0;
};

std::string Md5Hex(const uint8_t *data, size_t bytes);
std::string Md5Hex(const std::string &data);
std::string Sha256Hex(const uint8_t *data, size_t bytes);
std::string Sha256Hex(const std::string &data);

bool HashFile(const std::string &path, bool computeSha256, std::string *md5Out, std::string *sha256Out,
              std::string *error, const std::atomic<bool> *cancel = nullptr);

enum Edition {
    EditionUnknown = 0,
    Edition10,
    EditionSteam,
    EditionRGL,
    Edition20,
    Edition101,
    EditionDataOnly,
};

struct PatchFile {
    std::string path;
    std::string md5;
    std::vector<std::string> altMd5s;
    std::string sha256;
    bool v2Patch = false;

    bool MatchesPatched(const std::string &md5Hex, const std::string &sha256Hex) const;
    bool MatchesAnyMD5(const std::string &md5Hex) const;
    bool MatchesVerify(const std::string &md5Hex, const std::string &sha256Hex) const;
};

struct Manifest {
    std::string targetExeMd5;
    std::map<std::string, Edition> exeEditions;
    std::vector<PatchFile> patchFiles;
    std::string mainScmPath;

    bool IsValid10ExeMD5(const std::string &md5Hex) const;
    const PatchFile *MainSCM() const;
};

const char *EditionName(Edition edition);
bool EditionNeedsPatchFile(Edition edition, const PatchFile &pf);
bool EditionNeedsExecutable(Edition edition, bool for3DS);
bool EditionNeedsProvider(Edition edition, bool for3DS);

Manifest DefaultManifest();

bool IsBackupFile(const std::string &name);
bool IsRGLExtra(const std::string &relPath);
bool IsGameExecutable(const std::string &relPath);
bool ShouldInclude(const std::string &relPath, bool for3DS);
bool ShouldDescendDir(const std::string &relDir, bool for3DS);

class PatchProvider {
public:
    virtual ~PatchProvider() = default;
    virtual std::string Source() const = 0;
    virtual std::unique_ptr<JojoDiff::SequentialReader> OpenPatch(const std::string &relPath,
                                                                  std::string *error) const = 0;
    virtual std::unique_ptr<JojoDiff::SequentialReader> OpenExecutable(std::string *error) const = 0;
    virtual std::unique_ptr<JojoDiff::SequentialReader> OpenExecutable(
        std::string *error, const std::atomic<bool> *cancel) const
    {
        if (cancel && cancel->load(std::memory_order_relaxed)) {
            if (error)
                *error = "operation cancelled";
            return nullptr;
        }
        return OpenExecutable(error);
    }
    virtual std::unique_ptr<JojoDiff::SequentialReader> OpenExecutable(
        std::string *error, const std::atomic<bool> *cancelA,
        const std::atomic<bool> *cancelB) const
    {
        if ((cancelA && cancelA->load(std::memory_order_relaxed)) ||
            (cancelB && cancelB->load(std::memory_order_relaxed))) {
            if (error)
                *error = "operation cancelled";
            return nullptr;
        }
        return OpenExecutable(error, cancelA ? cancelA : cancelB);
    }
};

struct PatchSourceOptions {
    std::string path;
    std::string cacheDir;
    std::string expectedSha256;
    bool verifyDefaultSha256 = true;
    const std::atomic<bool> *cancel = nullptr;
};

std::string DefaultCachePath(const std::string &cacheDir = "");

std::unique_ptr<PatchProvider> OpenPatchProvider(const PatchSourceOptions &opts, std::string *error);
std::unique_ptr<PatchProvider> OpenZipPatchProvider(const std::string &zipPath,
                                                    const std::string &expectedSha256, std::string *error,
                                                    const std::atomic<bool> *cancel = nullptr);
std::unique_ptr<PatchProvider> OpenMemoryZipPatchProvider(const uint8_t *data, size_t size,
                                                          std::string *error);
std::unique_ptr<PatchProvider> OpenDirPatchProvider(const std::string &baseDir, std::string *error,
                                                    const std::atomic<bool> *cancel = nullptr);

bool ValidateDirs(const std::string &sourceDir, const std::string &outputDir, std::string *error);

struct EditionResult {
    Edition edition = EditionUnknown;
    std::string detail;
};

bool DetectEdition(const std::string &dir, EditionResult *out, std::string *error, int jobs = 0,
                   const Manifest *manifest = nullptr, const std::atomic<bool> *cancel = nullptr);

using LogCallback = std::function<void(const std::string &line)>;
using ProgressCallback = std::function<void(unsigned completed, unsigned total, const std::string &currentPath)>;

struct Options {
    std::string sourceDir;
    std::string outputDir;
    bool for3DS = false;
    int jobs = 0;
    Edition edition = EditionUnknown;
    const PatchProvider *provider = nullptr;
    const Manifest *manifest = nullptr;
    LogCallback log;
    ProgressCallback onProgress;
    const std::atomic<bool> *cancel = nullptr;
};

struct Result {
    Edition edition = EditionUnknown;
    int patchedFiles = 0;
    int copiedFiles = 0;
    int skippedFiles = 0;
    bool exeReplaced = false;
    int64_t bytesWritten = 0;
    double durationSeconds = 0.0;
};

bool Run(const Options &opts, Result *result, std::string *error);

enum class FileCheckStatus {
    OK = 0,
    Mismatch,
    Missing,
    Error,
};

const char *FileCheckStatusName(FileCheckStatus status);

struct FileCheck {
    std::string path;
    FileCheckStatus status = FileCheckStatus::Error;
    std::string gotMd5;
    std::string wantMd5;
    std::string gotSha256;
    std::string wantSha256;
    std::string error;
};

struct VerifyResult {
    std::string dir;
    bool for3DS = false;
    std::vector<FileCheck> checks;
    int passed = 0;
    int failed = 0;
    int missing = 0;
    double durationSeconds = 0.0;

    bool OK() const { return failed == 0 && missing == 0; }
};

bool Verify(const std::string &dir, bool for3DS, VerifyResult *result, std::string *error, int jobs = 0,
            const Manifest *manifest = nullptr, const std::atomic<bool> *cancel = nullptr);

}  // namespace PcDowngrade

#endif
