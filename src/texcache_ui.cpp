#include "texcache_ui.h"
#include "utf8_path.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <functional>
#include <thread>
#include <unordered_set>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#ifndef ENABLE_VIRTUAL_TERMINAL_PROCESSING
#define ENABLE_VIRTUAL_TERMINAL_PROCESSING 0x0004
#endif
#ifndef ENABLE_QUICK_EDIT_MODE
#define ENABLE_QUICK_EDIT_MODE 0x0040
#endif
#ifndef ENABLE_EXTENDED_FLAGS
#define ENABLE_EXTENDED_FLAGS 0x0080
#endif
#ifndef KEY_WOW64_32KEY
#define KEY_WOW64_32KEY 0x0200
#endif
#ifndef KEY_WOW64_64KEY
#define KEY_WOW64_64KEY 0x0100
#endif
#ifndef DRIVE_REMOVABLE
#define DRIVE_REMOVABLE 2
#endif
#ifndef DRIVE_FIXED
#define DRIVE_FIXED 3
#endif
#ifndef CTRL_C_EVENT
#define CTRL_C_EVENT 0
#endif
#ifndef CTRL_BREAK_EVENT
#define CTRL_BREAK_EVENT 1
#endif
#ifndef CTRL_CLOSE_EVENT
#define CTRL_CLOSE_EVENT 2
#endif
#ifndef CP_UTF8
#define CP_UTF8 65001
#endif
#else
#include <signal.h>
#include <sys/ioctl.h>
#include <unistd.h>
#endif

namespace TexCacheUi {

namespace {

namespace fs = std::filesystem;

constexpr uint64_t RECOMMENDED_FREE_BYTES = 750ULL * 1024ULL * 1024ULL;
constexpr uint64_t RECOMMENDED_PS2_FREE_BYTES = 3584ULL * 1024ULL * 1024ULL;
constexpr uint64_t RECOMMENDED_PC_SD_FREE_BYTES = 5632ULL * 1024ULL * 1024ULL;
constexpr unsigned MAX_JOBS = 256;
constexpr size_t MAX_SCAN_ENTRIES = 512;

std::atomic<bool> g_cancelRequested(false);
std::atomic<int> g_cancelSignalCount(0);
static_assert(std::atomic<bool>::is_always_lock_free,
              "g_cancelRequested must be lock-free for signal safety");
static_assert(std::atomic<int>::is_always_lock_free,
              "g_cancelSignalCount must be lock-free for signal safety");

#ifndef _WIN32
struct sigaction g_prevSigInt;
#endif

char PlatformSep()
{
#ifdef _WIN32
    return '\\';
#else
    return '/';
#endif
}

std::string ToLowerAscii(const std::string &text)
{
    std::string out = text;
    for (char &c : out)
        c = (char)std::tolower((unsigned char)c);
    return out;
}

bool EqualsNoCase(const std::string &a, const std::string &b)
{
    if (a.size() != b.size())
        return false;
    for (size_t i = 0; i < a.size(); i++) {
        if (std::tolower((unsigned char)a[i]) != std::tolower((unsigned char)b[i]))
            return false;
    }
    return true;
}

bool IsAsciiSpace(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

std::string TrimAscii(const std::string &text)
{
    size_t start = 0;
    while (start < text.size() && IsAsciiSpace(text[start]))
        start++;
    size_t end = text.size();
    while (end > start && IsAsciiSpace(text[end - 1]))
        end--;
    return text.substr(start, end - start);
}

bool IsWindowsDrivePrefix(const std::string &s)
{
    return s.size() >= 2 && std::isalpha((unsigned char)s[0]) && s[1] == ':';
}

bool IsUncPrefix(const std::string &s)
{
    return s.size() >= 2 && s[0] == '\\' && s[1] == '\\';
}

std::string StripTrailingSeparators(std::string s)
{
    while (s.size() > 1 && (s.back() == '/' || s.back() == '\\')) {
        if (s.size() == 3 && IsWindowsDrivePrefix(s))
            break;
        if (s.size() == 2 && IsUncPrefix(s))
            break;
        s.pop_back();
    }
    return s;
}

std::string JoinPath(const std::string &base, const std::string &child)
{
    if (base.empty())
        return child;
    if (child.empty())
        return base;
    char sep = (base.find('\\') != std::string::npos) ? '\\' : PlatformSep();
    if (base.back() == '/' || base.back() == '\\')
        return base + child;
    return base + sep + child;
}

std::string PathToStringNoThrow(const fs::path &p)
{
    std::string out;
    return PathUtil::PathToUtf8NoThrow(p, &out) ? out : std::string();
}

std::string DedupeKeyForPath(const std::string &path)
{
    std::string key;
    try {
        std::error_code ec;
        fs::path p = PathUtil::PathFromUtf8(path);
        fs::path resolved = fs::weakly_canonical(p, ec);
        key = ec ? PathToStringNoThrow(p.lexically_normal()) : PathToStringNoThrow(resolved);
        if (key.empty())
            key = path;
    } catch (...) {
        key = path;
    }
    key = StripTrailingSeparators(key);
#ifdef _WIN32
    key = ToLowerAscii(key);
#else
    if (IsWindowsDrivePrefix(key))
        key = ToLowerAscii(key);
#endif
    return key;
}

bool ReadLineFromStdin(std::string *out)
{
    out->clear();
#ifdef _WIN32
    HANDLE hIn = GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode = 0;
    if (hIn != nullptr && hIn != INVALID_HANDLE_VALUE && GetConsoleMode(hIn, &mode) != 0) {
        std::wstring wideLine;
        wchar_t wbuf[256];
        for (;;) {
            DWORD readCount = 0;
            if (!ReadConsoleW(hIn, wbuf, (DWORD)(sizeof(wbuf) / sizeof(wbuf[0])), &readCount, nullptr) ||
                readCount == 0) {
                if (wideLine.empty())
                    return false;
                break;
            }
            wideLine.append(wbuf, wbuf + readCount);
            if (wideLine.find(L'\n') != std::wstring::npos)
                break;
        }
        while (!wideLine.empty() && (wideLine.back() == L'\n' || wideLine.back() == L'\r'))
            wideLine.pop_back();
        return PathUtil::WideToUtf8(wideLine, out);
    }
#endif
    char buf[512];
    bool readAny = false;
    for (;;) {
        if (!std::fgets(buf, sizeof(buf), stdin)) {
            if (!readAny)
                return false;
            break;
        }
        readAny = true;
        out->append(buf);
        if (!out->empty() && out->back() == '\n')
            break;
    }
    while (!out->empty() && (out->back() == '\n' || out->back() == '\r'))
        out->pop_back();
    return true;
}

std::string ReadSmallFile(const std::string &path, size_t maxBytes)
{
    FILE *fp = PathUtil::OpenFileUtf8(path, "rb");
    if (!fp)
        return std::string();
    std::string content;
    char buffer[4096];
    while (content.size() < maxBytes) {
        size_t wanted = std::min(sizeof(buffer), maxBytes - content.size());
        size_t got = std::fread(buffer, 1, wanted, fp);
        if (got == 0)
            break;
        content.append(buffer, got);
        if (got < wanted)
            break;
    }
    const bool failed = std::ferror(fp) != 0;
    std::fclose(fp);
    return failed ? std::string() : content;
}

bool IsAllDigits(const std::string &s)
{
    if (s.empty())
        return false;
    for (char c : s) {
        if (!std::isdigit((unsigned char)c))
            return false;
    }
    return true;
}

bool LooksLikePathValue(const std::string &s)
{
    return s.find('/') != std::string::npos || s.find('\\') != std::string::npos || IsWindowsDrivePrefix(s);
}

bool ContainsGameKeyword(const std::string &name)
{
    std::string lower = ToLowerAscii(name);
    return lower.find("gta") != std::string::npos || lower.find("san") != std::string::npos ||
           lower.find("sa") != std::string::npos;
}

bool HasDirectGta3Img(const fs::path &dir)
{
    static const char *const kModelsNames[] = {"models", "MODELS", "Models"};
    static const char *const kImgNames[] = {"gta3.img", "GTA3.IMG", "gta3.IMG", "Gta3.img"};
    std::error_code ec;
    for (const char *models : kModelsNames) {
        fs::path modelsPath = dir / models;
        if (!fs::is_directory(modelsPath, ec) || ec)
            continue;
        for (const char *img : kImgNames) {
            if (fs::is_regular_file(modelsPath / img, ec) && !ec)
                return true;
        }
    }
    return false;
}

bool IsSdCardRoot(const fs::path &root)
{
    std::error_code ec;
    if (fs::is_directory(root / "3ds" / "gtasa", ec) && !ec)
        return true;
    if (fs::is_directory(root / "3ds", ec) && !ec)
        return true;
    if (fs::is_directory(root / "3DS", ec) && !ec)
        return true;
    if (fs::is_directory(root / "Nintendo 3DS", ec) && !ec)
        return true;
    return false;
}

bool IsDirectoryNoThrow(const fs::path &p)
{
    std::error_code ec;
    return fs::is_directory(p, ec) && !ec;
}

bool IsDirectoryNoThrow(const std::string &p)
{
    return !p.empty() && IsDirectoryNoThrow(PathUtil::PathFromUtf8(p));
}

bool IsRegularFileNoThrow(const fs::path &p)
{
    std::error_code ec;
    return fs::is_regular_file(p, ec) && !ec;
}

bool IsRegularFileNoThrow(const std::string &p)
{
    return !p.empty() && IsRegularFileNoThrow(PathUtil::PathFromUtf8(p));
}

std::string SanitizeLabel(const std::string &raw)
{
    std::string out;
    out.reserve(raw.size());
    for (unsigned char c : raw) {
        if (c >= 0x20 && c <= 0x7e)
            out.push_back((char)c);
        else if (c == '\t')
            out.push_back(' ');
    }
    return TrimAscii(out);
}

std::string TruncateTail(const std::string &text, size_t maxCols)
{
    if (text.size() <= maxCols)
        return text;
    if (maxCols <= 3)
        return text.substr(0, maxCols);
    return text.substr(0, maxCols - 3) + "...";
}

#ifdef _WIN32

// Suppresses OS "no disk in drive" modal popups while probing removable media.
class ErrorModeGuard {
public:
    ErrorModeGuard()
    {
        previous_ = SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX);
    }
    ~ErrorModeGuard() { SetErrorMode(previous_); }

private:
    UINT previous_ = 0;
};

BOOL WINAPI WindowsCtrlHandler(DWORD ctrlType)
{
    if (ctrlType == CTRL_C_EVENT || ctrlType == CTRL_BREAK_EVENT || ctrlType == CTRL_CLOSE_EVENT) {
        g_cancelRequested.store(true, std::memory_order_relaxed);
        int count = g_cancelSignalCount.fetch_add(1, std::memory_order_relaxed);
        return count == 0 ? TRUE : FALSE;
    }
    return FALSE;
}

std::string ReadRegistryStringView(HKEY root, const char *subkey, const char *valueName, REGSAM viewFlag)
{
    std::wstring wideSubkey, wideValue;
    if (!PathUtil::Utf8ToWide(subkey ? subkey : "", &wideSubkey) ||
        !PathUtil::Utf8ToWide(valueName ? valueName : "", &wideValue)) {
        return std::string();
    }
    HKEY key = nullptr;
    if (RegOpenKeyExW(root, wideSubkey.c_str(), 0, KEY_READ | viewFlag, &key) != ERROR_SUCCESS)
        return std::string();
    DWORD type = 0;
    DWORD bytes = 0;
    LSTATUS status = RegQueryValueExW(key, wideValue.c_str(), nullptr, &type, nullptr, &bytes);
    if (status != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ) || bytes == 0 || bytes > 65536) {
        RegCloseKey(key);
        return std::string();
    }
    std::wstring raw((bytes + sizeof(wchar_t) - 1) / sizeof(wchar_t), L'\0');
    status = RegQueryValueExW(key, wideValue.c_str(), nullptr, &type, reinterpret_cast<LPBYTE>(&raw[0]), &bytes);
    RegCloseKey(key);
    if (status != ERROR_SUCCESS)
        return std::string();
    raw.resize(bytes / sizeof(wchar_t));
    size_t nul = raw.find(L'\0');
    if (nul != std::wstring::npos)
        raw.resize(nul);
    if (type == REG_EXPAND_SZ && !raw.empty()) {
        wchar_t expanded[4096];
        DWORD n = ExpandEnvironmentStringsW(raw.c_str(), expanded, (DWORD)(sizeof(expanded) / sizeof(expanded[0])));
        if (n > 0 && n <= (DWORD)(sizeof(expanded) / sizeof(expanded[0])))
            raw.assign(expanded);
    }
    std::string utf8;
    if (!PathUtil::WideToUtf8(raw, &utf8))
        return std::string();
    return CleanUserPath(utf8);
}

std::vector<std::string> ReadRegistryStrings(HKEY root, const char *subkey, const char *valueName)
{
    std::vector<std::string> results;
    std::unordered_set<std::string> seen;
    const REGSAM views[] = {0, KEY_WOW64_32KEY, KEY_WOW64_64KEY};
    for (REGSAM view : views) {
        std::string val = ReadRegistryStringView(root, subkey, valueName, view);
        if (val.empty())
            continue;
        std::string key = ToLowerAscii(val);
        if (seen.insert(key).second)
            results.push_back(val);
    }
    return results;
}

std::string GetEnvString(const char *name)
{
    std::wstring wideName;
    if (!name || !PathUtil::Utf8ToWide(name, &wideName))
        return std::string();
    DWORD needed = GetEnvironmentVariableW(wideName.c_str(), nullptr, 0);
    if (needed == 0 || needed > 32768)
        return std::string();
    std::wstring buf(needed, L'\0');
    DWORD len = GetEnvironmentVariableW(wideName.c_str(), &buf[0], needed);
    if (len == 0 || len >= needed)
        return std::string();
    buf.resize(len);
    std::string utf8;
    return PathUtil::WideToUtf8(buf, &utf8) ? utf8 : std::string();
}

#else

void PosixSigIntHandler(int sig)
{
    g_cancelRequested.store(true, std::memory_order_relaxed);
    int count = g_cancelSignalCount.fetch_add(1, std::memory_order_relaxed);
    if (count >= 1) {
        struct sigaction dfl = {};
        dfl.sa_handler = SIG_DFL;
        sigemptyset(&dfl.sa_mask);
        sigaction(sig, &dfl, nullptr);
        raise(sig);
    }
}

std::string GetEnvString(const char *name)
{
    const char *val = std::getenv(name);
    return val ? std::string(val) : std::string();
}

#endif

void ProbeSteamRoot(const std::string &steamRoot,
                    const std::function<void(const std::string &, const std::string &)> &probeGame)
{
    if (steamRoot.empty() || !IsDirectoryNoThrow(steamRoot))
        return;
    std::string steamApps = JoinPath(steamRoot, "steamapps");
    probeGame(JoinPath(JoinPath(steamApps, "common"), "Grand Theft Auto San Andreas"), "Steam library");

    std::string vdfText = ReadSmallFile(JoinPath(steamApps, "libraryfolders.vdf"), 4 * 1024 * 1024);
    if (vdfText.empty())
        return;
    std::vector<std::string> libs = ParseSteamLibraryFoldersVdf(vdfText);
    for (const std::string &lib : libs) {
        std::string candidate =
            JoinPath(JoinPath(JoinPath(lib, "steamapps"), "common"), "Grand Theft Auto San Andreas");
        probeGame(candidate, "Steam library");
    }
}

void ProbeDirectChildren(const std::string &parentDir, const std::string &source, bool filterByName,
                         std::unordered_set<std::string> *visitedParents,
                         const std::function<void(const std::string &, const std::string &)> &probeGame)
{
    if (parentDir.empty() || !IsDirectoryNoThrow(parentDir))
        return;
    std::string parentKey = DedupeKeyForPath(parentDir);
    if (!visitedParents->insert(parentKey).second)
        return;

    std::error_code ec;
    size_t count = 0;
    for (fs::directory_iterator it(PathUtil::PathFromUtf8(parentDir), fs::directory_options::skip_permission_denied, ec);
         !ec && it != fs::directory_iterator(); it.increment(ec)) {
        if (++count > MAX_SCAN_ENTRIES)
            break;
        std::error_code typeEc;
        if (!it->is_directory(typeEc) || typeEc)
            continue;
        fs::path child = it->path();
        if (filterByName) {
            std::string name = PathToStringNoThrow(child.filename());
            if ((name.empty() || !ContainsGameKeyword(name)) && !HasDirectGta3Img(child))
                continue;
        }
        std::string childPath = PathToStringNoThrow(child);
        if (!childPath.empty())
            probeGame(childPath, source);
    }
}

std::vector<std::string> PathComponentsForCompare(const std::string &rawPath)
{
    std::vector<std::string> parts;
    try {
        std::error_code ec;
        fs::path p = PathUtil::PathFromUtf8(rawPath);
        fs::path norm = fs::weakly_canonical(p, ec);
        if (ec)
            norm = p.lexically_normal();
        for (const fs::path &part : norm) {
            std::string s = PathToStringNoThrow(part);
            if (s.empty() || s == ".")
                continue;
            if (s == "/" || s == "\\")
                s = "/";
#ifdef _WIN32
            s = ToLowerAscii(s);
#endif
            parts.push_back(s);
        }
    } catch (...) {
        parts.clear();
    }
    return parts;
}

}  // namespace

std::string CleanUserPath(const std::string &raw)
{
    std::string s = TrimAscii(raw);
    if (s.empty())
        return s;

    // Strip the PowerShell call operator inserted by Explorer drag-and-drop.
    if (s.size() >= 2 && s[0] == '&' && (s[1] == ' ' || s[1] == '\t')) {
        s = TrimAscii(s.substr(1));
        if (s.empty())
            return s;
    }

    bool wasQuoted = false;
    if (s.size() >= 2 &&
        ((s.front() == '"' && s.back() == '"') || (s.front() == '\'' && s.back() == '\''))) {
        s = s.substr(1, s.size() - 2);
        wasQuoted = true;
    }
    if (s.empty())
        return s;

    bool isWinPath = IsWindowsDrivePrefix(s) || IsUncPrefix(s);
    if (!wasQuoted && !isWinPath) {
        bool hasForwardSlash = (s.find('/') != std::string::npos);
        std::string unescaped;
        unescaped.reserve(s.size());
        for (size_t i = 0; i < s.size(); i++) {
            if (s[i] == '\\' && i + 1 < s.size()) {
                char next = s[i + 1];
                bool shellEscaped = (next == ' ' || next == '(' || next == ')' || next == '\'' ||
                                     next == '"' || next == '&' || next == ';' || next == '[' ||
                                     next == ']' || (next == '\\' && hasForwardSlash));
                if (shellEscaped) {
                    unescaped.push_back(next);
                    i++;
                    continue;
                }
            }
            unescaped.push_back(s[i]);
        }
        s = std::move(unescaped);
    }

    return StripTrailingSeparators(s);
}

std::string ExpandHomePath(const std::string &path)
{
#ifndef _WIN32
    if (path == "~" || (path.size() >= 2 && path[0] == '~' && path[1] == '/')) {
        std::string home = GetEnvString("HOME");
        if (!home.empty()) {
            home = StripTrailingSeparators(home);
            if (path.size() == 1)
                return home;
            return home + path.substr(1);
        }
    }
#endif
    return path;
}

std::string CurrentWorkingDirectory()
{
    std::error_code ec;
    fs::path cwd = fs::current_path(ec);
    return ec ? std::string() : PathToStringNoThrow(cwd);
}

std::vector<std::string> ParseSteamLibraryFoldersVdf(const std::string &vdfText)
{
    enum class TokKind { LBrace, RBrace, String };
    struct Token {
        TokKind kind;
        std::string value;
    };

    std::vector<Token> tokens;
    size_t i = 0;
    if (vdfText.size() >= 3 && (unsigned char)vdfText[0] == 0xef &&
        (unsigned char)vdfText[1] == 0xbb && (unsigned char)vdfText[2] == 0xbf) {
        i = 3;
    }

    while (i < vdfText.size()) {
        char c = vdfText[i];
        if (IsAsciiSpace(c)) {
            i++;
            continue;
        }
        if (c == '/' && i + 1 < vdfText.size() && vdfText[i + 1] == '/') {
            i += 2;
            while (i < vdfText.size() && vdfText[i] != '\n')
                i++;
            continue;
        }
        if (c == '{') {
            tokens.push_back({TokKind::LBrace, {}});
            i++;
            continue;
        }
        if (c == '}') {
            tokens.push_back({TokKind::RBrace, {}});
            i++;
            continue;
        }
        if (c == '"') {
            i++;
            std::string val;
            while (i < vdfText.size() && vdfText[i] != '"') {
                if (vdfText[i] == '\\' && i + 1 < vdfText.size()) {
                    char next = vdfText[i + 1];
                    if (next == '\\' || next == '"') {
                        val.push_back(next);
                        i += 2;
                        continue;
                    }
                    if (next == 't') {
                        val.push_back('\t');
                        i += 2;
                        continue;
                    }
                    if (next == 'n') {
                        val.push_back('\n');
                        i += 2;
                        continue;
                    }
                }
                val.push_back(vdfText[i++]);
            }
            if (i < vdfText.size() && vdfText[i] == '"')
                i++;
            tokens.push_back({TokKind::String, std::move(val)});
            continue;
        }
        i++;
    }

    std::vector<std::string> paths;
    std::unordered_set<std::string> seen;
    auto addPath = [&](const std::string &raw) {
        std::string cleaned = StripTrailingSeparators(TrimAscii(raw));
        if (cleaned.empty())
            return;
        std::string key = cleaned;
#ifdef _WIN32
        key = ToLowerAscii(key);
#else
        if (IsWindowsDrivePrefix(key))
            key = ToLowerAscii(key);
#endif
        if (seen.insert(key).second)
            paths.push_back(cleaned);
    };

    int depth = 0;
    for (size_t t = 0; t < tokens.size();) {
        if (tokens[t].kind == TokKind::LBrace) {
            depth++;
            t++;
        } else if (tokens[t].kind == TokKind::RBrace) {
            if (depth > 0)
                depth--;
            t++;
        } else if (tokens[t].kind == TokKind::String) {
            if (t + 1 < tokens.size() && tokens[t + 1].kind == TokKind::LBrace) {
                t++;
            } else if (t + 1 < tokens.size() && tokens[t + 1].kind == TokKind::String) {
                const std::string &key = tokens[t].value;
                const std::string &val = tokens[t + 1].value;
                if (EqualsNoCase(key, "path")) {
                    addPath(val);
                } else if (depth == 1 && IsAllDigits(key) && LooksLikePathValue(val)) {
                    addPath(val);
                }
                t += 2;
            } else {
                t++;
            }
        }
    }
    return paths;
}

std::string DefaultSiblingOutput(const std::string &gameDir)
{
    std::string cleaned = CleanUserPath(gameDir);
    if (cleaned.empty())
        return "./gtasa-texcache";

    char sep = (cleaned.find('\\') != std::string::npos) ? '\\' : '/';
    size_t pos = cleaned.find_last_of("/\\");
    if (pos == std::string::npos) {
        if (cleaned == "." || cleaned == ".." || (cleaned.size() == 2 && IsWindowsDrivePrefix(cleaned)))
            return "./gtasa-texcache";
        return "./" + cleaned + "-texcache";
    }

    std::string parent = cleaned.substr(0, pos);
    std::string base = cleaned.substr(pos + 1);
    if (base.empty() || base == "." || base == "..")
        return "./gtasa-texcache";
    if (parent.empty())
        return std::string(1, sep) + base + "-texcache";
    return parent + sep + base + "-texcache";
}

std::string DefaultPs2Output(const std::string &isoPath)
{
    std::string cleaned = CleanUserPath(isoPath);
    if (cleaned.empty())
        return "./gtasa-ps2";

    char sep = (cleaned.find('\\') != std::string::npos) ? '\\' : '/';
    size_t pos = cleaned.find_last_of("/\\");
    if (pos == std::string::npos)
        return "./gtasa-ps2";

    std::string parent = cleaned.substr(0, pos);
    if (parent.empty())
        return std::string(1, sep) + "gtasa-ps2";
    return parent + sep + "gtasa-ps2";
}

std::string DefaultPcSdOutput(const std::string &gameDir)
{
    std::string cleaned = CleanUserPath(gameDir);
    if (cleaned.empty())
        return "./gtasa-3ds";

    char sep = (cleaned.find('\\') != std::string::npos) ? '\\' : '/';
    size_t pos = cleaned.find_last_of("/\\");
    if (pos == std::string::npos) {
        if (cleaned == "." || cleaned == ".." || (cleaned.size() == 2 && IsWindowsDrivePrefix(cleaned)))
            return "./gtasa-3ds";
        return "./" + cleaned + "-3ds";
    }

    std::string parent = cleaned.substr(0, pos);
    std::string base = cleaned.substr(pos + 1);
    if (base.empty() || base == "." || base == "..")
        return "./gtasa-3ds";
    if (parent.empty())
        return std::string(1, sep) + base + "-3ds";
    return parent + sep + base + "-3ds";
}

bool IsPathInsideOrEqual(const std::string &childPath, const std::string &parentDir)
{
    if (childPath.empty() || parentDir.empty())
        return false;
    std::error_code ec;
    const fs::path childFs = PathUtil::PathFromUtf8(childPath);
    const fs::path parentFs = PathUtil::PathFromUtf8(parentDir);
    if (fs::exists(childFs, ec) && !ec && fs::exists(parentFs, ec) && !ec) {
        if (fs::equivalent(childFs, parentFs, ec) && !ec)
            return true;
    }
    std::vector<std::string> childParts = PathComponentsForCompare(childPath);
    std::vector<std::string> parentParts = PathComponentsForCompare(parentDir);
    if (parentParts.empty() || childParts.size() < parentParts.size())
        return false;
    for (size_t i = 0; i < parentParts.size(); i++) {
        if (childParts[i] != parentParts[i])
            return false;
    }
    return true;
}

std::vector<std::string> DiscoverSdCardRoots()
{
    std::vector<std::string> roots;
    std::unordered_set<std::string> seen;

    auto maybeAdd = [&](const fs::path &rootPath) {
        if (!IsSdCardRoot(rootPath))
            return;
        std::string s = PathToStringNoThrow(rootPath);
        if (s.empty())
            return;
        std::string key = DedupeKeyForPath(s);
        if (seen.insert(key).second)
            roots.push_back(s);
    };

#ifdef _WIN32
    ErrorModeGuard errorMode;
    DWORD mask = GetLogicalDrives();
    for (wchar_t letter = L'C'; letter <= L'Z'; letter++) {
        if ((mask & (1u << (letter - L'A'))) == 0)
            continue;
        wchar_t root[4] = {letter, L':', L'\\', L'\0'};
        if (GetDriveTypeW(root) != DRIVE_REMOVABLE)
            continue;
        wchar_t volName[MAX_PATH] = {0};
        if (!GetVolumeInformationW(root, volName, (DWORD)MAX_PATH, nullptr, nullptr, nullptr, nullptr, 0))
            continue;
        maybeAdd(fs::path(root));
    }
#elif defined(__APPLE__)
    std::error_code rootEc;
    fs::path rootCanonical = fs::weakly_canonical(fs::path("/"), rootEc);
    std::error_code ec;
    for (fs::directory_iterator it("/Volumes", fs::directory_options::skip_permission_denied, ec);
         !ec && it != fs::directory_iterator(); it.increment(ec)) {
        std::error_code volEc;
        fs::path vol = it->path();
        fs::path resolved = fs::weakly_canonical(vol, volEc);
        if (!rootEc && !volEc && resolved == rootCanonical)
            continue;
        if (IsDirectoryNoThrow(vol))
            maybeAdd(vol);
    }
#else
    std::vector<std::string> mountBases;
    std::string user = GetEnvString("USER");
    if (!user.empty()) {
        mountBases.push_back("/media/" + user);
        mountBases.push_back("/run/media/" + user);
    }
    mountBases.push_back("/media");
    mountBases.push_back("/mnt");

    for (const std::string &base : mountBases) {
        if (!IsDirectoryNoThrow(base))
            continue;
        std::error_code ec;
        for (fs::directory_iterator it(base, fs::directory_options::skip_permission_denied, ec);
             !ec && it != fs::directory_iterator(); it.increment(ec)) {
            if (IsDirectoryNoThrow(it->path()))
                maybeAdd(it->path());
        }
    }
#endif
    return roots;
}

std::vector<PathCandidate> DiscoverGameCandidates(const std::string &cwd,
                                                  const std::atomic<bool> *cancel)
{
    std::vector<PathCandidate> found;
    std::unordered_set<std::string> seenGameKeys;
    std::unordered_set<std::string> visitedParents;

    auto isCancelled = [&]() -> bool {
        return cancel && cancel->load(std::memory_order_relaxed);
    };

    auto probeGame = [&](const std::string &rawPath, const std::string &source) {
        if (isCancelled())
            return;
        std::string cleaned = CleanUserPath(rawPath);
        if (cleaned.empty() || !IsDirectoryNoThrow(cleaned))
            return;
        std::string preKey = DedupeKeyForPath(cleaned);
        if (seenGameKeys.count(preKey) > 0)
            return;

        TexCacheHost::GameInspection insp = TexCacheHost::InspectGameDirectory(cleaned);
        if (!insp.hasGta3Img ||
            (insp.status != TexCacheHost::GameStatus::CleanPC10 &&
             insp.status != TexCacheHost::GameStatus::UnverifiedOrModified)) {
            return;
        }
        std::string resolved = insp.normalizedPath.empty() ? cleaned : insp.normalizedPath;
        std::string finalKey = DedupeKeyForPath(resolved);
        seenGameKeys.insert(preKey);
        if (!seenGameKeys.insert(finalKey).second && finalKey != preKey)
            return;

        PathCandidate cand;
        cand.path = resolved;
        cand.source = source;
        cand.inspection = std::move(insp);
        if (cand.inspection.status == TexCacheHost::GameStatus::CleanPC10) {
            cand.pcEdition = PcDowngrade::Edition10;
        } else {
            PcDowngrade::EditionResult edRes;
            std::string edErr;
            if (PcDowngrade::DetectEdition(resolved, &edRes, &edErr, 0, nullptr, cancel))
                cand.pcEdition = edRes.edition;
        }
        if (isCancelled())
            return;
        found.push_back(std::move(cand));
    };

    auto probeIsoDir = [&](const std::string &dirPath, const std::string &source) {
        if (isCancelled() || dirPath.empty() || !IsDirectoryNoThrow(dirPath))
            return;
        std::error_code ec;
        size_t count = 0;
        for (fs::directory_iterator it(PathUtil::PathFromUtf8(dirPath),
                                       fs::directory_options::skip_permission_denied, ec);
             !ec && it != fs::directory_iterator(); it.increment(ec)) {
            if (isCancelled() || ++count > MAX_SCAN_ENTRIES)
                break;
            std::error_code typeEc;
            if (!it->is_regular_file(typeEc) || typeEc)
                continue;
            std::string filePath = PathToStringNoThrow(it->path());
            if (filePath.size() < 4)
                continue;
            std::string lowerExt = ToLowerAscii(filePath.substr(filePath.size() - 4));
            if (lowerExt != ".iso")
                continue;
            std::string key = DedupeKeyForPath(filePath);
            if (!seenGameKeys.insert(key).second)
                continue;
            Ps2::DiscInfo discInfo;
            std::string discErr;
            if (!Ps2::IdentifyDisc(filePath, &discInfo, &discErr))
                continue;
            if (!Ps2::IsAcceptedSerial(discInfo.serial))
                continue;
            PathCandidate cand;
            cand.path = filePath;
            cand.source = source;
            cand.isIso = true;
            cand.ps2Disc = std::move(discInfo);
            found.push_back(std::move(cand));
        }
    };

    if (!cwd.empty()) {
        probeGame(cwd, "Current folder");
        probeIsoDir(cwd, "Current folder");
        probeIsoDir(JoinPath(cwd, "ps2"), "Subfolder");
        fs::path cwdPath = PathUtil::PathFromUtf8(cwd);
        fs::path parent = cwdPath.parent_path();
        if (!parent.empty() && parent != cwdPath) {
            std::string parentStr = PathToStringNoThrow(parent);
            if (!parentStr.empty())
                probeGame(parentStr, "Parent folder");
        }
        ProbeDirectChildren(cwd, "Subfolder", false, &visitedParents, probeGame);
    }

#ifdef _WIN32
    ErrorModeGuard errorMode;

    for (const std::string &p : ReadRegistryStrings(
             HKEY_LOCAL_MACHINE, "SOFTWARE\\Rockstar Games\\Grand Theft Auto San Andreas", "InstallFolder")) {
        probeGame(p, "Windows Registry (Rockstar)");
    }
    for (const std::string &exe : ReadRegistryStrings(
             HKEY_LOCAL_MACHINE, "SOFTWARE\\Rockstar Games\\GTA San Andreas\\Installation", "ExePath")) {
        std::string parentStr = PathToStringNoThrow(PathUtil::PathFromUtf8(exe).parent_path());
        if (!parentStr.empty())
            probeGame(parentStr, "Windows Registry (Rockstar)");
    }
    for (const std::string &p : ReadRegistryStrings(
             HKEY_LOCAL_MACHINE,
             "SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\Steam App 12120", "InstallLocation")) {
        probeGame(p, "Windows Registry (Steam)");
    }

    std::unordered_set<std::string> probedSteam;
    auto maybeProbeSteam = [&](const std::string &root) {
        if (root.empty())
            return;
        std::string key = ToLowerAscii(StripTrailingSeparators(root));
        if (probedSteam.insert(key).second)
            ProbeSteamRoot(root, probeGame);
    };
    for (const std::string &s : ReadRegistryStrings(HKEY_LOCAL_MACHINE, "SOFTWARE\\Valve\\Steam", "InstallPath"))
        maybeProbeSteam(s);
    for (const std::string &s : ReadRegistryStrings(HKEY_CURRENT_USER, "Software\\Valve\\Steam", "SteamPath"))
        maybeProbeSteam(s);
    maybeProbeSteam("C:\\Program Files (x86)\\Steam");
    maybeProbeSteam("C:\\Program Files\\Steam");

    probeGame("C:\\gtasa-1.0", "Common folder");
    probeGame("C:\\gtasa", "Common folder");
    probeGame("C:\\GTA San Andreas", "Common folder");
    ProbeDirectChildren("C:\\Games", "C:\\Games", false, &visitedParents, probeGame);
    if (GetDriveTypeW(L"D:\\") == DRIVE_FIXED) {
        probeGame("D:\\gtasa-1.0", "Common folder");
        probeGame("D:\\gtasa", "Common folder");
        ProbeDirectChildren("D:\\Games", "D:\\Games", false, &visitedParents, probeGame);
    }

    std::string userProfile = GetEnvString("USERPROFILE");
    if (!userProfile.empty()) {
        ProbeDirectChildren(JoinPath(userProfile, "Desktop"), "Desktop", true, &visitedParents, probeGame);
        ProbeDirectChildren(JoinPath(userProfile, "Downloads"), "Downloads", true, &visitedParents, probeGame);
        ProbeDirectChildren(JoinPath(userProfile, "Documents"), "Documents", true, &visitedParents, probeGame);
    }
#else
    std::string home = GetEnvString("HOME");
    if (!home.empty()) {
        probeGame(JoinPath(home, "gtasa-1.0"), "Home folder");
        probeGame(JoinPath(home, "gtasa"), "Home folder");
        probeGame(JoinPath(home, "GTA San Andreas"), "Home folder");
        ProbeDirectChildren(JoinPath(home, "Desktop"), "Desktop", true, &visitedParents, probeGame);
        ProbeDirectChildren(JoinPath(home, "Downloads"), "Downloads", true, &visitedParents, probeGame);
        ProbeDirectChildren(JoinPath(home, "Documents"), "Documents", true, &visitedParents, probeGame);
        ProbeDirectChildren(JoinPath(home, "Games"), "Games", true, &visitedParents, probeGame);

        ProbeSteamRoot(JoinPath(home, ".local/share/Steam"), probeGame);
        ProbeSteamRoot(JoinPath(home, ".steam/steam"), probeGame);
        ProbeSteamRoot(JoinPath(home, "Library/Application Support/Steam"), probeGame);
    }

#ifdef __APPLE__
    std::error_code rootEc;
    fs::path rootCanonical = fs::weakly_canonical(fs::path("/"), rootEc);
    std::error_code ec;
    for (fs::directory_iterator it("/Volumes", fs::directory_options::skip_permission_denied, ec);
         !ec && it != fs::directory_iterator(); it.increment(ec)) {
        std::error_code volEc;
        fs::path vol = it->path();
        fs::path resolved = fs::weakly_canonical(vol, volEc);
        if (!rootEc && !volEc && resolved == rootCanonical)
            continue;
        if (!IsDirectoryNoThrow(vol))
            continue;
        std::string volStr = PathToStringNoThrow(vol);
        if (volStr.empty())
            continue;
        probeGame(volStr, "External volume");
        ProbeDirectChildren(volStr, "External volume", true, &visitedParents, probeGame);
    }
#else
    std::vector<std::string> mountBases;
    std::string user = GetEnvString("USER");
    if (!user.empty()) {
        mountBases.push_back("/media/" + user);
        mountBases.push_back("/run/media/" + user);
    }
    mountBases.push_back("/mnt");
    for (const std::string &base : mountBases) {
        if (!IsDirectoryNoThrow(base))
            continue;
        std::error_code ec;
        for (fs::directory_iterator it(base, fs::directory_options::skip_permission_denied, ec);
             !ec && it != fs::directory_iterator(); it.increment(ec)) {
            if (!IsDirectoryNoThrow(it->path()))
                continue;
            std::string mountStr = PathToStringNoThrow(it->path());
            if (mountStr.empty())
                continue;
            probeGame(mountStr, "Mounted volume");
            ProbeDirectChildren(mountStr, "Mounted volume", true, &visitedParents, probeGame);
        }
    }
#endif
#endif

    std::stable_sort(found.begin(), found.end(), [](const PathCandidate &a, const PathCandidate &b) {
        auto rank = [](const PathCandidate &c) -> int {
            if (c.isIso)
                return 1;
            if (c.inspection.status == TexCacheHost::GameStatus::CleanPC10)
                return 0;
            if (c.pcEdition != PcDowngrade::EditionUnknown)
                return 2;
            return 3;
        };
        return rank(a) < rank(b);
    });
    return found;
}

std::vector<OutputCandidate> DiscoverOutputCandidates(const std::string &gameDir, const std::string &cwd)
{
    std::vector<OutputCandidate> out;
    std::unordered_set<std::string> seen;

    std::string resolvedGame = CleanUserPath(gameDir);
    if (!resolvedGame.empty() &&
        (resolvedGame == "." || resolvedGame == ".." || IsDirectoryNoThrow(resolvedGame))) {
        std::error_code ec;
        fs::path canon = fs::weakly_canonical(PathUtil::PathFromUtf8(resolvedGame), ec);
        std::string canonStr = ec ? std::string() : PathToStringNoThrow(canon);
        if (!canonStr.empty())
            resolvedGame = canonStr;
    }

    auto addCandidate = [&](const std::string &path, const std::string &label, bool isSd, bool recommended) {
        std::string cleaned = CleanUserPath(path);
        if (cleaned.empty())
            return;
        if (!resolvedGame.empty() && IsPathInsideOrEqual(cleaned, resolvedGame))
            return;
        std::string key = DedupeKeyForPath(cleaned);
        if (!seen.insert(key).second)
            return;
        OutputCandidate c;
        c.path = cleaned;
        c.label = label;
        c.isSdCard = isSd;
        c.recommended = recommended;
        out.push_back(std::move(c));
    };

    std::string sibling = DefaultSiblingOutput(resolvedGame.empty() ? gameDir : resolvedGame);
    addCandidate(sibling, "Fast local folder (recommended)", false, true);

    std::vector<std::string> sdRoots = DiscoverSdCardRoots();
    for (const std::string &root : sdRoots) {
        std::string sdTarget = JoinPath(JoinPath(JoinPath(root, "3ds"), "gtasa"), "texcache");
        addCandidate(sdTarget, "Detected 3DS SD card (direct - slower than local drive)", true, false);
    }

    if (!cwd.empty()) {
        std::string cwdOut = JoinPath(cwd, "texcache-out");
        addCandidate(cwdOut, "Subfolder in current directory", false, false);
    }

    return out;
}

std::vector<OutputCandidate> DiscoverPs2OutputCandidates(const std::string &isoPath, const std::string &cwd)
{
    std::vector<OutputCandidate> out;
    std::unordered_set<std::string> seen;

    auto addCandidate = [&](const std::string &path, const std::string &label, bool isSd, bool recommended) {
        std::string cleaned = CleanUserPath(path);
        if (cleaned.empty())
            return;
        std::string key = DedupeKeyForPath(cleaned);
        if (!seen.insert(key).second)
            return;
        OutputCandidate c;
        c.path = cleaned;
        c.label = label;
        c.isSdCard = isSd;
        c.recommended = recommended;
        out.push_back(std::move(c));
    };

    std::string resolvedIso = CleanUserPath(isoPath);
    if (!resolvedIso.empty() && IsRegularFileNoThrow(resolvedIso)) {
        std::error_code ec;
        fs::path canon = fs::weakly_canonical(PathUtil::PathFromUtf8(resolvedIso), ec);
        std::string canonStr = ec ? std::string() : PathToStringNoThrow(canon);
        if (!canonStr.empty())
            resolvedIso = canonStr;
    }

    addCandidate(DefaultPs2Output(resolvedIso.empty() ? isoPath : resolvedIso),
                 "Fast local folder (recommended)", false, true);

    std::vector<std::string> sdRoots = DiscoverSdCardRoots();
    for (const std::string &root : sdRoots) {
        std::string sdTarget = JoinPath(JoinPath(root, "3ds"), "gtasa-ps2");
        addCandidate(sdTarget, "Detected 3DS SD card (direct - slower than local drive)", true, false);
    }

    if (!cwd.empty()) {
        std::string cwdOut = JoinPath(cwd, "gtasa-ps2");
        addCandidate(cwdOut, "Subfolder in current directory", false, false);
    }

    return out;
}

std::vector<OutputCandidate> DiscoverPcSdOutputCandidates(const std::string &gameDir, const std::string &cwd)
{
    std::vector<OutputCandidate> out;
    std::unordered_set<std::string> seen;

    std::string resolvedGame = CleanUserPath(gameDir);
    if (!resolvedGame.empty() &&
        (resolvedGame == "." || resolvedGame == ".." || IsDirectoryNoThrow(resolvedGame))) {
        std::error_code ec;
        fs::path canon = fs::weakly_canonical(PathUtil::PathFromUtf8(resolvedGame), ec);
        std::string canonStr = ec ? std::string() : PathToStringNoThrow(canon);
        if (!canonStr.empty())
            resolvedGame = canonStr;
    }

    auto addCandidate = [&](const std::string &path, const std::string &label, bool isSd, bool recommended) {
        std::string cleaned = CleanUserPath(path);
        if (cleaned.empty())
            return;
        if (!resolvedGame.empty() && IsPathInsideOrEqual(cleaned, resolvedGame))
            return;
        std::string key = DedupeKeyForPath(cleaned);
        if (!seen.insert(key).second)
            return;
        OutputCandidate c;
        c.path = cleaned;
        c.label = label;
        c.isSdCard = isSd;
        c.recommended = recommended;
        out.push_back(std::move(c));
    };

    addCandidate(DefaultPcSdOutput(resolvedGame.empty() ? gameDir : resolvedGame),
                 "Fast local folder (recommended)", false, true);

    std::vector<std::string> sdRoots = DiscoverSdCardRoots();
    for (const std::string &root : sdRoots) {
        std::string sdTarget = JoinPath(JoinPath(root, "3ds"), "gtasa");
        addCandidate(sdTarget, "Detected 3DS SD card (direct - slower than local drive)", true, false);
    }

    if (!cwd.empty()) {
        std::string cwdOut = JoinPath(cwd, "gtasa-3ds");
        addCandidate(cwdOut, "Subfolder in current directory", false, false);
    }

    return out;
}

std::string FormatDuration(double seconds)
{
    if (!std::isfinite(seconds) || seconds < 0.0)
        seconds = 0.0;
    uint64_t total = (uint64_t)(seconds + 0.5);
    char buf[64];
    if (total < 3600) {
        unsigned long long mins = (unsigned long long)(total / 60);
        unsigned long long secs = (unsigned long long)(total % 60);
        std::snprintf(buf, sizeof(buf), "%02llu:%02llu", mins, secs);
    } else {
        unsigned long long hrs = (unsigned long long)(total / 3600);
        unsigned long long mins = (unsigned long long)((total % 3600) / 60);
        std::snprintf(buf, sizeof(buf), "%lluh %02llum", hrs, mins);
    }
    return std::string(buf);
}

std::string FormatBytes(uint64_t bytes)
{
    char buf[64];
    constexpr double kKiB = 1024.0;
    constexpr double kMiB = 1024.0 * 1024.0;
    constexpr double kGiB = 1024.0 * 1024.0 * 1024.0;
    if (bytes < 1024ULL) {
        std::snprintf(buf, sizeof(buf), "%llu B", (unsigned long long)bytes);
    } else if (bytes < 1024ULL * 1024ULL) {
        std::snprintf(buf, sizeof(buf), "%.1f KiB", (double)bytes / kKiB);
    } else if (bytes < 1024ULL * 1024ULL * 1024ULL) {
        std::snprintf(buf, sizeof(buf), "%.1f MiB", (double)bytes / kMiB);
    } else {
        std::snprintf(buf, sizeof(buf), "%.2f GiB", (double)bytes / kGiB);
    }
    return std::string(buf);
}

unsigned DisplayColumns(const std::string &text)
{
    unsigned cols = 0;
    for (unsigned char c : text) {
        // Count UTF-8 lead bytes and ASCII characters as single terminal columns.
        if ((c & 0xc0u) != 0x80u)
            cols++;
    }
    return cols;
}

std::string FormatProgressLine(const TexCacheHost::Progress &p, unsigned terminalWidth, bool useUnicode)
{
    unsigned width = (terminalWidth == 0) ? 80u : std::max(24u, terminalWidth);
    std::string label = SanitizeLabel(p.currentLabel);

    auto appendIfFits = [&](std::string &line, unsigned &cols, const std::string &piece) {
        if (piece.empty())
            return;
        unsigned pieceCols = DisplayColumns(piece);
        if (cols + 2 + pieceCols <= width) {
            line += "  ";
            line += piece;
            cols += 2 + pieceCols;
        }
    };

    auto appendTruncatedLabel = [&](std::string &line, unsigned &cols) {
        if (label.empty())
            return;
        if (cols + 8 >= width)
            return;
        size_t avail = (size_t)(width - cols - 2);
        std::string clipped = TruncateTail(label, avail);
        line += "  ";
        line += clipped;
        cols += 2 + (unsigned)clipped.size();
    };

    if (p.phase == TexCacheHost::ProgressPhase::Scanning) {
        std::string line;
        if (p.total > 0) {
            line = "Scanning sources " + std::to_string(p.completed) + "/" + std::to_string(p.total);
        } else if (p.completed > 0) {
            line = "Scanning sources (" + std::to_string(p.completed) + " found)";
        } else {
            line = "Scanning game sources...";
        }
        if (line.size() > width)
            line = TruncateTail(line, width);
        unsigned cols = DisplayColumns(line);
        if (p.elapsedSeconds >= 0.5)
            appendIfFits(line, cols, FormatDuration(p.elapsedSeconds));
        appendTruncatedLabel(line, cols);
        return line;
    }

    if (p.phase == TexCacheHost::ProgressPhase::Finalizing) {
        std::string line = "Finalizing textures.cache...";
        if (line.size() > width)
            line = TruncateTail(line, width);
        unsigned cols = DisplayColumns(line);
        if (p.cacheBytes > 0)
            appendIfFits(line, cols, FormatBytes(p.cacheBytes));
        if (p.elapsedSeconds >= 0.5)
            appendIfFits(line, cols, FormatDuration(p.elapsedSeconds));
        return line;
    }

    const char *action =
        (p.phase == TexCacheHost::ProgressPhase::Verifying) ? "Verifying" : "Converting";
    double frac = 0.0;
    unsigned pct = 0;
    if (p.total > 0) {
        frac = std::min(1.0, (double)p.completed / (double)p.total);
        if (p.completed >= p.total) {
            pct = 100;
        } else {
            pct = (unsigned)(frac * 100.0 + 0.5);
            if (pct >= 100)
                pct = 99;
        }
    }

    unsigned barWidth = 0;
    if (width >= 100)
        barWidth = 24;
    else if (width >= 76)
        barWidth = 18;
    else if (width >= 56)
        barWidth = 12;
    else if (width >= 40)
        barWidth = 8;

    char pctBuf[16];
    std::snprintf(pctBuf, sizeof(pctBuf), "%3u%%", pct);
    std::string countStr = std::to_string(p.completed) + "/" + std::to_string(p.total);

    std::string line;
    if (barWidth > 0) {
        unsigned filled = (unsigned)(frac * (double)barWidth + 0.5);
        if (p.total > 0 && p.completed < p.total && filled >= barWidth)
            filled = barWidth - 1;
        if (p.total > 0 && p.completed >= p.total)
            filled = barWidth;

        line = std::string(action) + " [";
        const char *fillGlyph = useUnicode ? "\xe2\x94\x81" : "#";
        const char *emptyGlyph = useUnicode ? "\xe2\x94\x80" : "-";
        for (unsigned k = 0; k < filled; k++)
            line += fillGlyph;
        for (unsigned k = filled; k < barWidth; k++)
            line += emptyGlyph;
        line += "] ";
        line += pctBuf;
        line += " ";
        line += countStr;
    } else {
        line = std::string(action) + " " + std::to_string(pct) + "% " + countStr;
    }

    unsigned cols = DisplayColumns(line);
    if (cols > width) {
        line = std::to_string(pct) + "% " + countStr;
        if (line.size() > width)
            line = TruncateTail(line, width);
        cols = DisplayColumns(line);
        return line;
    }

    if (p.elapsedSeconds >= 0.25) {
        char rateBuf[32];
        rateBuf[0] = '\0';
        if (p.sourceBytes > 0) {
            double mibPerSec = ((double)p.sourceBytes / (1024.0 * 1024.0)) / p.elapsedSeconds;
            if (mibPerSec >= 0.1)
                std::snprintf(rateBuf, sizeof(rateBuf), "%.1f MiB/s", mibPerSec);
        }
        if (rateBuf[0] == '\0' && p.completed > 0) {
            double dictsPerSec = (double)p.completed / p.elapsedSeconds;
            std::snprintf(rateBuf, sizeof(rateBuf), "%.1f dicts/s", dictsPerSec);
        }
        if (rateBuf[0] != '\0')
            appendIfFits(line, cols, rateBuf);
    }

    appendIfFits(line, cols, FormatDuration(p.elapsedSeconds));

    if (p.elapsedSeconds >= 1.0 && p.completed > 0 && p.total > 0 && p.completed < p.total) {
        double etaSeconds = 0.0;
        if (p.totalSourceBytes > 0 && p.sourceBytes > 0 && p.sourceBytes < p.totalSourceBytes) {
            etaSeconds =
                p.elapsedSeconds * (double)(p.totalSourceBytes - p.sourceBytes) / (double)p.sourceBytes;
        } else {
            etaSeconds = p.elapsedSeconds * (double)(p.total - p.completed) / (double)p.completed;
        }
        if (std::isfinite(etaSeconds) && etaSeconds >= 0.0 && etaSeconds < 360000.0)
            appendIfFits(line, cols, "ETA " + FormatDuration(etaSeconds));
    }

    appendTruncatedLabel(line, cols);
    return line;
}

bool ParseJobsArgument(const char *text, unsigned *jobs, std::string *error)
{
    if (!text || text[0] == '\0') {
        if (error)
            *error = "--jobs requires a positive integer between 1 and 256";
        return false;
    }
    if (!std::isdigit((unsigned char)text[0])) {
        if (error)
            *error = std::string("invalid --jobs value '") + text +
                     "' (expected an integer between 1 and 256)";
        return false;
    }
    errno = 0;
    char *end = nullptr;
    unsigned long value = std::strtoul(text, &end, 10);
    if (errno == ERANGE || !end || *end != '\0') {
        if (error)
            *error = std::string("invalid --jobs value '") + text +
                     "' (expected an integer between 1 and 256)";
        return false;
    }
    if (value == 0 || value > MAX_JOBS) {
        if (error)
            *error = std::string("--jobs value '") + text +
                     "' is out of range (must be between 1 and 256)";
        return false;
    }
    *jobs = (unsigned)value;
    return true;
}

ConsoleGuard::ConsoleGuard()
{
    g_cancelRequested.store(false, std::memory_order_relaxed);
    g_cancelSignalCount.store(0, std::memory_order_relaxed);

    std::string noColorEnv = GetEnvString("NO_COLOR");
    bool noColor = !noColorEnv.empty();

#ifdef _WIN32
    HANDLE hIn = GetStdHandle(STD_INPUT_HANDLE);
    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    hIn_ = (void *)hIn;
    hOut_ = (void *)hOut;

    DWORD inMode = 0;
    DWORD outMode = 0;
    // GetConsoleMode distinguishes real consoles from NUL handles that fool _isatty.
    stdinIsTty_ = (hIn != nullptr && hIn != INVALID_HANDLE_VALUE && GetConsoleMode(hIn, &inMode) != 0);
    stdoutIsTty_ = (hOut != nullptr && hOut != INVALID_HANDLE_VALUE && GetConsoleMode(hOut, &outMode) != 0);

    if (stdinIsTty_) {
        savedInMode_ = (uint32_t)inMode;
        DWORD updated = (inMode & ~((DWORD)ENABLE_QUICK_EDIT_MODE)) | (DWORD)ENABLE_EXTENDED_FLAGS;
        if (SetConsoleMode(hIn, updated))
            restoreInMode_ = true;
    }
    if (stdoutIsTty_) {
        savedOutMode_ = (uint32_t)outMode;
        if (SetConsoleMode(hOut, outMode | (DWORD)ENABLE_VIRTUAL_TERMINAL_PROCESSING)) {
            vtEnabled_ = true;
            restoreOutMode_ = true;
        }
    }

    if (stdinIsTty_ && stdoutIsTty_) {
        DWORD pids[2] = {0, 0};
        DWORD count = GetConsoleProcessList(pids, 2);
        standalone_ = (count == 1);
    }

    supportsColor_ = stdoutIsTty_ && vtEnabled_ && !noColor;
    supportsUnicode_ = stdoutIsTty_ && (GetConsoleOutputCP() == CP_UTF8);

    if (SetConsoleCtrlHandler(WindowsCtrlHandler, TRUE))
        ctrlHandlerInstalled_ = true;
#else
    (void)vtEnabled_;
    (void)restoreInMode_;
    (void)restoreOutMode_;
    (void)savedInMode_;
    (void)savedOutMode_;
    (void)hIn_;
    (void)hOut_;

    stdinIsTty_ = (isatty(STDIN_FILENO) != 0);
    stdoutIsTty_ = (isatty(STDOUT_FILENO) != 0);
    standalone_ = false;

    std::string term = GetEnvString("TERM");
    supportsColor_ = stdoutIsTty_ && !term.empty() && term != "dumb" && !noColor;

    std::string locale = GetEnvString("LC_ALL");
    if (locale.empty())
        locale = GetEnvString("LC_CTYPE");
    if (locale.empty())
        locale = GetEnvString("LANG");
    std::string lowerLocale = ToLowerAscii(locale);
    supportsUnicode_ = stdoutIsTty_ &&
                       (lowerLocale.find("utf-8") != std::string::npos ||
                        lowerLocale.find("utf8") != std::string::npos);

    struct sigaction sa;
    std::memset(&sa, 0, sizeof(sa));
    sa.sa_handler = PosixSigIntHandler;
    sigemptyset(&sa.sa_mask);
    // Omit SA_RESTART so Ctrl+C unblocks interactive stdin prompts immediately.
    sa.sa_flags = 0;
    if (sigaction(SIGINT, &sa, &g_prevSigInt) == 0)
        ctrlHandlerInstalled_ = true;
#endif
}

ConsoleGuard::~ConsoleGuard()
{
#ifdef _WIN32
    if (ctrlHandlerInstalled_)
        SetConsoleCtrlHandler(WindowsCtrlHandler, FALSE);
    if (restoreInMode_ && hIn_)
        SetConsoleMode((HANDLE)hIn_, (DWORD)savedInMode_);
    if (restoreOutMode_ && hOut_)
        SetConsoleMode((HANDLE)hOut_, (DWORD)savedOutMode_);
#else
    if (ctrlHandlerInstalled_)
        sigaction(SIGINT, &g_prevSigInt, nullptr);
#endif
}

unsigned ConsoleGuard::TerminalWidth() const
{
#ifdef _WIN32
    if (stdoutIsTty_ && hOut_) {
        CONSOLE_SCREEN_BUFFER_INFO csbi;
        if (GetConsoleScreenBufferInfo((HANDLE)hOut_, &csbi)) {
            int cols = (int)csbi.srWindow.Right - (int)csbi.srWindow.Left + 1;
            if (cols > 1)
                return (unsigned)(cols - 1);
        }
    }
#else
    if (stdoutIsTty_) {
        struct winsize ws;
        std::memset(&ws, 0, sizeof(ws));
        if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 1)
            return (unsigned)(ws.ws_col - 1);
    }
#endif
    std::string colEnv = GetEnvString("COLUMNS");
    if (!colEnv.empty()) {
        char *end = nullptr;
        unsigned long parsed = std::strtoul(colEnv.c_str(), &end, 10);
        if (end && *end == '\0' && parsed >= 24 && parsed <= 400)
            return (unsigned)(parsed - 1);
    }
    return 79;
}

std::atomic<bool> &ConsoleGuard::CancelFlag()
{
    return g_cancelRequested;
}

bool ConsoleGuard::IsCancelled() const
{
    return g_cancelRequested.load(std::memory_order_relaxed);
}

void ConsoleGuard::PauseIfStandalone(const char *prompt) const
{
    if (!standalone_ || IsCancelled())
        return;
    std::printf("\n%s", prompt ? prompt : "Press Enter to close...");
    std::fflush(stdout);
    std::string dummy;
    ReadLineFromStdin(&dummy);
}

void ConsoleGuard::PauseAlways(const char *prompt) const
{
    if (!IsInteractive() || IsCancelled())
        return;
    std::printf("\n%s", prompt ? prompt : "Press Enter to exit...");
    std::fflush(stdout);
    std::string dummy;
    ReadLineFromStdin(&dummy);
}

ProgressPrinter::ProgressPrinter(const ConsoleGuard &console, bool enabled)
    : console_(console), enabled_(enabled)
{
}

ProgressPrinter::~ProgressPrinter()
{
    Finish();
}

void ProgressPrinter::Update(const TexCacheHost::Progress &p)
{
    if (!enabled_)
        return;
    std::lock_guard<std::mutex> guard(mutex_);

    bool phaseChanged = (!hasPhase_ || p.phase != lastPhase_);
    if (console_.StdoutIsTty()) {
        if (phaseChanged) {
            if (lineActive_) {
                std::fputc('\n', stdout);
                std::fflush(stdout);
                lineActive_ = false;
                lastColumns_ = 0;
            }
            completedPrinted_ = false;
            finalizedPrinted_ = false;
        }
        hasPhase_ = true;
        lastPhase_ = p.phase;

        if (p.phase == TexCacheHost::ProgressPhase::Finalizing) {
            if (!finalizedPrinted_) {
                std::string line =
                    FormatProgressLine(p, console_.TerminalWidth(), console_.SupportsUnicode());
                std::printf("%s\n", line.c_str());
                std::fflush(stdout);
                finalizedPrinted_ = true;
                lineActive_ = false;
                lastColumns_ = 0;
            }
            return;
        }

        bool atEnd = (p.total > 0 && p.completed >= p.total);
        if (atEnd && completedPrinted_)
            return;

        auto now = std::chrono::steady_clock::now();
        if (drewOnce_ && !phaseChanged && !atEnd) {
            auto elapsedMs =
                std::chrono::duration_cast<std::chrono::milliseconds>(now - lastDraw_).count();
            if (elapsedMs < 50)
                return;
        }

        std::string line = FormatProgressLine(p, console_.TerminalWidth(), console_.SupportsUnicode());
        unsigned cols = DisplayColumns(line);
        std::fputc('\r', stdout);
        std::fwrite(line.data(), 1, line.size(), stdout);
        if (console_.SupportsColor()) {
            std::fputs("\x1b[K", stdout);
        } else if (cols < lastColumns_) {
            for (unsigned k = cols; k < lastColumns_; k++)
                std::fputc(' ', stdout);
        }

        if (atEnd) {
            std::fputc('\n', stdout);
            lineActive_ = false;
            lastColumns_ = 0;
            completedPrinted_ = true;
        } else {
            lineActive_ = true;
            lastColumns_ = cols;
        }
        std::fflush(stdout);
        drewOnce_ = true;
        lastDraw_ = now;
        return;
    }

    // Non-TTY output prints periodic newline milestones without carriage returns.
    if (phaseChanged) {
        hasPhase_ = true;
        lastPhase_ = p.phase;
        completedPrinted_ = false;
        finalizedPrinted_ = false;
        lastMilestoneBucket_ = -1;
        lastMilestoneSeconds_ = -1e9;

        if (p.phase == TexCacheHost::ProgressPhase::Scanning) {
            std::puts("Scanning game sources...");
            std::fflush(stdout);
            return;
        }
        if (p.phase == TexCacheHost::ProgressPhase::Finalizing) {
            std::puts("Finalizing textures.cache...");
            std::fflush(stdout);
            finalizedPrinted_ = true;
            return;
        }
    }

    if (p.phase == TexCacheHost::ProgressPhase::Scanning ||
        p.phase == TexCacheHost::ProgressPhase::Finalizing) {
        return;
    }

    bool atEnd = (p.total > 0 && p.completed >= p.total);
    if (atEnd && completedPrinted_)
        return;

    int pct = (p.total > 0) ? (int)(((uint64_t)p.completed * 100ULL) / (uint64_t)p.total) : 0;
    int bucket = pct / 10;
    bool milestonePct = (bucket > lastMilestoneBucket_ && pct >= 10);
    bool milestoneTime = (p.elapsedSeconds - lastMilestoneSeconds_ >= 15.0);

    if (atEnd || milestonePct || milestoneTime) {
        std::string line = FormatProgressLine(p, 80, false);
        std::printf("%s\n", line.c_str());
        std::fflush(stdout);
        lastMilestoneBucket_ = std::max(lastMilestoneBucket_, bucket);
        lastMilestoneSeconds_ = p.elapsedSeconds;
        if (atEnd)
            completedPrinted_ = true;
    }
}

void ProgressPrinter::Finish()
{
    if (!enabled_)
        return;
    std::lock_guard<std::mutex> guard(mutex_);
    if (lineActive_) {
        std::fputc('\n', stdout);
        std::fflush(stdout);
        lineActive_ = false;
        lastColumns_ = 0;
    }
}

StageProgressPrinter::StageProgressPrinter(const ConsoleGuard &console, bool enabled)
    : console_(console), enabled_(enabled)
{
}

StageProgressPrinter::~StageProgressPrinter()
{
    Finish();
}

void StageProgressPrinter::Update(const std::string &stageTitle, uint32_t completed, uint32_t total,
                                  double elapsedSeconds, const std::string &label)
{
    if (!enabled_)
        return;
    std::lock_guard<std::mutex> guard(mutex_);

    bool stageChanged = (stageTitle != lastStage_);
    if (stageChanged) {
        if (lineActive_) {
            std::fputc('\n', stdout);
            std::fflush(stdout);
            lineActive_ = false;
            lastColumns_ = 0;
        }
        lastStage_ = stageTitle;
        lastMilestoneBucket_ = -1;
        prevCompleted_ = 0;
        drewOnce_ = false;
    } else if (completed < prevCompleted_) {
        lastMilestoneBucket_ = -1;
    }
    prevCompleted_ = completed;

    unsigned pct = 0;
    if (total > 0) {
        if (completed >= total)
            pct = 100;
        else {
            pct = (unsigned)(((uint64_t)completed * 100ULL) / (uint64_t)total);
            if (pct >= 100)
                pct = 99;
        }
    }
    bool atEnd = (total > 0 && completed >= total);

    std::string cleanLabel = SanitizeLabel(label);
    std::string line = stageTitle;
    if (total > 1) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), " %3u%% (%u/%u)", pct, completed, total);
        line += buf;
    }
    if (elapsedSeconds >= 0.5)
        line += "  " + FormatDuration(elapsedSeconds);
    if (!cleanLabel.empty())
        line += "  " + cleanLabel;

    if (console_.StdoutIsTty()) {
        auto now = std::chrono::steady_clock::now();
        if (drewOnce_ && !stageChanged && !atEnd) {
            auto elapsedMs =
                std::chrono::duration_cast<std::chrono::milliseconds>(now - lastDraw_).count();
            if (elapsedMs < 50)
                return;
        }
        unsigned width = console_.TerminalWidth();
        if (DisplayColumns(line) > width)
            line = TruncateTail(line, width);
        unsigned cols = DisplayColumns(line);
        std::fputc('\r', stdout);
        std::fwrite(line.data(), 1, line.size(), stdout);
        if (console_.SupportsColor()) {
            std::fputs("\x1b[K", stdout);
        } else if (cols < lastColumns_) {
            for (unsigned k = cols; k < lastColumns_; k++)
                std::fputc(' ', stdout);
        }
        if (atEnd) {
            std::fputc('\n', stdout);
            lineActive_ = false;
            lastColumns_ = 0;
        } else {
            lineActive_ = true;
            lastColumns_ = cols;
        }
        std::fflush(stdout);
        drewOnce_ = true;
        lastDraw_ = now;
        return;
    }

    int bucket = (total > 1) ? (int)(pct / 25u) : (atEnd ? 4 : 0);
    if (stageChanged || atEnd || (total > 1 && bucket > lastMilestoneBucket_ && pct >= 25)) {
        if (stageChanged && total > 1 && completed == 0) {
            std::printf("%s...\n", stageTitle.c_str());
        } else {
            std::printf("%s\n", TruncateTail(line, 100).c_str());
        }
        std::fflush(stdout);
        lastMilestoneBucket_ = std::max(lastMilestoneBucket_, bucket);
    }
}

void StageProgressPrinter::Finish()
{
    if (!enabled_)
        return;
    std::lock_guard<std::mutex> guard(mutex_);
    if (lineActive_) {
        std::fputc('\n', stdout);
        std::fflush(stdout);
        lineActive_ = false;
        lastColumns_ = 0;
    }
}

void PrintStepHeader(const ConsoleGuard &console, const std::string &title)
{
    if (console.SupportsColor()) {
        std::printf("\x1b[1;34m==>\x1b[0m \x1b[1m%s\x1b[0m\n", title.c_str());
    } else {
        std::printf("==> %s\n", title.c_str());
    }
    std::fflush(stdout);
}

void PrintWarning(const ConsoleGuard &console, const std::string &message)
{
    if (console.SupportsColor()) {
        std::printf("\x1b[1;33mwarning:\x1b[0m %s\n", message.c_str());
    } else {
        std::printf("warning: %s\n", message.c_str());
    }
    std::fflush(stdout);
}

void PrintError(const ConsoleGuard &console, const std::string &message)
{
    if (console.SupportsColor()) {
        std::fprintf(stderr, "\x1b[1;31merror:\x1b[0m %s\n", message.c_str());
    } else {
        std::fprintf(stderr, "error: %s\n", message.c_str());
    }
    std::fflush(stderr);
}

void PrintCompletionSummary(const ConsoleGuard &console, const TexCacheHost::Summary &summary,
                            const std::string &outputDir)
{
    std::string cachePath = JoinPath(outputDir, TexCacheHost::CACHE_FILE);
    std::printf("\n");
    if (summary.upToDate) {
        PrintStepHeader(console, "Texture cache is already up to date");
    } else {
        PrintStepHeader(console, "Conversion complete");
    }
    std::printf("  Output file: %s (%s)\n", cachePath.c_str(), FormatBytes(summary.cacheBytes).c_str());
    std::printf("  Elapsed:     %s (%u worker %s)\n", FormatDuration(summary.seconds).c_str(),
                summary.threads, summary.threads == 1 ? "thread" : "threads");
    std::printf("  Entries:     %u dictionaries, %u textures (%u converted, %u reused)\n",
                summary.dictionaries, summary.textures, summary.converted, summary.reused);
    if (summary.unsupported > 0)
        std::printf("  Unsupported: %u entries skipped\n", summary.unsupported);

    std::vector<std::string> sdRoots = DiscoverSdCardRoots();
    bool alreadyOnSd = false;
    for (const std::string &root : sdRoots) {
        std::string sdTexcacheDir = JoinPath(JoinPath(JoinPath(root, "3ds"), "gtasa"), "texcache");
        if (IsPathInsideOrEqual(outputDir, sdTexcacheDir)) {
            alreadyOnSd = true;
            break;
        }
    }

    std::printf("\n");
    if (alreadyOnSd) {
        std::printf("Next step: Safely eject your 3DS SD card and launch GTA: San Andreas on your New 3DS.\n");
    } else if (!sdRoots.empty()) {
        std::string sdDest = JoinPath(JoinPath(JoinPath(JoinPath(sdRoots[0], "3ds"), "gtasa"), "texcache"),
                                      TexCacheHost::CACHE_FILE);
        std::printf("Next step: Copy textures.cache to your detected 3DS SD card:\n  %s\n", sdDest.c_str());
    } else {
#ifdef _WIN32
        std::printf("Next step: Copy textures.cache to <SD card>\\3ds\\gtasa\\texcache\\textures.cache\n");
#else
        std::printf("Next step: Copy textures.cache to <SD card>/3ds/gtasa/texcache/textures.cache\n");
#endif
    }
    std::fflush(stdout);
}

void PrintPs2CompletionSummary(const ConsoleGuard &console, const Ps2::PipelineSummary &summary,
                               const std::string &outputDir)
{
    uint64_t totalArchiveEntries = 0;
    for (const auto &a : summary.archives)
        totalArchiveEntries += a.entriesWritten;

    std::printf("\n");
    PrintStepHeader(console, "PS2 disc conversion complete");
    std::printf("  Disc:        %s (VER %s, %s)\n", summary.disc.serial.c_str(),
                summary.disc.version.empty() ? "unknown" : summary.disc.version.c_str(),
                summary.disc.region.empty() ? "unknown" : summary.disc.region.c_str());
    std::printf("  Output dir:  %s\n", outputDir.c_str());
    std::printf("  Elapsed:     %s\n", FormatDuration(summary.seconds).c_str());
    std::printf("  Archives:    %u IMG archives (%llu entries)\n", (unsigned)summary.archives.size(),
                (unsigned long long)totalArchiveEntries);
    std::printf("  Data files:  %u copied, %u loose TXDs (%u textures), %u language(s)\n",
                summary.directFilesCopied, summary.looseDictionaries, summary.looseTextures,
                (unsigned)summary.texts.size());
    std::printf("  Audio:       %u configs, %u SFX packs, %u stream packs (%u tracks)\n",
                (unsigned)summary.audio.configSizes.size(), (unsigned)summary.audio.sfxSizes.size(),
                (unsigned)summary.audio.streamSizes.size(), summary.audio.tracksConverted);
    std::printf("  File audit:  %u/%u required files present", summary.auditPresent,
                summary.auditRequiredTotal);
    if (summary.auditMissingLanguages > 0)
        std::printf(" (%u non-English language(s) absent on this disc)", summary.auditMissingLanguages);
    std::printf("\n");

    if (summary.texCacheBuilt) {
        std::string cachePath = JoinPath(JoinPath(outputDir, "texcache"), TexCacheHost::CACHE_FILE);
        std::printf("  TexCache:    %s (%s, %u dictionaries, %u textures)\n", cachePath.c_str(),
                    FormatBytes(summary.texCache.cacheBytes).c_str(), summary.texCache.dictionaries,
                    summary.texCache.textures);
    } else {
        std::printf("  TexCache:    skipped (--no-texcache)\n");
    }

    std::vector<std::string> sdRoots = DiscoverSdCardRoots();
    bool alreadyOnSd = false;
    for (const std::string &root : sdRoots) {
        std::string sdPs2Dir = JoinPath(JoinPath(root, "3ds"), "gtasa-ps2");
        if (IsPathInsideOrEqual(outputDir, sdPs2Dir)) {
            alreadyOnSd = true;
            break;
        }
    }

    std::printf("\n");
    if (alreadyOnSd) {
        std::printf("Next step: Safely eject your 3DS SD card and launch GTA: San Andreas on your New 3DS.\n");
    } else if (!sdRoots.empty()) {
        std::string sdDest = JoinPath(JoinPath(sdRoots[0], "3ds"), "gtasa-ps2");
        std::printf("Next step: Copy the contents of this folder to your detected 3DS SD card:\n  %s\n",
                    sdDest.c_str());
    } else {
        std::printf("Next step: Copy this folder to SD:/3ds/gtasa-ps2/\n");
    }
    std::fflush(stdout);
}

void PrintPcSdCompletionSummary(const ConsoleGuard &console, const PcDowngrade::Result &downgrade,
                                const TexCacheHost::Summary *texCache, const std::string &outputDir)
{
    std::printf("\n");
    PrintStepHeader(console, "PC 3DS folder preparation complete");
    std::printf("  Source ed.:  %s -> PC 1.0 (3DS layout)\n", PcDowngrade::EditionName(downgrade.edition));
    std::printf("  Output dir:  %s\n", outputDir.c_str());
    std::printf("  Game files:  %d patched, %d copied, %d skipped (%s)\n", downgrade.patchedFiles,
                downgrade.copiedFiles, downgrade.skippedFiles,
                FormatBytes((uint64_t)(downgrade.bytesWritten > 0 ? downgrade.bytesWritten : 0)).c_str());
    if (texCache) {
        std::string cachePath = JoinPath(JoinPath(outputDir, "texcache"), TexCacheHost::CACHE_FILE);
        std::printf("  TexCache:    %s (%s, %u dictionaries, %u textures)\n", cachePath.c_str(),
                    FormatBytes(texCache->cacheBytes).c_str(), texCache->dictionaries, texCache->textures);
    } else {
        std::printf("  TexCache:    skipped (--no-texcache)\n");
    }

    std::vector<std::string> sdRoots = DiscoverSdCardRoots();
    bool alreadyOnSd = false;
    for (const std::string &root : sdRoots) {
        std::string sdDir = JoinPath(JoinPath(root, "3ds"), "gtasa");
        if (IsPathInsideOrEqual(outputDir, sdDir)) {
            alreadyOnSd = true;
            break;
        }
    }

    std::printf("\n");
    if (alreadyOnSd) {
        std::printf("Next step: Safely eject your 3DS SD card and launch GTA: San Andreas on your New 3DS.\n");
    } else if (!sdRoots.empty()) {
        std::string sdDest = JoinPath(JoinPath(sdRoots[0], "3ds"), "gtasa");
        std::printf("Next step: Copy the contents of this folder to your detected 3DS SD card:\n  %s\n",
                    sdDest.c_str());
    } else {
        std::printf("Next step: Copy this folder to SD:/3ds/gtasa/\n");
    }
    std::fflush(stdout);
}

WizardStatus RunInteractiveWizard(ConsoleGuard &console, WizardPlan *outPlan)
{
    const char *dash = console.SupportsUnicode() ? "\xe2\x80\x94" : "-";
    PrintStepHeader(console, std::string("GTA: San Andreas 3DS ") + dash + " Data & Texture Cache Converter");
    std::printf("Prepares a PC GTA: San Andreas folder or PlayStation 2 .iso disc image for New 3DS.\n");
    std::printf("Your source folder or .iso file is strictly read-only and will not be modified.\n\n");

    std::string cwd = CurrentWorkingDirectory();
    std::vector<PathCandidate> gameCandidates = DiscoverGameCandidates(cwd, &console.CancelFlag());
    if (console.IsCancelled())
        return WizardStatus::Quit;
    bool hasDefaultGame = !gameCandidates.empty() &&
                          (gameCandidates[0].isIso ||
                           gameCandidates[0].inspection.status == TexCacheHost::GameStatus::CleanPC10);

    // Step 1: Select PC GTA San Andreas folder or PS2 .iso disc image.
    WizardPlan plan;
    plan.jobs = outPlan->jobs;
    plan.encoder = outPlan->encoder;
    plan.rebuild = outPlan->rebuild;
    plan.skipTexCache = outPlan->skipTexCache;
    plan.patchesPath = outPlan->patchesPath;

    PrintStepHeader(console, "1/3 Select PC game folder or PS2 .iso image");
    std::printf("Pick a PC GTA: San Andreas folder (PC 1.0, Steam, RGL, Retail) or a PS2 .iso disc image.\n");
    if (!gameCandidates.empty()) {
        std::printf("Type a number from the list below, or drag-and-drop a folder or .iso file and press Enter:\n\n");
        for (size_t i = 0; i < gameCandidates.size(); i++) {
            const PathCandidate &c = gameCandidates[i];
            std::printf("  [%u] %s\n", (unsigned)(i + 1), c.path.c_str());
            if (c.isIso) {
                std::string badge = "[PS2 ISO " + c.ps2Disc.serial +
                                    (c.ps2Disc.region.empty() ? "" : (" - " + c.ps2Disc.region)) + "]";
                if (console.SupportsColor())
                    std::printf("      \x1b[36m%s\x1b[0m (%s)\n", badge.c_str(), c.source.c_str());
                else
                    std::printf("      %s (%s)\n", badge.c_str(), c.source.c_str());
            } else if (c.inspection.status == TexCacheHost::GameStatus::CleanPC10) {
                if (console.SupportsColor())
                    std::printf("      \x1b[32m[Clean PC 1.0 - ready]\x1b[0m (%s)\n", c.source.c_str());
                else
                    std::printf("      [Clean PC 1.0 - ready] (%s)\n", c.source.c_str());
            } else if (c.pcEdition != PcDowngrade::EditionUnknown && c.pcEdition != PcDowngrade::Edition10) {
                std::string badge = std::string("[") + PcDowngrade::EditionName(c.pcEdition) +
                                    " - can auto-downgrade]";
                if (console.SupportsColor())
                    std::printf("      \x1b[33m%s\x1b[0m (%s)\n", badge.c_str(), c.source.c_str());
                else
                    std::printf("      %s (%s)\n", badge.c_str(), c.source.c_str());
            } else {
                if (console.SupportsColor())
                    std::printf("      \x1b[33m[Unverified PC folder]\x1b[0m (%s)\n", c.source.c_str());
                else
                    std::printf("      [Unverified PC folder] (%s)\n", c.source.c_str());
            }
        }
        std::printf("  [M] Enter a different folder or .iso path (or drag-and-drop here)\n\n");
    } else {
        std::printf("No GTA: San Andreas folder or PS2 .iso was detected automatically.\n");
        std::printf("Type the path, or drag-and-drop a game folder or PS2 .iso into this window and press Enter.\n");
#ifdef _WIN32
        std::printf("Examples: C:\\gtasa-1.0  or  C:\\Games\\gtasa-ps2.iso\n\n");
#else
        std::printf("Examples: ~/gtasa-1.0  or  ~/gtasa-ps2.iso\n\n");
#endif
    }

    for (;;) {
        if (console.IsCancelled())
            return WizardStatus::Quit;
        if (hasDefaultGame) {
            std::printf("Source [1] (or 'q' to quit): ");
        } else if (!gameCandidates.empty()) {
            std::printf("Source (1-%u, path, or 'q' to quit): ", (unsigned)gameCandidates.size());
        } else {
            std::printf("Source path (or 'q' to quit): ");
        }
        std::fflush(stdout);

        std::string line;
        if (!ReadLineFromStdin(&line) || console.IsCancelled())
            return WizardStatus::Quit;
        std::string trimmed = TrimAscii(line);

        if (EqualsNoCase(trimmed, "q") || EqualsNoCase(trimmed, "quit") || EqualsNoCase(trimmed, "exit"))
            return WizardStatus::Quit;

        std::string chosen;
        if (trimmed.empty()) {
            if (hasDefaultGame) {
                chosen = gameCandidates[0].path;
            } else {
                PrintError(console, "Please choose a source or drag-and-drop a folder or .iso file here.");
                continue;
            }
        } else if (EqualsNoCase(trimmed, "m")) {
            std::printf("Paste or drag-and-drop the PC game folder or PS2 .iso path: ");
            std::fflush(stdout);
            if (!ReadLineFromStdin(&line) || console.IsCancelled())
                return WizardStatus::Quit;
            chosen = ExpandHomePath(CleanUserPath(line));
            if (chosen.empty()) {
                PrintError(console, "No path entered.");
                continue;
            }
        } else if (IsAllDigits(trimmed) && !gameCandidates.empty()) {
            errno = 0;
            unsigned long idx = std::strtoul(trimmed.c_str(), nullptr, 10);
            if (errno == 0 && idx >= 1 && idx <= gameCandidates.size()) {
                chosen = gameCandidates[idx - 1].path;
            } else {
                PrintError(console, "Please enter a number between 1 and " +
                                        std::to_string(gameCandidates.size()) + ", or paste a path.");
                continue;
            }
        } else {
            chosen = ExpandHomePath(CleanUserPath(line));
        }

        // Check for PS2 ISO file first.
        if (Ps2::IsIsoInputPath(chosen)) {
            Ps2::DiscInfo discInfo;
            std::string discErr;
            if (!Ps2::ValidateDisc(chosen, &discInfo, &discErr)) {
                PrintError(console, discErr);
                continue;
            }
            if (!discInfo.warning.empty())
                PrintWarning(console, discInfo.warning);
            std::printf("Selected PS2 ISO: %s (%s, VER %s, %s)\n", chosen.c_str(), discInfo.serial.c_str(),
                        discInfo.version.empty() ? "unknown" : discInfo.version.c_str(),
                        discInfo.region.empty() ? "unknown" : discInfo.region.c_str());
            plan.mode = WizardMode::Ps2Iso;
            plan.inputPath = chosen;
            plan.detectedPs2Disc = std::move(discInfo);
            break;
        }

        TexCacheHost::GameInspection insp = TexCacheHost::InspectGameDirectory(chosen);
        if ((insp.status == TexCacheHost::GameStatus::Missing ||
             insp.status == TexCacheHost::GameStatus::NotDirectory ||
             insp.status == TexCacheHost::GameStatus::NotGameFolder) &&
            !insp.suggestedPath.empty()) {
            std::printf("Note: using detected game folder: %s\n", insp.suggestedPath.c_str());
            chosen = insp.suggestedPath;
            insp = TexCacheHost::InspectGameDirectory(chosen);
        }

        if (insp.status == TexCacheHost::GameStatus::Missing) {
            PrintError(console, "Path not found: " + chosen);
            continue;
        }
        if (insp.status == TexCacheHost::GameStatus::NotDirectory) {
            PrintError(console, "Not a folder or PS2 .iso disc image: " + chosen);
            continue;
        }
        if (insp.status == TexCacheHost::GameStatus::NotGameFolder) {
            PrintError(console, "This folder does not contain GTA San Andreas game data (missing models/gta3.img). "
                                "Pick the folder containing 'models', 'data', and 'audio', or a PS2 .iso file.");
            continue;
        }

        std::string resolved = insp.normalizedPath.empty() ? chosen : insp.normalizedPath;
        PcDowngrade::EditionResult edRes;
        std::string edErr;
        if (!PcDowngrade::DetectEdition(resolved, &edRes, &edErr, 0, nullptr, &console.CancelFlag())) {
            if (console.IsCancelled())
                return WizardStatus::Quit;
            if (!edErr.empty())
                PrintWarning(console, "PC edition detection failed: " + edErr);
            edRes.edition = PcDowngrade::EditionUnknown;
        }
        if (console.IsCancelled())
            return WizardStatus::Quit;
        plan.detectedPcEdition = edRes.edition;

        if (edRes.edition != PcDowngrade::EditionUnknown && edRes.edition != PcDowngrade::Edition10) {
            std::printf("Detected %s (%s).\n", PcDowngrade::EditionName(edRes.edition), edRes.detail.c_str());
            if (PcDowngrade::EditionNeedsProvider(edRes.edition, true)) {
                std::string cachedZip = PcDowngrade::DefaultCachePath();
                bool hasLocalPatches = !plan.patchesPath.empty() ||
                                       (!cachedZip.empty() && IsRegularFileNoThrow(cachedZip));
                if (!hasLocalPatches) {
                    std::printf("Downgrading this edition requires %s.\n", PcDowngrade::DEFAULT_PATCHES_FILE);
                    std::printf("Download URL: %s\n", PcDowngrade::DEFAULT_PATCHES_URL);
                    if (!cachedZip.empty())
                        std::printf("Cache path:   %s\n", cachedZip.c_str());
                    std::printf("Drag-and-drop %s (or an extracted patches folder), or press Enter to pick another source: ",
                                PcDowngrade::DEFAULT_PATCHES_FILE);
                    std::fflush(stdout);
                    std::string patchLine;
                    if (!ReadLineFromStdin(&patchLine) || console.IsCancelled())
                        return WizardStatus::Quit;
                    std::string patchPath = ExpandHomePath(CleanUserPath(patchLine));
                    if (patchPath.empty())
                        continue;
                    PcDowngrade::PatchSourceOptions pOpts;
                    pOpts.path = patchPath;
                    pOpts.cancel = &console.CancelFlag();
                    std::string pErr;
                    if (!PcDowngrade::OpenPatchProvider(pOpts, &pErr)) {
                        if (console.IsCancelled())
                            return WizardStatus::Quit;
                        PrintError(console, pErr);
                        continue;
                    }
                    plan.patchesPath = patchPath;
                } else if (plan.patchesPath.empty()) {
                    std::printf("Using cached patches: %s\n", cachedZip.c_str());
                }
            }
            plan.mode = WizardMode::PcPrepareSd;
            plan.inputPath = resolved;
            break;
        }

        if (insp.status == TexCacheHost::GameStatus::UnverifiedOrModified) {
            PrintWarning(console, "This folder does not match a clean PC 1.0 install.");
            if (!insp.detail.empty())
                std::printf("  Details: %s\n", insp.detail.c_str());
            std::printf("  The 3DS port requires a downgraded PC 1.0 install (see docs/01-downgrade-pc-1.0.md).\n");
            std::printf("Continue anyway? [y/N]: ");
            std::fflush(stdout);
            std::string answer;
            if (!ReadLineFromStdin(&answer) || console.IsCancelled())
                return WizardStatus::Quit;
            std::string ansTrim = TrimAscii(answer);
            if (!EqualsNoCase(ansTrim, "y") && !EqualsNoCase(ansTrim, "yes"))
                continue;
        } else {
            std::printf("Selected: %s\n", resolved.c_str());
        }
        plan.mode = WizardMode::PcTexCache;
        plan.inputPath = resolved;
        break;
    }

    // Step 2: Select output folder.
    std::printf("\n");
    std::vector<OutputCandidate> outCandidates;
    if (plan.mode == WizardMode::Ps2Iso) {
        PrintStepHeader(console, "2/3 Select output folder for converted PS2 game data");
        std::printf("Choose a new or empty folder to write the converted 3DS game folder (copy to SD:/3ds/gtasa-ps2/).\n");
        outCandidates = DiscoverPs2OutputCandidates(plan.inputPath, cwd);
    } else if (plan.mode == WizardMode::PcPrepareSd) {
        PrintStepHeader(console, "2/3 Select output folder for downgraded 3DS game data");
        std::printf("Choose a folder outside your PC install to write downgraded 3DS files (copy to SD:/3ds/gtasa/).\n");
        outCandidates = DiscoverPcSdOutputCandidates(plan.inputPath, cwd);
    } else {
        PrintStepHeader(console, "2/3 Select output folder for textures.cache");
        std::printf("Choose where to write %s (must be outside your game folder).\n", TexCacheHost::CACHE_FILE);
        outCandidates = DiscoverOutputCandidates(plan.inputPath, cwd);
    }

    if (!outCandidates.empty()) {
        std::printf("Type a number from the list below, or drag-and-drop a folder into this window and press Enter:\n\n");
        for (size_t i = 0; i < outCandidates.size(); i++) {
            std::printf("  [%u] %s\n      %s\n", (unsigned)(i + 1), outCandidates[i].path.c_str(),
                        outCandidates[i].label.c_str());
        }
        std::printf("  [M] Enter a different output folder (or drag-and-drop a folder here)\n\n");
    }

    std::string selectedOutputDir;
    for (;;) {
        if (console.IsCancelled())
            return WizardStatus::Quit;
        if (!outCandidates.empty()) {
            std::printf("Output folder [1] (or 'q' to quit): ");
        } else {
            std::printf("Output folder path (or 'q' to quit): ");
        }
        std::fflush(stdout);

        std::string line;
        if (!ReadLineFromStdin(&line) || console.IsCancelled())
            return WizardStatus::Quit;
        std::string trimmed = TrimAscii(line);

        if (EqualsNoCase(trimmed, "q") || EqualsNoCase(trimmed, "quit") || EqualsNoCase(trimmed, "exit"))
            return WizardStatus::Quit;

        std::string chosen;
        if (trimmed.empty()) {
            if (!outCandidates.empty()) {
                chosen = outCandidates[0].path;
            } else {
                PrintError(console, "Please enter an output folder path.");
                continue;
            }
        } else if (EqualsNoCase(trimmed, "m")) {
            std::printf("Paste or drag-and-drop the output folder path: ");
            std::fflush(stdout);
            if (!ReadLineFromStdin(&line) || console.IsCancelled())
                return WizardStatus::Quit;
            chosen = ExpandHomePath(CleanUserPath(line));
        } else if (IsAllDigits(trimmed) && !outCandidates.empty()) {
            errno = 0;
            unsigned long idx = std::strtoul(trimmed.c_str(), nullptr, 10);
            if (errno == 0 && idx >= 1 && idx <= outCandidates.size()) {
                chosen = outCandidates[idx - 1].path;
            } else {
                PrintError(console, "Please enter a number between 1 and " +
                                        std::to_string(outCandidates.size()) + ", or paste a folder path.");
                continue;
            }
        } else {
            chosen = ExpandHomePath(CleanUserPath(line));
        }

        if (chosen.empty()) {
            PrintError(console, "Please enter a valid output folder path.");
            continue;
        }

        std::string normOut = chosen;
        if (plan.mode == WizardMode::PcTexCache) {
            bool stripped = false;
            normOut = TexCacheHost::NormalizeOutputDirectory(chosen, &stripped);
            if (normOut.empty()) {
                PrintError(console, "Please enter a valid output folder path.");
                continue;
            }
            if (stripped)
                std::printf("Note: stripped filename; output folder is %s\n", normOut.c_str());
        }

        if (plan.mode == WizardMode::Ps2Iso) {
            std::error_code stEc;
            const fs::path normOutFs = PathUtil::PathFromUtf8(normOut);
            fs::file_status st = fs::status(normOutFs, stEc);
            if (!stEc && fs::exists(st)) {
                if (!fs::is_directory(st)) {
                    PrintError(console, "Output path already exists and is not a folder: " + normOut);
                    continue;
                }
                std::error_code itEc;
                fs::directory_iterator it(normOutFs, itEc);
                if (!itEc && it != fs::directory_iterator()) {
                    PrintError(console, "Output folder already exists and is not empty. Choose a new or empty folder.");
                    continue;
                }
            }
        } else {
            if (IsPathInsideOrEqual(normOut, plan.inputPath)) {
                PrintError(console, "Output folder cannot be inside the game folder. "
                                    "Pick a separate folder so your PC game files stay untouched.");
                continue;
            }
        }

        uint64_t needBytes = RECOMMENDED_FREE_BYTES;
        const char *needDesc = "750 MiB is recommended for textures.cache";
        if (plan.mode == WizardMode::Ps2Iso) {
            needBytes = RECOMMENDED_PS2_FREE_BYTES;
            needDesc = "3.5 GiB is recommended for converted PS2 data + textures.cache";
        } else if (plan.mode == WizardMode::PcPrepareSd) {
            needBytes = RECOMMENDED_PC_SD_FREE_BYTES;
            needDesc = "5.5 GiB is recommended for downgraded PC files + textures.cache";
        }
        uint64_t freeBytes = 0;
        if (TexCacheHost::QueryFreeDiskBytes(normOut, &freeBytes) && freeBytes < needBytes) {
            PrintWarning(console, "Only " + FormatBytes(freeBytes) + " free at " + normOut + " (at least " +
                                      needDesc + ").");
            std::printf("Continue anyway? [y/N]: ");
            std::fflush(stdout);
            std::string answer;
            if (!ReadLineFromStdin(&answer) || console.IsCancelled())
                return WizardStatus::Quit;
            std::string ansTrim = TrimAscii(answer);
            if (!EqualsNoCase(ansTrim, "y") && !EqualsNoCase(ansTrim, "yes"))
                continue;
        }

        selectedOutputDir = normOut;
        break;
    }

    // Step 3: Confirm settings.
    unsigned defaultCores = std::max(1u, std::thread::hardware_concurrency());
    for (;;) {
        if (console.IsCancelled())
            return WizardStatus::Quit;

        std::printf("\n");
        PrintStepHeader(console, "3/3 Confirm settings");
        if (plan.mode == WizardMode::Ps2Iso) {
            std::printf("  Source ISO:     %s (%s)\n", plan.inputPath.c_str(), plan.detectedPs2Disc.serial.c_str());
            std::printf("  Output folder:  %s\n", selectedOutputDir.c_str());
            if (plan.jobs == 0)
                std::printf("  Worker threads: %u (all cores)\n", defaultCores);
            else
                std::printf("  Worker threads: %u (custom)\n", plan.jobs);
            std::printf("  Texture cache:  %s\n",
                        plan.skipTexCache ? "Skip (--no-texcache)"
                                          : "Generate texcache/textures.cache (recommended)");
            std::printf("\nPress Enter to start, 'j' for threads, 't' to toggle texture cache, or 'q' to quit: ");
        } else if (plan.mode == WizardMode::PcPrepareSd) {
            std::printf("  Source folder:  %s (%s)\n", plan.inputPath.c_str(),
                        PcDowngrade::EditionName(plan.detectedPcEdition));
            std::printf("  Output folder:  %s\n", selectedOutputDir.c_str());
            if (PcDowngrade::EditionNeedsProvider(plan.detectedPcEdition, true)) {
                std::string pSrc = plan.patchesPath.empty() ? PcDowngrade::DefaultCachePath() : plan.patchesPath;
                std::printf("  Patches:        %s\n", pSrc.c_str());
            }
            if (plan.jobs == 0)
                std::printf("  Worker threads: %u (all cores)\n", defaultCores);
            else
                std::printf("  Worker threads: %u (custom)\n", plan.jobs);
            std::printf("  Texture cache:  %s\n",
                        plan.skipTexCache ? "Skip (--no-texcache)"
                                          : "Generate texcache/textures.cache (recommended)");
            std::printf("\nPress Enter to start, 'j' for threads, 't' to toggle texture cache, or 'q' to quit: ");
        } else {
            std::string targetCacheFile = JoinPath(selectedOutputDir, TexCacheHost::CACHE_FILE);
            bool existingCache = IsRegularFileNoThrow(targetCacheFile);
            uint64_t existingSize = 0;
            if (existingCache) {
                std::error_code sizeEc;
                existingSize = fs::file_size(PathUtil::PathFromUtf8(targetCacheFile), sizeEc);
                if (sizeEc)
                    existingSize = 0;
            }
            std::printf("  Game folder:    %s\n", plan.inputPath.c_str());
            std::printf("  Output file:    %s\n", targetCacheFile.c_str());
            if (plan.jobs == 0)
                std::printf("  Worker threads: %u (all cores)\n", defaultCores);
            else
                std::printf("  Worker threads: %u (custom)\n", plan.jobs);
            std::printf("  Mode:           %s\n",
                        plan.rebuild ? "Full rebuild (ignore existing cache)"
                                     : "Incremental (reuse unchanged entries)");
            if (existingCache) {
                std::printf("  Existing cache: found (%s) - %s\n", FormatBytes(existingSize).c_str(),
                            plan.rebuild ? "will be rebuilt from scratch"
                                         : "matching entries will be reused");
            } else {
                std::printf("  Existing cache: none (fresh conversion)\n");
            }
            std::printf("\nPress Enter to start, type 'j' to change threads, 'r' to toggle rebuild, or 'q' to quit: ");
        }
        std::fflush(stdout);

        std::string line;
        if (!ReadLineFromStdin(&line) || console.IsCancelled())
            return WizardStatus::Quit;
        std::string trimmed = TrimAscii(line);

        if (trimmed.empty()) {
            plan.outputDirectory = selectedOutputDir;
            *outPlan = std::move(plan);
            std::printf("\n");
            return WizardStatus::Start;
        }
        if (EqualsNoCase(trimmed, "q") || EqualsNoCase(trimmed, "quit") || EqualsNoCase(trimmed, "exit"))
            return WizardStatus::Quit;
        if (plan.mode == WizardMode::PcTexCache && EqualsNoCase(trimmed, "r")) {
            plan.rebuild = !plan.rebuild;
            continue;
        }
        if (plan.mode != WizardMode::PcTexCache && EqualsNoCase(trimmed, "t")) {
            plan.skipTexCache = !plan.skipTexCache;
            continue;
        }
        if (EqualsNoCase(trimmed, "j")) {
            std::printf("Worker threads (1-256, press Enter for default %u): ", defaultCores);
            std::fflush(stdout);
            std::string jobsLine;
            if (!ReadLineFromStdin(&jobsLine) || console.IsCancelled())
                return WizardStatus::Quit;
            std::string jobsTrim = TrimAscii(jobsLine);
            if (jobsTrim.empty()) {
                plan.jobs = 0;
            } else {
                unsigned parsed = 0;
                std::string err;
                if (ParseJobsArgument(jobsTrim.c_str(), &parsed, &err)) {
                    plan.jobs = parsed;
                } else {
                    PrintError(console, err);
                }
            }
            continue;
        }
        if (plan.mode == WizardMode::PcTexCache)
            std::printf("Unrecognized choice. Press Enter to start, 'j' for threads, 'r' for rebuild, or 'q' to quit.\n");
        else
            std::printf("Unrecognized choice. Press Enter to start, 'j' for threads, 't' for texture cache, or 'q' to quit.\n");
    }
}

}  // namespace TexCacheUi
