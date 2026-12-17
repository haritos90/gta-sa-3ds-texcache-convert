#include "texcache_host.h"
#include "texcache_ui.h"

#include "texcache.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

constexpr uint64_t RECOMMENDED_FREE_BYTES = 750ULL * 1024ULL * 1024ULL;

void PrintConcreteExamples(FILE *out)
{
    std::fprintf(out,
                 "Examples:\n"
                 "  Windows:     texcache-convert \"C:\\gtasa-1.0\" \"C:\\gtasa-texcache\"\n"
                 "  macOS/Linux: ./texcache-convert \"$HOME/gtasa-1.0\" \"$HOME/gtasa-texcache\"\n");
}

void PrintBriefUsage(FILE *out)
{
    std::fprintf(out,
                 "usage: texcache-convert [OPTIONS] GAME_DIR OUTPUT_DIR\n"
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
                 "GTA: San Andreas 3DS - Texture Cache Converter\n"
                 "\n"
                 "Usage:\n"
                 "  texcache-convert                              Guided interactive mode (recommended)\n"
                 "  texcache-convert GAME_DIR                     Quick mode (writes sibling <GAME_DIR>-texcache)\n"
                 "  texcache-convert [OPTIONS] GAME_DIR OUT_DIR   Convert PC textures into OUT_DIR/%s\n"
                 "\n",
                 TexCacheHost::CACHE_FILE);
    PrintConcreteExamples(out);
    std::fprintf(out,
                 "  One-folder:  texcache-convert \"C:\\gtasa-1.0\"\n"
                 "\n"
                 "Run 'texcache-convert' with no arguments for guided interactive mode (no syntax to memorize).\n"
                 "GAME_DIR is your downgraded PC 1.0 GTA San Andreas folder (containing 'models', 'data', and 'audio').\n"
                 "GAME_DIR is read-only and is never modified.\n"
                 "\n"
                 "Common options:\n"
                 "  -j, --jobs N       Worker threads (1-256, default: all CPU cores)\n"
                 "  --rebuild          Convert every entry, ignoring an existing %s\n"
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
                 TexCacheHost::CACHE_FILE);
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

void WarnIfLowDiskSpace(const TexCacheUi::ConsoleGuard &console, const std::string &outputDir)
{
    uint64_t freeBytes = 0;
    if (TexCacheHost::QueryFreeDiskBytes(outputDir, &freeBytes) && freeBytes < RECOMMENDED_FREE_BYTES) {
        TexCacheUi::PrintWarning(console, "Only " + TexCacheUi::FormatBytes(freeBytes) + " free at " +
                                              outputDir +
                                              " (at least 750 MiB is recommended for textures.cache).");
    }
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

    if (summary.cancelled || console.IsCancelled()) {
        TexCacheUi::PrintWarning(console, "Conversion cancelled. No partial textures.cache was saved.");
        return rc != 0 ? rc : 130;
    }
    if (rc == 0) {
        TexCacheUi::PrintCompletionSummary(console, summary, options.outputDirectory);
        return 0;
    }
    return rc;
}

}  // namespace

int main(int argc, char **argv)
{
    TexCacheUi::ConsoleGuard console;

    if (argc == 1) {
        if (!console.IsInteractive()) {
            PrintBriefUsage(stderr);
            return 2;
        }
        TexCacheHost::Options options;
        TexCacheUi::WizardStatus status = TexCacheUi::RunInteractiveWizard(console, &options);
        if (status == TexCacheUi::WizardStatus::Quit) {
            std::printf("\nCancelled.\n");
            console.PauseAlways("Press Enter to exit...");
            return console.IsCancelled() ? 130 : 0;
        }
        int rc = RunConversion(console, options, true, false);
        console.PauseAlways("Press Enter to exit...");
        return rc;
    }

    enum class CommandMode { Convert, Verify, Plan, Dump };
    CommandMode mode = CommandMode::Convert;
    bool modeExplicit = false;
    bool interactive = false;
    bool noProgress = false;
    bool jobsExplicit = false;
    bool rebuildExplicit = false;
    bool encoderExplicit = false;
    bool onlyExplicit = false;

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

    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (!optionsEnded && std::strcmp(arg, "--") == 0) {
            optionsEnded = true;
            continue;
        }
        if (optionsEnded || arg[0] != '-' || arg[1] == '\0') {
            positional.push_back(arg);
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
        if (std::strcmp(arg, "--rebuild") == 0) {
            options.rebuild = true;
            rebuildExplicit = true;
            continue;
        }
        if (std::strcmp(arg, "-j") == 0 || std::strcmp(arg, "--jobs") == 0) {
            if (i + 1 >= argc)
                return failUsage(std::string(arg) + " requires a worker thread count (1-256)");
            std::string err;
            if (!TexCacheUi::ParseJobsArgument(argv[++i], &options.jobs, &err))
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
            if (i + 1 >= argc)
                return failUsage("--encoder requires a setting name (medium, low, fast-worst, fast-none, fast-all)");
            std::string err;
            if (!ParseEncoderSetting(argv[++i], &options.encoder, &err))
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
            if (i + 1 >= argc)
                return failUsage("--only requires a source path (e.g. models/gta3.img)");
            options.only.push_back(argv[++i]);
            onlyExplicit = true;
            continue;
        }
        if (std::strncmp(arg, "--only=", 7) == 0) {
            if (arg[7] == '\0')
                return failUsage("--only requires a non-empty source path (e.g. models/gta3.img)");
            options.only.push_back(arg + 7);
            onlyExplicit = true;
            continue;
        }

        return failUsage(std::string("unknown option '") + arg + "'");
    }

    if (mode == CommandMode::Dump) {
        if (interactive || jobsExplicit || rebuildExplicit || encoderExplicit || onlyExplicit)
            return failUsage("--dump cannot be combined with conversion options");
        if (positional.size() != 5)
            return failUsage("--dump requires 5 arguments: GAME_DIR CACHE_DIR SECTION ENTRY PNG_DIR");
        return TexCacheHost::Dump(positional[0], positional[1], positional[2], positional[3], positional[4]);
    }

    if (mode == CommandMode::Plan) {
        if (interactive || jobsExplicit || rebuildExplicit || encoderExplicit || onlyExplicit)
            return failUsage("--plan cannot be combined with conversion options");
        if (positional.size() != 2)
            return failUsage("--plan requires 2 arguments: GAME_DIR CACHE_DIR");
        return TexCacheHost::Plan(positional[0], positional[1], stdout);
    }

    if (mode == CommandMode::Verify) {
        if (interactive || rebuildExplicit || encoderExplicit || onlyExplicit)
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
        if (console.IsCancelled()) {
            TexCacheUi::PrintWarning(console, "Verification cancelled.");
            return rc != 0 ? rc : 130;
        }
        return rc;
    }

    if (interactive) {
        if (!positional.empty())
            return failUsage("--interactive cannot be combined with folder path arguments");
        TexCacheUi::WizardStatus status = TexCacheUi::RunInteractiveWizard(console, &options);
        if (status == TexCacheUi::WizardStatus::Quit) {
            std::printf("\nCancelled.\n");
            console.PauseAlways("Press Enter to exit...");
            return console.IsCancelled() ? 130 : 0;
        }
        int rc = RunConversion(console, options, !noProgress, false);
        console.PauseAlways("Press Enter to exit...");
        return rc;
    }

    // One-argument quick and drag-and-drop mode picks a safe sibling output folder.
    if (positional.size() == 1) {
        std::string gamePath = TexCacheUi::ExpandHomePath(TexCacheUi::CleanUserPath(positional[0]));
        TexCacheHost::GameInspection insp = TexCacheHost::InspectGameDirectory(gamePath);
        if ((insp.status == TexCacheHost::GameStatus::Missing ||
             insp.status == TexCacheHost::GameStatus::NotDirectory ||
             insp.status == TexCacheHost::GameStatus::NotGameFolder) &&
            !insp.suggestedPath.empty()) {
            std::printf("Note: using detected game folder: %s\n", insp.suggestedPath.c_str());
            gamePath = insp.suggestedPath;
            insp = TexCacheHost::InspectGameDirectory(gamePath);
        }

        if (insp.status == TexCacheHost::GameStatus::Missing ||
            insp.status == TexCacheHost::GameStatus::NotDirectory ||
            insp.status == TexCacheHost::GameStatus::NotGameFolder) {
            std::string reason;
            if (insp.status == TexCacheHost::GameStatus::Missing) {
                reason = "folder not found: " + gamePath;
            } else if (insp.status == TexCacheHost::GameStatus::NotDirectory) {
                reason = "not a folder: " + gamePath;
            } else {
                reason = "not a GTA San Andreas folder (missing models/gta3.img): " + gamePath +
                         " - pick the folder containing 'models', 'data', and 'audio'";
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
            gamePath = insp.normalizedPath;

        if (insp.status == TexCacheHost::GameStatus::UnverifiedOrModified) {
            TexCacheUi::PrintWarning(
                console, "This folder does not match a clean PC 1.0 install (see docs/01-downgrade-pc-1.0.md).");
            if (!insp.detail.empty())
                std::printf("  Details: %s\n", insp.detail.c_str());
        }

        std::string outDir = TexCacheUi::DefaultSiblingOutput(gamePath);
        WarnIfLowDiskSpace(console, outDir);

        options.gameDirectory = gamePath;
        options.outputDirectory = outDir;
        int rc = RunConversion(console, options, !noProgress, true);
        console.PauseIfStandalone("Press Enter to close...");
        return rc;
    }

    if (positional.size() == 2) {
        std::string gamePath = positional[0];
        bool stripped = false;
        std::string outDir = TexCacheHost::NormalizeOutputDirectory(positional[1], &stripped);
        if (stripped)
            std::printf("Note: stripped filename; output folder is %s\n", outDir.c_str());
        if (outDir.empty())
            outDir = positional[1];

        WarnIfLowDiskSpace(console, outDir);

        options.gameDirectory = gamePath;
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
            "expected GAME_DIR and OUTPUT_DIR (or pass '-i' / run with no arguments for guided interactive mode)");
    }

    return failUsage("expected GAME_DIR and OUTPUT_DIR, got " + std::to_string(positional.size()) +
                     " paths (tip: quote paths with spaces and avoid trailing \\ before \")");
}
