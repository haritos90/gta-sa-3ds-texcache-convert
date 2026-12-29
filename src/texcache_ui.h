#ifndef GTASA_3DS_TEXCACHE_UI_H
#define GTASA_3DS_TEXCACHE_UI_H

#include "pc_downgrade/pc_downgrade.h"
#include "ps2/ps2_disc.h"
#include "ps2/ps2_pipeline.h"
#include "texcache_host.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace TexCacheUi {

struct PathCandidate {
    std::string path;
    std::string source;
    TexCacheHost::GameInspection inspection;
    bool isIso = false;
    Ps2::DiscInfo ps2Disc;
    PcDowngrade::Edition pcEdition = PcDowngrade::EditionUnknown;
};

struct OutputCandidate {
    std::string path;
    std::string label;
    bool isSdCard = false;
    bool recommended = false;
};

std::string CleanUserPath(const std::string &raw);
std::string ExpandHomePath(const std::string &path);
std::string CurrentWorkingDirectory();
std::vector<std::string> ParseSteamLibraryFoldersVdf(const std::string &vdfText);
std::string DefaultSiblingOutput(const std::string &gameDir);
std::string DefaultPs2Output(const std::string &isoPath);
std::string DefaultPcSdOutput(const std::string &gameDir);
bool IsPathInsideOrEqual(const std::string &childPath, const std::string &parentDir);

std::vector<PathCandidate> DiscoverGameCandidates(const std::string &cwd,
                                                  const std::atomic<bool> *cancel = nullptr);
std::vector<OutputCandidate> DiscoverOutputCandidates(const std::string &gameDir, const std::string &cwd);
std::vector<OutputCandidate> DiscoverPs2OutputCandidates(const std::string &isoPath, const std::string &cwd);
std::vector<OutputCandidate> DiscoverPcSdOutputCandidates(const std::string &gameDir, const std::string &cwd);
std::vector<std::string> DiscoverSdCardRoots();

std::string FormatDuration(double seconds);
std::string FormatBytes(uint64_t bytes);
std::string FormatProgressLine(const TexCacheHost::Progress &p, unsigned terminalWidth, bool useUnicode);
unsigned DisplayColumns(const std::string &text);

// Strict integer parser for --jobs / -j values in range [1, 256].
bool ParseJobsArgument(const char *text, unsigned *jobs, std::string *error);

class ConsoleGuard {
public:
    ConsoleGuard();
    ~ConsoleGuard();

    ConsoleGuard(const ConsoleGuard &) = delete;
    ConsoleGuard &operator=(const ConsoleGuard &) = delete;

    bool StdinIsTty() const { return stdinIsTty_; }
    bool StdoutIsTty() const { return stdoutIsTty_; }
    bool IsInteractive() const { return stdinIsTty_ && stdoutIsTty_; }
    bool IsStandalone() const { return standalone_; }
    bool SupportsColor() const { return supportsColor_; }
    bool SupportsUnicode() const { return supportsUnicode_; }
    unsigned TerminalWidth() const;

    std::atomic<bool> &CancelFlag();
    bool IsCancelled() const;

    void PauseIfStandalone(const char *prompt = "Press Enter to close...") const;
    void PauseAlways(const char *prompt = "Press Enter to exit...") const;

private:
    bool stdinIsTty_ = false;
    bool stdoutIsTty_ = false;
    bool standalone_ = false;
    bool supportsColor_ = false;
    bool supportsUnicode_ = false;
    bool vtEnabled_ = false;
    bool restoreInMode_ = false;
    bool restoreOutMode_ = false;
    bool ctrlHandlerInstalled_ = false;
    uint32_t savedInMode_ = 0;
    uint32_t savedOutMode_ = 0;
    void *hIn_ = nullptr;
    void *hOut_ = nullptr;
};

class ProgressPrinter {
public:
    ProgressPrinter(const ConsoleGuard &console, bool enabled);
    ~ProgressPrinter();

    ProgressPrinter(const ProgressPrinter &) = delete;
    ProgressPrinter &operator=(const ProgressPrinter &) = delete;

    void Update(const TexCacheHost::Progress &progress);
    void Finish();

private:
    const ConsoleGuard &console_;
    bool enabled_ = true;
    std::mutex mutex_;
    bool hasPhase_ = false;
    TexCacheHost::ProgressPhase lastPhase_ = TexCacheHost::ProgressPhase::Scanning;
    bool lineActive_ = false;
    unsigned lastColumns_ = 0;
    bool finalizedPrinted_ = false;
    bool completedPrinted_ = false;
    int lastMilestoneBucket_ = -1;
    double lastMilestoneSeconds_ = -1e9;
    bool drewOnce_ = false;
    std::chrono::steady_clock::time_point lastDraw_;
};

class StageProgressPrinter {
public:
    StageProgressPrinter(const ConsoleGuard &console, bool enabled);
    ~StageProgressPrinter();

    StageProgressPrinter(const StageProgressPrinter &) = delete;
    StageProgressPrinter &operator=(const StageProgressPrinter &) = delete;

    void Update(const std::string &stageTitle, uint32_t completed, uint32_t total, double elapsedSeconds,
                const std::string &label);
    void Finish();

private:
    const ConsoleGuard &console_;
    bool enabled_ = true;
    std::mutex mutex_;
    std::string lastStage_;
    bool lineActive_ = false;
    unsigned lastColumns_ = 0;
    int lastMilestoneBucket_ = -1;
    uint32_t prevCompleted_ = 0;
    bool drewOnce_ = false;
    std::chrono::steady_clock::time_point lastDraw_;
};

void PrintStepHeader(const ConsoleGuard &console, const std::string &title);
void PrintWarning(const ConsoleGuard &console, const std::string &message);
void PrintError(const ConsoleGuard &console, const std::string &message);
void PrintCompletionSummary(const ConsoleGuard &console, const TexCacheHost::Summary &summary,
                            const std::string &outputDir);
void PrintPs2CompletionSummary(const ConsoleGuard &console, const Ps2::PipelineSummary &summary,
                               const std::string &outputDir);
void PrintPcSdCompletionSummary(const ConsoleGuard &console, const PcDowngrade::Result &downgrade,
                                const TexCacheHost::Summary *texCache, const std::string &outputDir);

enum class WizardStatus {
    Start,
    Quit,
};

enum class WizardMode {
    PcTexCache,
    PcPrepareSd,
    Ps2Iso,
};

struct WizardPlan {
    WizardMode mode = WizardMode::PcTexCache;
    std::string inputPath;
    std::string outputDirectory;
    std::string patchesPath;
    unsigned jobs = 0;
    int encoder = 0;
    bool rebuild = false;
    bool skipTexCache = false;
    PcDowngrade::Edition detectedPcEdition = PcDowngrade::EditionUnknown;
    Ps2::DiscInfo detectedPs2Disc;
};

// Runs the guided 3-step setup flow for PC folders or PS2 ISOs and fills outPlan when Start is returned.
WizardStatus RunInteractiveWizard(ConsoleGuard &console, WizardPlan *outPlan);

}  // namespace TexCacheUi

#endif
