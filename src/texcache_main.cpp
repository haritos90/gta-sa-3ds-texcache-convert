#include "pc_downgrade/pc_downgrade.h"
#include "ps2/ps2_pipeline.h"
#include "texcache_host.h"
#include "texcache_ui.h"
#include "utf8_path.h"

#include "texcache.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#endif

namespace {

namespace fs = std::filesystem;

constexpr uint64_t RECOMMENDED_FREE_BYTES = 750ULL * 1024ULL * 1024ULL;
constexpr uint64_t RECOMMENDED_PS2_FREE_BYTES = 3584ULL * 1024ULL * 1024ULL;
constexpr uint64_t RECOMMENDED_PS2_NOTEX_FREE_BYTES = 2867ULL * 1024ULL * 1024ULL;
constexpr uint64_t RECOMMENDED_PC_SD_FREE_BYTES = 5632ULL * 1024ULL * 1024ULL;

bool IsRegularFile(const std::string &path)
{
    if (path.empty())
        return false;
    std::error_code ec;
    return fs::is_regular_file(PathUtil::PathFromUtf8(path), ec) && !ec;
}

bool IsDirectory(const std::string &path)
{
    if (path.empty())
        return false;
    std::error_code ec;
    return fs::is_directory(PathUtil::PathFromUtf8(path), ec) && !ec;
}

std::vector<std::string> CollectUtf8Args(int argc, char **argv)
{
    std::vector<std::string> out;
#ifdef _WIN32
    int wargc = 0;
    LPWSTR *wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
    if (wargv && wargc > 0) {
        out.reserve(static_cast<size_t>(wargc));
        for (int i = 0; i < wargc; ++i) {
            std::string utf8;
            if (wargv[i] && PathUtil::WideToUtf8(wargv[i], std::wcslen(wargv[i]), &utf8)) {
                out.push_back(std::move(utf8));
            } else if (i < argc && argv && argv[i]) {
                out.emplace_back(argv[i]);
            } else {
                out.emplace_back();
            }
        }
        LocalFree(wargv);
        return out;
    }
    if (wargv)
        LocalFree(wargv);
#endif
    if (argc > 0 && argv) {
        out.reserve(static_cast<size_t>(argc));
        for (int i = 0; i < argc; ++i)
            out.emplace_back(argv[i] ? argv[i] : "");
    }
    return out;
}

bool IsUndowngradedPcEdition(PcDowngrade::Edition ed)
{
    return ed == PcDowngrade::EditionSteam || ed == PcDowngrade::EditionRGL ||
           ed == PcDowngrade::Edition20 || ed == PcDowngrade::Edition101 ||
           ed == PcDowngrade::EditionDataOnly;
}

void PrintConcreteExamples(FILE *out)
{
    std::fprintf(out,
                 "Examples:\n"
                 "  PC 1.0 cache:  texcache-convert \"C:\\gtasa-1.0\" \"C:\\gtasa-texcache\"\n"
                 "  PC downgrade:  texcache-convert --patches JPD_WithPatches.zip \"C:\\gtasa-steam\" \"C:\\gtasa-3ds\"\n"
                 "  PS2 disc ISO:  ./texcache-convert \"$HOME/gtasa-ps2.iso\" \"$HOME/gtasa-ps2\"\n");
}

void PrintBriefUsage(FILE *out)
{
    std::fprintf(out,
                 "usage: texcache-convert [OPTIONS] GAME_DIR OUTPUT_DIR\n"
                 "       texcache-convert [OPTIONS] PS2_ISO [OUTPUT_DIR]\n"
                 "       texcache-convert GAME_DIR\n"
                 "       texcache-convert --verify [--jobs N] GAME_DIR CACHE_FILE\n"
                 "       texcache-convert --plan GAME_DIR CACHE_DIR\n"
                 "       texcache-convert --dump GAME_DIR CACHE_DIR SECTION ENTRY PNG_DIR\n"
                 "\n");
    PrintConcreteExamples(out);
    std::fprintf(out,
                 "\n"
                 "Tip: Run 'texcache-convert' with no arguments for guided interactive mode\n"
                 "     (no syntax to memorize), or run 'texcache-convert --help' for all options.\n");
}

void PrintHelp(FILE *out)
{
    std::fprintf(out,
                 "GTA: San Andreas 3DS - Data & Texture Cache Converter\n"
                 "\n"
                 "Usage:\n"
                 "  texcache-convert                              Guided interactive mode (recommended)\n"
                 "  texcache-convert GAME_DIR                     Quick PC mode (sibling <GAME_DIR>-texcache or -3ds)\n"
                 "  texcache-convert [OPTIONS] GAME_DIR OUT_DIR   Convert PC textures (or downgrade + prepare SD folder)\n"
                 "  texcache-convert [OPTIONS] PS2_ISO [OUT_DIR]  Convert a PS2 .iso into an SD-ready gtasa-ps2 folder\n"
                 "\n");
    PrintConcreteExamples(out);
    std::fprintf(out,
                 "  One-folder:    texcache-convert \"C:\\gtasa-1.0\"\n"
                 "\n"
                 "Run 'texcache-convert' with no arguments for guided interactive mode (no syntax to memorize).\n"
                 "GAME_DIR is a PC GTA: San Andreas folder (PC 1.0, Steam, Rockstar Games Launcher, or Retail).\n"
                 "PS2_ISO is a PlayStation 2 GTA: San Andreas .iso disc image.\n"
                 "Source folders and .iso files are strictly read-only and are never modified.\n"
                 "\n"
                 "Common options:\n"
                 "  -j, --jobs N       Worker threads (1-256, default: all CPU cores)\n"
                 "  --rebuild          Convert every entry, ignoring an existing %s\n"
                 "  --no-texcache      Skip ETC1 %s generation (PS2 ISO or --prepare-sd)\n"
                 "  --patches PATH     Local JPD_WithPatches.zip or extracted patches folder for PC downgrade\n"
                 "  --prepare-sd       Copy/downgrade PC source into OUT_DIR and build OUT_DIR/texcache/%s\n"
                 "  -i, --interactive  Launch guided interactive mode\n"
                 "  -v, --verbose      Print detailed per-entry diagnostics\n"
                 "  --no-progress      Disable the live progress bar\n"
                 "  -h, --help         Show this help message\n"
                 "\n"
                 "Advanced commands and options:\n"
                 "  --verify [--jobs N] GAME_DIR CACHE_FILE\n"
                 "                     Compare each committed entry with a fresh conversion\n"
                 "  --plan GAME_DIR CACHE_DIR\n"
                 "                     Show what the console generator would do (read-only)\n"
                 "  --dump GAME_DIR CACHE_DIR SECTION ENTRY PNG_DIR\n"
                 "                     Decode one entry's source and native mip levels to PNG files\n"
                 "  --encoder SETTING  ETC1 setting: medium (default and console), low, fast-worst,\n"
                 "                     fast-none, fast-all\n"
                 "  --only PATH        Convert only this source, e.g. models/gta3.img (repeatable)\n",
                 TexCacheHost::CACHE_FILE, TexCacheHost::CACHE_FILE, TexCacheHost::CACHE_FILE);
}

bool IsBlankAscii(const std::string &value)
{
    for (unsigned char c : value) {
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n' && c != '\v' && c != '\f')
            return false;
    }
    return true;
}

bool ParseEncoderSetting(const char *value, int *outEncoder, std::string *error)
{
    for (int e = 0; e < TexCache::ENCODER_COUNT; e++) {
        if (std::strcmp(value, TexCache::EncoderName(e)) == 0) {
            *outEncoder = e;
            return true;
        }
    }
    std::string valid;
    for (int e = 0; e < TexCache::ENCODER_COUNT; e++) {
        if (e > 0)
            valid += ", ";
        valid += TexCache::EncoderName(e);
    }
    if (error)
        *error = std::string("unknown --encoder setting '") + value + "' (valid: " + valid + ")";
    return false;
}

void WarnIfLowDiskSpace(const TexCacheUi::ConsoleGuard &console, const std::string &outputDir,
                        uint64_t recommendedBytes, const char *purpose)
{
    uint64_t freeBytes = 0;
    if (TexCacheHost::QueryFreeDiskBytes(outputDir, &freeBytes) && freeBytes < recommendedBytes) {
        TexCacheUi::PrintWarning(console, "Only " + TexCacheUi::FormatBytes(freeBytes) + " free at " +
                                              outputDir + " (at least " +
                                              TexCacheUi::FormatBytes(recommendedBytes) +
                                              " is recommended for " + purpose + ").");
    }
}

void PrintMissingPatchesMessage(const TexCacheUi::ConsoleGuard &console, const PcDowngrade::EditionResult &edRes)
{
    std::string cachePath = PcDowngrade::DefaultCachePath();
    TexCacheUi::PrintError(console, std::string("detected ") + PcDowngrade::EditionName(edRes.edition) + " (" +
                                        edRes.detail + "), which must be downgraded to PC 1.0 for 3DS.");
    std::fprintf(stderr,
                 "\n"
                 "Local downgrade patches (%s) were not found.\n"
                 "Download %s from:\n"
                 "  %s\n"
                 "Then either:\n"
                 "  1. Pass --patches <path-to-%s-or-extracted-folder>, or\n",
                 PcDowngrade::DEFAULT_PATCHES_FILE, PcDowngrade::DEFAULT_PATCHES_FILE,
                 PcDowngrade::DEFAULT_PATCHES_URL, PcDowngrade::DEFAULT_PATCHES_FILE);
    if (!cachePath.empty()) {
        std::fprintf(stderr, "  2. Place %s at: %s\n", PcDowngrade::DEFAULT_PATCHES_FILE, cachePath.c_str());
    } else {
        std::fprintf(stderr, "  2. Pass --patches <path-to-%s>\n", PcDowngrade::DEFAULT_PATCHES_FILE);
    }
    std::fflush(stderr);
}

int RunConversion(TexCacheUi::ConsoleGuard &console, TexCacheHost::Options options, bool showProgress,
                  bool showHeader)
{
    if (showHeader) {
        const char *dash = console.SupportsUnicode() ? "\xe2\x80\x94" : "-";
        TexCacheUi::PrintStepHeader(console, std::string("GTA: San Andreas 3DS ") + dash +
                                                 " Texture Cache Converter");
        std::printf("  Game folder: %s\n", options.gameDirectory.c_str());
        std::printf("  Output dir:  %s\n\n", options.outputDirectory.c_str());
        std::fflush(stdout);
    } else {
        TexCacheUi::PrintStepHeader(console, "Converting textures");
    }

    TexCacheUi::ProgressPrinter progress(console, showProgress);
    if (showProgress) {
        options.onProgress = [&progress](const TexCacheHost::Progress &p) { progress.Update(p); };
    }
    options.cancel = &console.CancelFlag();
    options.log = stdout;

    TexCacheHost::Summary summary;
    int rc = TexCacheHost::Convert(options, &summary);
    progress.Finish();

    if (summary.cancelled || rc == 130 || console.IsCancelled()) {
        TexCacheUi::PrintWarning(console, "Conversion cancelled. No partial textures.cache was saved.");
        return 130;
    }
    if (rc == 0) {
        TexCacheUi::PrintCompletionSummary(console, summary, options.outputDirectory);
        return 0;
    }
    return rc;
}

int RunPs2Conversion(TexCacheUi::ConsoleGuard &console, const std::string &isoPath,
                     const std::string &outputDir, unsigned jobs, int encoder, bool skipTexCache,
                     bool verbose, bool showProgress, bool showHeader)
{
    WarnIfLowDiskSpace(console, outputDir,
                       skipTexCache ? RECOMMENDED_PS2_NOTEX_FREE_BYTES : RECOMMENDED_PS2_FREE_BYTES,
                       skipTexCache ? "converted PS2 game data" : "converted PS2 game data and textures.cache");

    if (showHeader) {
        const char *dash = console.SupportsUnicode() ? "\xe2\x80\x94" : "-";
        TexCacheUi::PrintStepHeader(console, std::string("GTA: San Andreas 3DS ") + dash +
                                                 " PS2 Disc Converter");
        std::printf("  Source ISO:  %s\n", isoPath.c_str());
        std::printf("  Output dir:  %s\n\n", outputDir.c_str());
        std::fflush(stdout);
    } else {
        TexCacheUi::PrintStepHeader(console, "Converting PS2 disc image");
    }

    TexCacheUi::StageProgressPrinter stageProgress(console, showProgress);
    TexCacheUi::ProgressPrinter tcProgress(console, showProgress);

    Ps2::PipelineOptions ps2Opts;
    ps2Opts.isoPath = isoPath;
    ps2Opts.outputDirectory = outputDir;
    ps2Opts.jobs = jobs;
    ps2Opts.encoder = encoder;
    ps2Opts.skipTexCache = skipTexCache;
    ps2Opts.verbose = verbose;
    ps2Opts.log = verbose ? stdout : nullptr;
    ps2Opts.cancel = &console.CancelFlag();
    ps2Opts.onWarning = [&](const std::string &msg) {
        stageProgress.Finish();
        TexCacheUi::PrintWarning(console, msg);
    };
    if (showProgress) {
        ps2Opts.onProgress = [&](const Ps2::PipelineProgress &p) {
            if (p.stage == Ps2::PipelineStage::GeneratingTexCache) {
                stageProgress.Finish();
                return;
            }
            stageProgress.Update(Ps2::PipelineStageName(p.stage), p.completed, p.total,
                                 p.elapsedSeconds, p.currentLabel);
        };
        ps2Opts.onTexCacheProgress = [&](const TexCacheHost::Progress &tp) {
            stageProgress.Finish();
            tcProgress.Update(tp);
        };
    }

    Ps2::PipelineSummary summary;
    std::string error;
    bool ok = Ps2::ConvertIsoToFolder(ps2Opts, &summary, &error);
    stageProgress.Finish();
    tcProgress.Finish();

    if (summary.cancelled || console.IsCancelled()) {
        TexCacheUi::PrintWarning(console, "PS2 disc conversion cancelled.");
        return 130;
    }
    if (!ok) {
        TexCacheUi::PrintError(console, error.empty() ? "PS2 disc conversion failed" : error);
        return 1;
    }

    TexCacheUi::PrintPs2CompletionSummary(console, summary, outputDir);
    return 0;
}

int RunPcPrepareSd(TexCacheUi::ConsoleGuard &console, const std::string &gamePath,
                   const std::string &outputDir, const PcDowngrade::EditionResult &edRes,
                   const std::string &patchesPath, unsigned jobs, int encoder, bool skipTexCache,
                   bool verbose, bool showProgress, bool showHeader)
{
    std::string err;
    if (!PcDowngrade::ValidateDirs(gamePath, outputDir, &err)) {
        TexCacheUi::PrintError(console, err);
        return 1;
    }

    std::unique_ptr<PcDowngrade::PatchProvider> provider;
    if (PcDowngrade::EditionNeedsProvider(edRes.edition, true)) {
        std::string cachedZip = PcDowngrade::DefaultCachePath();
        if (patchesPath.empty() && !IsRegularFile(cachedZip)) {
            PrintMissingPatchesMessage(console, edRes);
            return 1;
        }
        PcDowngrade::PatchSourceOptions pOpts;
        pOpts.path = patchesPath;
        pOpts.cancel = &console.CancelFlag();
        provider = PcDowngrade::OpenPatchProvider(pOpts, &err);
        if (!provider) {
            if (console.IsCancelled()) {
                TexCacheUi::PrintWarning(console, "PC preparation cancelled.");
                return 130;
            }
            TexCacheUi::PrintError(console, err);
            return 1;
        }
    }

    WarnIfLowDiskSpace(console, outputDir, RECOMMENDED_PC_SD_FREE_BYTES,
                       "downgraded PC game files and textures.cache");

    if (showHeader) {
        const char *dash = console.SupportsUnicode() ? "\xe2\x80\x94" : "-";
        TexCacheUi::PrintStepHeader(console, std::string("GTA: San Andreas 3DS ") + dash +
                                                 " PC 3DS Folder Preparation");
        std::printf("  Source dir:  %s (%s)\n", gamePath.c_str(), PcDowngrade::EditionName(edRes.edition));
        std::printf("  Output dir:  %s\n", outputDir.c_str());
        if (provider)
            std::printf("  Patches:     %s\n", provider->Source().c_str());
        std::printf("\n");
        std::fflush(stdout);
    } else {
        TexCacheUi::PrintStepHeader(console, "Preparing 3DS PC 1.0 game folder");
    }

    TexCacheUi::StageProgressPrinter stageProgress(console, showProgress);
    auto dgStart = std::chrono::steady_clock::now();

    PcDowngrade::Options dgOpts;
    dgOpts.sourceDir = gamePath;
    dgOpts.outputDir = outputDir;
    dgOpts.for3DS = true;
    dgOpts.jobs = (int)jobs;
    dgOpts.edition = edRes.edition;
    dgOpts.provider = provider.get();
    dgOpts.cancel = &console.CancelFlag();
    if (verbose) {
        dgOpts.log = [&](const std::string &line) {
            stageProgress.Finish();
            std::fwrite(line.data(), 1, line.size(), stdout);
            std::fflush(stdout);
        };
    }
    if (showProgress) {
        dgOpts.onProgress = [&](unsigned completed, unsigned total, const std::string &currentPath) {
            double sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - dgStart).count();
            stageProgress.Update("Downgrading and copying PC files", completed, total, sec, currentPath);
        };
    }

    PcDowngrade::Result dgResult;
    bool dgOk = PcDowngrade::Run(dgOpts, &dgResult, &err);
    stageProgress.Finish();

    if (console.IsCancelled()) {
        TexCacheUi::PrintWarning(console, "PC preparation cancelled.");
        return 130;
    }
    if (!dgOk) {
        TexCacheUi::PrintError(console, err);
        return 1;
    }

    PcDowngrade::VerifyResult verifyRes;
    if (!PcDowngrade::Verify(outputDir, true, &verifyRes, &err, (int)jobs, nullptr, &console.CancelFlag())) {
        if (console.IsCancelled()) {
            TexCacheUi::PrintWarning(console, "Verification cancelled.");
            return 130;
        }
        TexCacheUi::PrintError(console, err);
        return 1;
    }
    if (!verifyRes.OK()) {
        TexCacheUi::PrintError(console, "prepared folder failed PC 1.0 verification (" +
                                            std::to_string(verifyRes.failed) + " mismatched, " +
                                            std::to_string(verifyRes.missing) + " missing)");
        return 1;
    }

    TexCacheHost::Summary tcSummary;
    if (!skipTexCache) {
        TexCacheUi::ProgressPrinter tcProgress(console, showProgress);
        TexCacheHost::Options tcOpts;
        tcOpts.gameDirectory = outputDir;
        tcOpts.outputDirectory = PathUtil::SafePathString(PathUtil::PathFromUtf8(outputDir) / "texcache");
        tcOpts.jobs = jobs;
        tcOpts.encoder = encoder;
        tcOpts.rebuild = true;
        tcOpts.allowOutputInsideGame = true;
        tcOpts.verbose = verbose;
        tcOpts.log = verbose ? stdout : nullptr;
        tcOpts.cancel = &console.CancelFlag();
        if (showProgress) {
            tcOpts.onProgress = [&tcProgress](const TexCacheHost::Progress &p) { tcProgress.Update(p); };
        }
        int tcRc = TexCacheHost::Convert(tcOpts, &tcSummary);
        tcProgress.Finish();
        if (tcSummary.cancelled || tcRc == 130 || console.IsCancelled()) {
            TexCacheUi::PrintWarning(console, "Texture cache conversion cancelled.");
            return 130;
        }
        if (tcRc != 0) {
            TexCacheUi::PrintError(console, "texture cache generation failed");
            return tcRc;
        }
    }

    TexCacheUi::PrintPcSdCompletionSummary(console, dgResult, skipTexCache ? nullptr : &tcSummary, outputDir);
    return 0;
}

int ExecuteWizardPlan(TexCacheUi::ConsoleGuard &console, const TexCacheUi::WizardPlan &plan,
                      bool showProgress, bool verbose)
{
    if (plan.mode == TexCacheUi::WizardMode::Ps2Iso) {
        return RunPs2Conversion(console, plan.inputPath, plan.outputDirectory, plan.jobs, plan.encoder,
                                plan.skipTexCache, verbose, showProgress, false);
    }
    if (plan.mode == TexCacheUi::WizardMode::PcPrepareSd) {
        PcDowngrade::EditionResult edRes;
        edRes.edition = plan.detectedPcEdition;
        edRes.detail = PcDowngrade::EditionName(plan.detectedPcEdition);
        return RunPcPrepareSd(console, plan.inputPath, plan.outputDirectory, edRes, plan.patchesPath,
                              plan.jobs, plan.encoder, plan.skipTexCache, verbose, showProgress, false);
    }
    TexCacheHost::Options opts;
    opts.gameDirectory = plan.inputPath;
    opts.outputDirectory = plan.outputDirectory;
    opts.jobs = plan.jobs;
    opts.encoder = plan.encoder;
    opts.rebuild = plan.rebuild;
    opts.verbose = verbose;
    return RunConversion(console, opts, showProgress, false);
}

}  // namespace

int main(int argc, char **argv)
{
    TexCacheUi::ConsoleGuard console;
    const std::vector<std::string> args = CollectUtf8Args(argc, argv);
    const size_t argCount = args.size();

    if (argCount <= 1) {
        if (!console.IsInteractive()) {
            PrintBriefUsage(stderr);
            return 2;
        }
        TexCacheUi::WizardPlan plan;
        TexCacheUi::WizardStatus status = TexCacheUi::RunInteractiveWizard(console, &plan);
        if (status == TexCacheUi::WizardStatus::Quit) {
            std::printf("\nCancelled.\n");
            console.PauseAlways("Press Enter to exit...");
            return console.IsCancelled() ? 130 : 0;
        }
        int rc = ExecuteWizardPlan(console, plan, true, false);
        console.PauseAlways("Press Enter to exit...");
        return rc;
    }

    enum class CommandMode { Convert, Verify, Plan, Dump };
    CommandMode mode = CommandMode::Convert;
    bool modeExplicit = false;
    bool interactive = false;
    bool noProgress = false;
    bool noTexCache = false;
    bool prepareSd = false;
    bool patchesExplicit = false;
    bool jobsExplicit = false;
    bool rebuildExplicit = false;
    bool encoderExplicit = false;
    bool onlyExplicit = false;
    std::string patchesPath;

    TexCacheHost::Options options;
    std::vector<std::string> positional;
    bool optionsEnded = false;

    auto failUsage = [&](const std::string &message) -> int {
        TexCacheUi::PrintError(console, message);
        std::fprintf(stderr, "\n");
        PrintBriefUsage(stderr);
        console.PauseIfStandalone("Press Enter to close...");
        return 2;
    };

    for (size_t i = 1; i < argCount; i++) {
        const char *arg = args[i].c_str();
        if (!optionsEnded && std::strcmp(arg, "--") == 0) {
            optionsEnded = true;
            continue;
        }
        if (optionsEnded || arg[0] != '-' || arg[1] == '\0') {
            positional.push_back(args[i]);
            continue;
        }

        if (std::strcmp(arg, "-h") == 0 || std::strcmp(arg, "--help") == 0) {
            PrintHelp(stdout);
            return 0;
        }
        if (std::strcmp(arg, "--verify") == 0) {
            if (modeExplicit && mode != CommandMode::Verify)
                return failUsage("cannot combine --verify with another subcommand");
            mode = CommandMode::Verify;
            modeExplicit = true;
            continue;
        }
        if (std::strcmp(arg, "--plan") == 0) {
            if (modeExplicit && mode != CommandMode::Plan)
                return failUsage("cannot combine --plan with another subcommand");
            mode = CommandMode::Plan;
            modeExplicit = true;
            continue;
        }
        if (std::strcmp(arg, "--dump") == 0) {
            if (modeExplicit && mode != CommandMode::Dump)
                return failUsage("cannot combine --dump with another subcommand");
            mode = CommandMode::Dump;
            modeExplicit = true;
            continue;
        }
        if (std::strcmp(arg, "-i") == 0 || std::strcmp(arg, "--interactive") == 0) {
            interactive = true;
            continue;
        }
        if (std::strcmp(arg, "-v") == 0 || std::strcmp(arg, "--verbose") == 0) {
            options.verbose = true;
            continue;
        }
        if (std::strcmp(arg, "--no-progress") == 0) {
            noProgress = true;
            continue;
        }
        if (std::strcmp(arg, "--no-texcache") == 0) {
            noTexCache = true;
            continue;
        }
        if (std::strcmp(arg, "--prepare-sd") == 0) {
            prepareSd = true;
            continue;
        }
        if (std::strcmp(arg, "--patches") == 0) {
            if (i + 1 >= argCount)
                return failUsage("--patches requires a path to JPD_WithPatches.zip or an extracted patches folder");
            const std::string &val = args[++i];
            if (IsBlankAscii(val))
                return failUsage("--patches requires a non-empty path");
            patchesPath = val;
            patchesExplicit = true;
            continue;
        }
        if (std::strncmp(arg, "--patches=", 10) == 0) {
            const std::string val(arg + 10);
            if (IsBlankAscii(val))
                return failUsage("--patches requires a non-empty path");
            patchesPath = val;
            patchesExplicit = true;
            continue;
        }
        if (std::strcmp(arg, "--rebuild") == 0) {
            options.rebuild = true;
            rebuildExplicit = true;
            continue;
        }
        if (std::strcmp(arg, "-j") == 0 || std::strcmp(arg, "--jobs") == 0) {
            if (i + 1 >= argCount)
                return failUsage(std::string(arg) + " requires a worker thread count (1-256)");
            std::string err;
            if (!TexCacheUi::ParseJobsArgument(args[++i].c_str(), &options.jobs, &err))
                return failUsage(err);
            jobsExplicit = true;
            continue;
        }
        if (std::strncmp(arg, "--jobs=", 7) == 0) {
            std::string err;
            if (!TexCacheUi::ParseJobsArgument(arg + 7, &options.jobs, &err))
                return failUsage(err);
            jobsExplicit = true;
            continue;
        }
        if (std::strcmp(arg, "--encoder") == 0) {
            if (i + 1 >= argCount)
                return failUsage("--encoder requires a setting name (medium, low, fast-worst, fast-none, fast-all)");
            std::string err;
            if (!ParseEncoderSetting(args[++i].c_str(), &options.encoder, &err))
                return failUsage(err);
            encoderExplicit = true;
            continue;
        }
        if (std::strncmp(arg, "--encoder=", 10) == 0) {
            std::string err;
            if (!ParseEncoderSetting(arg + 10, &options.encoder, &err))
                return failUsage(err);
            encoderExplicit = true;
            continue;
        }
        if (std::strcmp(arg, "--only") == 0) {
            if (i + 1 >= argCount)
                return failUsage("--only requires a source path (e.g. models/gta3.img)");
            const std::string &val = args[++i];
            if (IsBlankAscii(val))
                return failUsage("--only requires a non-empty source path (e.g. models/gta3.img)");
            options.only.push_back(val);
            onlyExplicit = true;
            continue;
        }
        if (std::strncmp(arg, "--only=", 7) == 0) {
            const std::string val(arg + 7);
            if (IsBlankAscii(val))
                return failUsage("--only requires a non-empty source path (e.g. models/gta3.img)");
            options.only.push_back(val);
            onlyExplicit = true;
            continue;
        }

        return failUsage(std::string("unknown option '") + arg + "'");
    }

    if (mode == CommandMode::Dump) {
        if (interactive || jobsExplicit || rebuildExplicit || encoderExplicit || onlyExplicit || noTexCache ||
            patchesExplicit || prepareSd || options.verbose || noProgress)
            return failUsage("--dump cannot be combined with conversion options");
        if (positional.size() != 5)
            return failUsage("--dump requires 5 arguments: GAME_DIR CACHE_DIR SECTION ENTRY PNG_DIR");
        return TexCacheHost::Dump(positional[0], positional[1], positional[2], positional[3], positional[4]);
    }

    if (mode == CommandMode::Plan) {
        if (interactive || jobsExplicit || rebuildExplicit || encoderExplicit || onlyExplicit || noTexCache ||
            patchesExplicit || prepareSd || options.verbose || noProgress)
            return failUsage("--plan cannot be combined with conversion options");
        if (positional.size() != 2)
            return failUsage("--plan requires 2 arguments: GAME_DIR CACHE_DIR");
        return TexCacheHost::Plan(positional[0], positional[1], stdout);
    }

    if (mode == CommandMode::Verify) {
        if (interactive || rebuildExplicit || encoderExplicit || onlyExplicit || noTexCache || patchesExplicit ||
            prepareSd || options.verbose)
            return failUsage("--verify only supports --jobs/-j and --no-progress");
        if (positional.size() != 2)
            return failUsage("--verify requires 2 arguments: GAME_DIR CACHE_FILE");
        TexCacheUi::ProgressPrinter progress(console, !noProgress);
        TexCacheHost::ProgressCallback cb;
        if (!noProgress) {
            cb = [&progress](const TexCacheHost::Progress &p) { progress.Update(p); };
        }
        int rc = TexCacheHost::Verify(positional[0], positional[1], options.jobs, stdout, cb,
                                      &console.CancelFlag());
        progress.Finish();
        if (rc == 130 || console.IsCancelled()) {
            TexCacheUi::PrintWarning(console, "Verification cancelled.");
            return 130;
        }
        return rc;
    }

    if (interactive) {
        if (!positional.empty())
            return failUsage("--interactive cannot be combined with folder or ISO path arguments");
        if (onlyExplicit || prepareSd)
            return failUsage("--only and --prepare-sd cannot be combined with --interactive");
        TexCacheUi::WizardPlan plan;
        plan.jobs = options.jobs;
        plan.encoder = options.encoder;
        plan.rebuild = options.rebuild;
        plan.skipTexCache = noTexCache;
        plan.patchesPath = patchesPath;
        TexCacheUi::WizardStatus status = TexCacheUi::RunInteractiveWizard(console, &plan);
        if (status == TexCacheUi::WizardStatus::Quit) {
            std::printf("\nCancelled.\n");
            console.PauseAlways("Press Enter to exit...");
            return console.IsCancelled() ? 130 : 0;
        }
        int rc = ExecuteWizardPlan(console, plan, !noProgress, options.verbose);
        console.PauseAlways("Press Enter to exit...");
        return rc;
    }

    // One-argument quick and drag-and-drop mode picks a safe sibling output folder.
    if (positional.size() == 1) {
        std::string inputPath = TexCacheUi::ExpandHomePath(TexCacheUi::CleanUserPath(positional[0]));

        if (Ps2::IsIsoInputPath(inputPath)) {
            if (prepareSd || patchesExplicit)
                return failUsage("--prepare-sd and --patches apply only to PC game directories");
            if (onlyExplicit || rebuildExplicit)
                return failUsage("--only and --rebuild apply only to plain PC 1.0 texture cache builds");
            std::string outDir = TexCacheUi::DefaultPs2Output(inputPath);
            int rc = RunPs2Conversion(console, inputPath, outDir, options.jobs, options.encoder, noTexCache,
                                      options.verbose, !noProgress, true);
            console.PauseIfStandalone("Press Enter to close...");
            return rc;
        }

        TexCacheHost::GameInspection insp = TexCacheHost::InspectGameDirectory(inputPath);
        if ((insp.status == TexCacheHost::GameStatus::Missing ||
             insp.status == TexCacheHost::GameStatus::NotDirectory ||
             insp.status == TexCacheHost::GameStatus::NotGameFolder) &&
            !insp.suggestedPath.empty()) {
            std::printf("Note: using detected game folder: %s\n", insp.suggestedPath.c_str());
            inputPath = insp.suggestedPath;
            insp = TexCacheHost::InspectGameDirectory(inputPath);
        }

        if (insp.status == TexCacheHost::GameStatus::Missing ||
            insp.status == TexCacheHost::GameStatus::NotDirectory ||
            insp.status == TexCacheHost::GameStatus::NotGameFolder) {
            std::string reason;
            if (insp.status == TexCacheHost::GameStatus::Missing) {
                reason = "path not found: " + inputPath;
            } else if (insp.status == TexCacheHost::GameStatus::NotDirectory) {
                reason = "not a folder or PS2 .iso disc image: " + inputPath;
            } else {
                reason = "not a GTA San Andreas folder (missing models/gta3.img): " + inputPath +
                         " - pick the folder containing 'models', 'data', and 'audio', or pass a PS2 .iso";
            }
            TexCacheUi::PrintError(console, reason);
            std::fprintf(stderr, "\n");
            PrintConcreteExamples(stderr);
            std::fprintf(stderr,
                         "\nTip: Run 'texcache-convert' with no arguments for guided interactive mode.\n");
            console.PauseIfStandalone("Press Enter to close...");
            return 1;
        }

        if (!insp.normalizedPath.empty())
            inputPath = insp.normalizedPath;

        PcDowngrade::EditionResult edRes;
        std::string edErr;
        if (!PcDowngrade::DetectEdition(inputPath, &edRes, &edErr, (int)options.jobs, nullptr,
                                        &console.CancelFlag())) {
            if (console.IsCancelled()) {
                TexCacheUi::PrintWarning(console, "Operation cancelled.");
                console.PauseIfStandalone("Press Enter to close...");
                return 130;
            }
            TexCacheUi::PrintError(console, edErr.empty() ? "failed to detect PC edition" : edErr);
            console.PauseIfStandalone("Press Enter to close...");
            return 1;
        }
        if (console.IsCancelled()) {
            TexCacheUi::PrintWarning(console, "Operation cancelled.");
            console.PauseIfStandalone("Press Enter to close...");
            return 130;
        }

        if (prepareSd || IsUndowngradedPcEdition(edRes.edition)) {
            if (onlyExplicit || rebuildExplicit)
                return failUsage("--only and --rebuild apply only to plain PC 1.0 texture cache builds");
            if (edRes.edition == PcDowngrade::EditionUnknown) {
                TexCacheUi::PrintError(console, "cannot prepare 3DS folder: unrecognized PC edition (" +
                                                    edRes.detail + ")");
                console.PauseIfStandalone("Press Enter to close...");
                return 1;
            }
            std::string outDir = TexCacheUi::DefaultPcSdOutput(inputPath);
            int rc = RunPcPrepareSd(console, inputPath, outDir, edRes, patchesPath, options.jobs,
                                    options.encoder, noTexCache, options.verbose, !noProgress, true);
            console.PauseIfStandalone("Press Enter to close...");
            return rc;
        }

        if (noTexCache)
            return failUsage("--no-texcache only applies to PS2 .iso conversion or --prepare-sd");
        if (patchesExplicit)
            return failUsage("--patches only applies to PC downgrading or --prepare-sd");

        if (insp.status == TexCacheHost::GameStatus::UnverifiedOrModified) {
            TexCacheUi::PrintWarning(
                console, "This folder does not match a clean PC 1.0 install (see docs/01-downgrade-pc-1.0.md).");
            if (!insp.detail.empty())
                std::printf("  Details: %s\n", insp.detail.c_str());
        }

        std::string outDir = TexCacheUi::DefaultSiblingOutput(inputPath);
        WarnIfLowDiskSpace(console, outDir, RECOMMENDED_FREE_BYTES, "textures.cache");

        options.gameDirectory = inputPath;
        options.outputDirectory = outDir;
        int rc = RunConversion(console, options, !noProgress, true);
        console.PauseIfStandalone("Press Enter to close...");
        return rc;
    }

    if (positional.size() == 2) {
        std::string inputPath = positional[0];

        if (Ps2::IsIsoInputPath(inputPath)) {
            if (prepareSd || patchesExplicit)
                return failUsage("--prepare-sd and --patches apply only to PC game directories");
            if (onlyExplicit || rebuildExplicit)
                return failUsage("--only and --rebuild apply only to plain PC 1.0 texture cache builds");
            bool strippedCacheFile = false;
            TexCacheHost::NormalizeOutputDirectory(positional[1], &strippedCacheFile);
            if (strippedCacheFile) {
                return failUsage(
                    "output path for PS2 disc conversion must be a directory, not a textures.cache file path");
            }
            int rc = RunPs2Conversion(console, inputPath, positional[1], options.jobs, options.encoder,
                                      noTexCache, options.verbose, !noProgress, true);
            console.PauseIfStandalone("Press Enter to close...");
            return rc;
        }

        if (IsDirectory(inputPath)) {
            PcDowngrade::EditionResult edRes;
            std::string edErr;
            if (!PcDowngrade::DetectEdition(inputPath, &edRes, &edErr, (int)options.jobs, nullptr,
                                            &console.CancelFlag())) {
                if (console.IsCancelled()) {
                    TexCacheUi::PrintWarning(console, "Operation cancelled.");
                    console.PauseIfStandalone("Press Enter to close...");
                    return 130;
                }
                TexCacheUi::PrintError(console, edErr.empty() ? "failed to detect PC edition" : edErr);
                console.PauseIfStandalone("Press Enter to close...");
                return 1;
            }
            if (console.IsCancelled()) {
                TexCacheUi::PrintWarning(console, "Operation cancelled.");
                console.PauseIfStandalone("Press Enter to close...");
                return 130;
            }

            if (prepareSd || IsUndowngradedPcEdition(edRes.edition)) {
                if (onlyExplicit || rebuildExplicit)
                    return failUsage("--only and --rebuild apply only to plain PC 1.0 texture cache builds");
                bool strippedCacheFile = false;
                TexCacheHost::NormalizeOutputDirectory(positional[1], &strippedCacheFile);
                if (strippedCacheFile) {
                    return failUsage(
                        "output path for PC 3DS folder preparation must be a directory, not a textures.cache file path");
                }
                if (edRes.edition == PcDowngrade::EditionUnknown) {
                    TexCacheUi::PrintError(console, "cannot prepare 3DS folder: unrecognized PC edition (" +
                                                        edRes.detail + ")");
                    console.PauseIfStandalone("Press Enter to close...");
                    return 1;
                }
                int rc = RunPcPrepareSd(console, inputPath, positional[1], edRes, patchesPath, options.jobs,
                                        options.encoder, noTexCache, options.verbose, !noProgress, true);
                console.PauseIfStandalone("Press Enter to close...");
                return rc;
            }
        } else if (prepareSd) {
            if (onlyExplicit || rebuildExplicit)
                return failUsage("--only and --rebuild apply only to plain PC 1.0 texture cache builds");
            TexCacheUi::PrintError(console, "source path is not a readable directory: " + inputPath);
            console.PauseIfStandalone("Press Enter to close...");
            return 1;
        }

        if (noTexCache)
            return failUsage("--no-texcache only applies to PS2 .iso conversion or --prepare-sd");
        if (patchesExplicit)
            return failUsage("--patches only applies to PC downgrading or --prepare-sd");

        bool stripped = false;
        std::string outDir = TexCacheHost::NormalizeOutputDirectory(positional[1], &stripped);
        if (stripped)
            std::printf("Note: stripped filename; output folder is %s\n", outDir.c_str());
        if (outDir.empty())
            outDir = positional[1];

        WarnIfLowDiskSpace(console, outDir, RECOMMENDED_FREE_BYTES, "textures.cache");

        options.gameDirectory = inputPath;
        options.outputDirectory = outDir;
        int rc = RunConversion(console, options, !noProgress, true);
        if (rc != 0 && !console.IsCancelled()) {
            TexCacheHost::GameInspection insp = TexCacheHost::InspectGameDirectory(options.gameDirectory);
            if (!insp.suggestedPath.empty()) {
                std::fprintf(stderr, "hint: '%s' looks like a file or subfolder inside the game folder; try '%s'.\n",
                             options.gameDirectory.c_str(), insp.suggestedPath.c_str());
            }
        }
        console.PauseIfStandalone("Press Enter to close...");
        return rc;
    }

    if (positional.empty()) {
        return failUsage(
            "expected GAME_DIR (or PS2_ISO) and OUTPUT_DIR (or pass '-i' / run with no arguments for guided interactive mode)");
    }

    return failUsage("expected GAME_DIR (or PS2_ISO) and OUTPUT_DIR, got " + std::to_string(positional.size()) +
                     " paths (tip: quote paths with spaces and avoid trailing \\ before \")");
}
