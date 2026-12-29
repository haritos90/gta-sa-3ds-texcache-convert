#include "texcache_host.h"

#include "texcache.h"
#include "texcache_generate.h"
#include "utf8_path.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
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
#include <direct.h>
#include <fcntl.h>
#include <io.h>

#ifndef THREAD_PRIORITY_BELOW_NORMAL
#define THREAD_PRIORITY_BELOW_NORMAL (-1)
#endif
#ifndef ERROR_SHARING_VIOLATION
#define ERROR_SHARING_VIOLATION 32L
#endif
#ifndef ERROR_ACCESS_DENIED
#define ERROR_ACCESS_DENIED 5L
#endif
#ifndef ERROR_FILE_EXISTS
#define ERROR_FILE_EXISTS 80L
#endif
#ifndef ERROR_ALREADY_EXISTS
#define ERROR_ALREADY_EXISTS 183L
#endif
#ifndef MOVEFILE_REPLACE_EXISTING
#define MOVEFILE_REPLACE_EXISTING 0x00000001
#endif
#ifndef MOVEFILE_WRITE_THROUGH
#define MOVEFILE_WRITE_THROUGH 0x00000008
#endif
#ifndef FILE_NAME_NORMALIZED
#define FILE_NAME_NORMALIZED 0x0
#endif
#else
#include <dirent.h>
#include <fcntl.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cwchar>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <system_error>
#include <thread>
#include <tuple>

namespace TexCacheHost {

namespace {

const size_t WINDOW = 256;
const uint32_t MAX_SECTORS = 1u << 24;
const unsigned MAX_THREADS = 256;
const unsigned MAX_WALK_DEPTH = 8;
const char MAIN_SCM_SHA256[] = "601def3baae766ce6a23e2f0b9b48f6b33c9a64e2fc32eb4f22ddea8b868b0fa";
const char TRAK_LKUP_MD5_A[] = "78c9a387cd645327f40db34cddb4f54e";
const char TRAK_LKUP_MD5_B[] = "528e75d663b8bae072a01351081a2145";

void Logf(FILE *log, const char *format, ...)
{
    if (!log)
        return;
    va_list args;
    va_start(args, format);
    vfprintf(log, format, args);
    va_end(args);
    fflush(log);
}

unsigned ResolveThreads(unsigned requested)
{
    unsigned count = requested ? requested : std::max(1u, std::thread::hardware_concurrency());
    if (count < 1)
        count = 1;
    if (count > MAX_THREADS)
        count = MAX_THREADS;
    return count;
}

void LowerWorkerPriority()
{
#ifdef _WIN32
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#endif
}

void RemoveFilePath(const std::string &path)
{
#ifdef _WIN32
    std::wstring wide;
    if (PathUtil::Utf8ToWide(path, &wide))
        _wunlink(wide.c_str());
#else
    unlink(path.c_str());
#endif
}

int CompareNoCase(const char *left, const char *right)
{
#ifdef _WIN32
    return _stricmp(left, right);
#else
    return strcasecmp(left, right);
#endif
}

int CompareNoCaseN(const char *left, const char *right, size_t count)
{
#ifdef _WIN32
    return _strnicmp(left, right, count);
#else
    return strncasecmp(left, right, count);
#endif
}

bool IsSeparator(char value)
{
#ifdef _WIN32
    return value == '/' || value == '\\';
#else
    return value == '/';
#endif
}

#ifdef _WIN32
std::string WinError(DWORD code)
{
    wchar_t *buffer = nullptr;
    DWORD length = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
                                      FORMAT_MESSAGE_IGNORE_INSERTS,
                                  nullptr, code, 0, reinterpret_cast<LPWSTR>(&buffer), 0, nullptr);
    std::string message;
    if (length && buffer && PathUtil::WideToUtf8(buffer, length, &message)) {
        while (!message.empty() && (message.back() == '\r' || message.back() == '\n' || message.back() == ' '))
            message.pop_back();
    } else {
        message = "error " + std::to_string((unsigned long)code);
    }
    if (buffer)
        LocalFree(buffer);
    return message;
}

std::string StripTrailingSeparators(std::string path)
{
    while (path.size() > 1 && IsSeparator(path.back())) {
        if (path.size() == 3 && isalpha((unsigned char)path[0]) && path[1] == ':')
            break;
        path.pop_back();
    }
    return path;
}

// Retry atomic file replacement when antivirus scanners hold transient handles.
bool MoveReplaceWithRetry(const std::string &source, const std::string &destination, DWORD *lastError)
{
    std::wstring wideSrc, wideDst;
    if (!PathUtil::Utf8ToWide(source, &wideSrc) || !PathUtil::Utf8ToWide(destination, &wideDst)) {
        if (lastError)
            *lastError = ERROR_INVALID_NAME;
        return false;
    }
    const int maxRetries = 20;
    for (int attempt = 0; attempt <= maxRetries; attempt++) {
        if (MoveFileExW(wideSrc.c_str(), wideDst.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            if (lastError)
                *lastError = ERROR_SUCCESS;
            return true;
        }
        DWORD code = GetLastError();
        if (lastError)
            *lastError = code;
        if (code != ERROR_SHARING_VIOLATION && code != ERROR_ACCESS_DENIED)
            return false;
        if (attempt < maxRetries)
            Sleep(100);
    }
    return false;
}
#endif

class MappedFile {
public:
    ~MappedFile() { Close(); }

    bool Open(const std::string &path, std::string *error)
    {
        Close();
#ifdef _WIN32
        std::wstring wide;
        if (!PathUtil::Utf8ToWide(path, &wide)) {
            *error = path + ": invalid UTF-8 path";
            return false;
        }
        file_ = CreateFileW(wide.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file_ == INVALID_HANDLE_VALUE) {
            *error = path + ": " + WinError(GetLastError());
            return false;
        }
        LARGE_INTEGER info;
        if (!GetFileSizeEx(file_, &info) || info.QuadPart < 0) {
            *error = path + ": " + WinError(GetLastError());
            Close();
            return false;
        }
        if ((uint64_t)info.QuadPart > (uint64_t)~(size_t)0) {
            *error = path + ": file too large to map";
            Close();
            return false;
        }
        size = (size_t)info.QuadPart;
        if (size) {
            mapping_ = CreateFileMappingW(file_, nullptr, PAGE_READONLY, 0, 0, nullptr);
            if (!mapping_) {
                *error = path + ": " + WinError(GetLastError());
                Close();
                return false;
            }
            view_ = MapViewOfFile(mapping_, FILE_MAP_READ, 0, 0, 0);
            if (!view_) {
                *error = path + ": " + WinError(GetLastError());
                Close();
                return false;
            }
            data = (const uint8_t *)view_;
        }
        return true;
#else
        errno = 0;
        fd_ = open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd_ < 0) {
            *error = path + ": " + strerror(errno);
            return false;
        }
        struct stat info;
        if (fstat(fd_, &info) != 0) {
            *error = path + ": " + strerror(errno);
            Close();
            return false;
        }
        if (!S_ISREG(info.st_mode)) {
            *error = path + ": not a regular file";
            Close();
            return false;
        }
        if (info.st_size < 0 || (uint64_t)info.st_size > (uint64_t)~(size_t)0) {
            *error = path + ": file too large to map";
            Close();
            return false;
        }
        size = (size_t)info.st_size;
        if (size) {
            map_ = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd_, 0);
            if (map_ == MAP_FAILED) {
                map_ = nullptr;
                *error = path + ": " + strerror(errno);
                Close();
                return false;
            }
            data = (const uint8_t *)map_;
        }
        return true;
#endif
    }

    void Close()
    {
#ifdef _WIN32
        if (view_)
            UnmapViewOfFile(view_);
        if (mapping_)
            CloseHandle(mapping_);
        if (file_ != INVALID_HANDLE_VALUE)
            CloseHandle(file_);
        view_ = nullptr;
        mapping_ = nullptr;
        file_ = INVALID_HANDLE_VALUE;
#else
        if (map_)
            munmap(map_, size);
        if (fd_ >= 0)
            close(fd_);
        map_ = nullptr;
        fd_ = -1;
#endif
        data = nullptr;
        size = 0;
    }

    const uint8_t *data = nullptr;
    size_t size = 0;

private:
#ifdef _WIN32
    HANDLE file_ = INVALID_HANDLE_VALUE;
    HANDLE mapping_ = nullptr;
    void *view_ = nullptr;
#else
    int fd_ = -1;
    void *map_ = nullptr;
#endif
};

struct Source {
    std::string path;
    std::string fullPath;
    uint32_t kind = 0;
    MappedFile file;
    uint32_t entries = 0;
    uint64_t directoryHash = 0;
    size_t firstItem = 0;
    size_t itemCount = 0;
};

struct Item {
    size_t source = 0;
    TexCache::PackSlot slot;
    const uint8_t *data = nullptr;
    size_t bytes = 0;
    bool inRange = true;
    bool reuse = false;
    const uint8_t *reuseData = nullptr;
    TexCache::Buffer native;
    TexCache::ConvertStats stats;
    double seconds = 0;
    bool done = false;
};

typedef std::tuple<uint32_t, uint32_t, std::string> SlotKey;

struct OldSection {
    TexCache::PackSection section;
    std::vector<TexCache::PackSlot> slots;
    std::map<SlotKey, size_t> index;
};

struct OldPack {
    MappedFile file;
    TexCache::PackHeader header;
    std::map<std::string, OldSection> sections;
    bool valid = false;
};

std::string Join(const std::string &folder, const std::string &name)
{
    if (folder.empty())
        return name;
    if (name.empty())
        return folder;
    return IsSeparator(folder.back()) ? folder + name : folder + "/" + name;
}

std::string Lowercase(std::string text)
{
    for (size_t i = 0; i < text.size(); i++)
        if (text[i] >= 'A' && text[i] <= 'Z')
            text[i] = (char)(text[i] - 'A' + 'a');
    return text;
}

std::string Normalize(const std::string &path)
{
    std::vector<char> output(path.size() + 1);
    TexCache::NormalizePath(path.c_str(), output.data(), output.size());
    return output.data();
}

#ifdef _WIN32
bool IsDirectory(const std::string &path)
{
    std::wstring wide;
    if (!PathUtil::Utf8ToWide(path, &wide))
        return false;
    DWORD attrs = GetFileAttributesW(wide.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

bool IsFile(const std::string &path)
{
    std::wstring wide;
    if (!PathUtil::Utf8ToWide(path, &wide))
        return false;
    DWORD attrs = GetFileAttributesW(wide.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

bool IsSymlink(const std::string &path)
{
    std::wstring wide;
    if (!PathUtil::Utf8ToWide(path, &wide))
        return false;
    DWORD attrs = GetFileAttributesW(wide.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
}

bool PathExists(const std::string &path)
{
    std::wstring wide;
    if (!PathUtil::Utf8ToWide(path, &wide))
        return false;
    return GetFileAttributesW(wide.c_str()) != INVALID_FILE_ATTRIBUTES;
}

std::vector<std::string> ListDirectory(const std::string &path)
{
    std::vector<std::string> names;
    if (path.empty())
        return names;
    std::string pattern = IsSeparator(path.back()) ? path + "*" : path + "\\*";
    std::wstring widePattern;
    if (!PathUtil::Utf8ToWide(pattern, &widePattern))
        return names;
    WIN32_FIND_DATAW entry;
    HANDLE handle = FindFirstFileW(widePattern.c_str(), &entry);
    if (handle == INVALID_HANDLE_VALUE)
        return names;
    do {
        if (wcscmp(entry.cFileName, L".") != 0 && wcscmp(entry.cFileName, L"..") != 0) {
            std::string utf8Name;
            if (PathUtil::WideToUtf8(entry.cFileName, wcslen(entry.cFileName), &utf8Name))
                names.push_back(std::move(utf8Name));
        }
    } while (FindNextFileW(handle, &entry));
    FindClose(handle);
    std::sort(names.begin(), names.end());
    return names;
}
#else
bool IsDirectory(const std::string &path)
{
    struct stat info;
    return stat(path.c_str(), &info) == 0 && S_ISDIR(info.st_mode);
}

bool IsFile(const std::string &path)
{
    struct stat info;
    return stat(path.c_str(), &info) == 0 && S_ISREG(info.st_mode);
}

bool IsSymlink(const std::string &path)
{
    struct stat info;
    return lstat(path.c_str(), &info) == 0 && S_ISLNK(info.st_mode);
}

bool PathExists(const std::string &path)
{
    struct stat info;
    return stat(path.c_str(), &info) == 0;
}

std::vector<std::string> ListDirectory(const std::string &path)
{
    std::vector<std::string> names;
    DIR *directory = opendir(path.c_str());
    if (!directory)
        return names;
    while (struct dirent *entry = readdir(directory))
        if (strcmp(entry->d_name, ".") && strcmp(entry->d_name, ".."))
            names.push_back(entry->d_name);
    closedir(directory);
    std::sort(names.begin(), names.end());
    return names;
}
#endif

std::string ParentDirectory(const std::string &path)
{
    if (path.empty())
        return std::string();
    std::string trimmed = path;
    while (trimmed.size() > 1 && IsSeparator(trimmed.back())) {
#ifdef _WIN32
        if (trimmed.size() == 3 && isalpha((unsigned char)trimmed[0]) && trimmed[1] == ':')
            break;
#endif
        trimmed.pop_back();
    }
#ifdef _WIN32
    if (trimmed.size() == 3 && isalpha((unsigned char)trimmed[0]) && trimmed[1] == ':' && IsSeparator(trimmed[2]))
        return std::string();
    if (trimmed.size() == 2 && isalpha((unsigned char)trimmed[0]) && trimmed[1] == ':')
        return std::string();
    size_t sep = trimmed.find_last_of("/\\");
#else
    if (trimmed == "/")
        return std::string();
    size_t sep = trimmed.find_last_of('/');
#endif
    if (sep == std::string::npos)
        return std::string();
    if (sep == 0)
        return trimmed.substr(0, 1);
#ifdef _WIN32
    if (sep == 2 && isalpha((unsigned char)trimmed[0]) && trimmed[1] == ':')
        return trimmed.substr(0, 3);
#endif
    return trimmed.substr(0, sep);
}

std::vector<std::string> SplitPath(const std::string &path)
{
    std::vector<std::string> parts;
    std::string part;
    for (size_t i = 0; i <= path.size(); i++) {
        if (i == path.size() || path[i] == '/' || path[i] == '\\') {
            if (!part.empty())
                parts.push_back(part);
            part.clear();
        } else {
            part += path[i];
        }
    }
    return parts;
}

bool IsSafeRelativePath(const std::string &path)
{
    if (path.empty() || path.find('\0') != std::string::npos)
        return false;
    if (path[0] == '/' || path[0] == '\\')
        return false;
    if (path.size() >= 2 && isalpha((unsigned char)path[0]) && path[1] == ':')
        return false;
    for (const std::string &part : SplitPath(path)) {
        if (part == "..")
            return false;
    }
    return true;
}

// Relative path with on-disk spelling, or empty
std::string ResolveCase(const std::string &root, const std::string &relative)
{
    if (!IsSafeRelativePath(relative))
        return std::string();
    std::string resolved;
    for (const std::string &part : SplitPath(relative)) {
        std::string direct = Join(resolved, part);
        if (PathExists(Join(root, direct))) {
            resolved = direct;
            continue;
        }
        bool found = false;
        for (const std::string &name : ListDirectory(Join(root, resolved))) {
            if (!CompareNoCase(name.c_str(), part.c_str())) {
                resolved = Join(resolved, name);
                found = true;
                break;
            }
        }
        if (!found)
            return std::string();
    }
    return resolved;
}

std::string RealPath(const std::string &path)
{
#ifdef _WIN32
    if (path.empty())
        return std::string();
    std::wstring wide;
    if (!PathUtil::Utf8ToWide(path, &wide))
        return std::string();
    HANDLE handle = CreateFileW(wide.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (handle != INVALID_HANDLE_VALUE) {
        DWORD needed = GetFinalPathNameByHandleW(handle, nullptr, 0, FILE_NAME_NORMALIZED);
        std::string finalUtf8;
        if (needed > 0 && needed < 32768) {
            std::wstring buf(needed, L'\0');
            DWORD got = GetFinalPathNameByHandleW(handle, &buf[0], needed, FILE_NAME_NORMALIZED);
            if (got > 0 && got < needed) {
                buf.resize(got);
                if (buf.compare(0, 8, L"\\\\?\\UNC\\") == 0)
                    buf = L"\\\\" + buf.substr(8);
                else if (buf.compare(0, 4, L"\\\\?\\") == 0)
                    buf = buf.substr(4);
                PathUtil::WideToUtf8(buf, &finalUtf8);
            }
        }
        CloseHandle(handle);
        if (!finalUtf8.empty())
            return StripTrailingSeparators(finalUtf8);
    }
    wchar_t *resolved = _wfullpath(nullptr, wide.c_str(), 0);
    if (!resolved)
        return std::string();
    std::string result;
    bool converted = PathUtil::WideToUtf8(resolved, wcslen(resolved), &result);
    free(resolved);
    if (!converted)
        return std::string();
    result = StripTrailingSeparators(result);
    return PathExists(result) ? result : std::string();
#else
    char buffer[PATH_MAX];
    return realpath(path.c_str(), buffer) ? std::string(buffer) : std::string();
#endif
}

bool Inside(const std::string &path, const std::string &root)
{
#ifdef _WIN32
    if (root.empty() || path.size() < root.size())
        return false;
    if (_strnicmp(path.c_str(), root.c_str(), root.size()) != 0)
        return false;
    return path.size() == root.size() || IsSeparator(root.back()) || IsSeparator(path[root.size()]);
#else
    return path == root || (path.size() > root.size() && path.compare(0, root.size(), root) == 0 &&
                            (root.back() == '/' || path[root.size()] == '/'));
#endif
}

// Absolute path through the deepest existing ancestor
std::string ProspectivePath(const std::string &path)
{
#ifdef _WIN32
    if (path.empty()) {
        wchar_t *cwd = _wgetcwd(nullptr, 0);
        if (!cwd)
            return std::string();
        std::string result;
        bool converted = PathUtil::WideToUtf8(cwd, wcslen(cwd), &result);
        free(cwd);
        return converted ? StripTrailingSeparators(result) : std::string();
    }
    std::wstring wide;
    if (!PathUtil::Utf8ToWide(path, &wide))
        return std::string();
    wchar_t *resolved = _wfullpath(nullptr, wide.c_str(), 0);
    if (!resolved)
        return std::string();
    std::string full;
    bool converted = PathUtil::WideToUtf8(resolved, wcslen(resolved), &full);
    free(resolved);
    if (!converted)
        return std::string();
    full = StripTrailingSeparators(full);
    std::string probe = full;
    std::vector<std::string> tail;
    while (!probe.empty()) {
        std::string real = RealPath(probe);
        if (!real.empty()) {
            for (size_t i = tail.size(); i-- > 0;)
                real = Join(real, tail[i]);
            return StripTrailingSeparators(real);
        }
        std::string parent = ParentDirectory(probe);
        if (parent.empty() || parent == probe)
            break;
        size_t sep = probe.find_last_of("/\\");
        if (sep == std::string::npos || sep + 1 >= probe.size())
            break;
        tail.push_back(probe.substr(sep + 1));
        probe = parent;
    }
    return full;
#else
    std::string absolute = path;
    if (absolute.empty() || absolute[0] != '/') {
        char cwd[PATH_MAX];
        if (!getcwd(cwd, sizeof(cwd)))
            return std::string();
        absolute = Join(cwd, absolute);
    }
    std::vector<std::string> parts;
    for (const std::string &part : SplitPath(absolute)) {
        if (part == ".")
            continue;
        if (part == "..") {
            if (!parts.empty())
                parts.pop_back();
            continue;
        }
        parts.push_back(part);
    }
    for (size_t count = parts.size() + 1; count-- > 0;) {
        std::string prefix = "/";
        for (size_t i = 0; i < count; i++)
            prefix = Join(prefix, parts[i]);
        std::string real = RealPath(prefix);
        if (real.empty())
            continue;
        for (size_t i = count; i < parts.size(); i++)
            real = Join(real, parts[i]);
        return real;
    }
    return std::string();
#endif
}

bool MakeDirectories(const std::string &path)
{
    if (path.empty())
        return false;
#ifdef _WIN32
    if (IsDirectory(path))
        return true;
    std::string current;
    size_t pos = 0;
    if (path.size() >= 2 && IsSeparator(path[0]) && IsSeparator(path[1])) {
        // Skip the UNC server and share root before creating subdirectories.
        pos = 2;
        while (pos < path.size() && !IsSeparator(path[pos]))
            pos++;
        while (pos < path.size() && IsSeparator(path[pos]))
            pos++;
        while (pos < path.size() && !IsSeparator(path[pos]))
            pos++;
        current = path.substr(0, pos);
    } else if (path.size() >= 2 && isalpha((unsigned char)path[0]) && path[1] == ':') {
        pos = 2;
        if (pos < path.size() && IsSeparator(path[pos]))
            pos++;
        current = path.substr(0, pos);
    } else if (IsSeparator(path[0])) {
        pos = 1;
        current = path.substr(0, 1);
    }
    while (pos < path.size()) {
        while (pos < path.size() && IsSeparator(path[pos]))
            pos++;
        if (pos >= path.size())
            break;
        size_t start = pos;
        while (pos < path.size() && !IsSeparator(path[pos]))
            pos++;
        std::string part = path.substr(start, pos - start);
        if (part == ".")
            continue;
        if (!current.empty() && !IsSeparator(current.back()) && current.back() != ':')
            current += '\\';
        current += part;
        if (!IsDirectory(current)) {
            std::wstring wideCur;
            if (!PathUtil::Utf8ToWide(current, &wideCur))
                return false;
            if (_wmkdir(wideCur.c_str()) != 0 && errno != EEXIST)
                return false;
        }
    }
    return IsDirectory(path);
#else
    std::string current = path[0] == '/' ? "/" : "";
    for (const std::string &part : SplitPath(path)) {
        current = Join(current, part);
        if (mkdir(current.c_str(), 0755) != 0 && errno != EEXIST)
            return false;
    }
    return IsDirectory(path);
#endif
}

#ifdef _WIN32
bool WriteAll(FILE *file, const void *data, size_t bytes)
{
    return !bytes || fwrite(data, 1, bytes, file) == bytes;
}

bool WriteAllAt(FILE *file, const void *data, size_t bytes, int64_t offset)
{
    return _fseeki64(file, offset, SEEK_SET) == 0 && WriteAll(file, data, bytes);
}
#else
bool WriteAll(int file, const void *data, size_t bytes)
{
    const uint8_t *cursor = (const uint8_t *)data;
    while (bytes) {
        ssize_t written = write(file, cursor, bytes);
        if (written < 0 && errno == EINTR)
            continue;
        if (written <= 0)
            return false;
        cursor += written;
        bytes -= (size_t)written;
    }
    return true;
}

bool WriteAllAt(int file, const void *data, size_t bytes, off_t offset)
{
    const uint8_t *cursor = (const uint8_t *)data;
    while (bytes) {
        ssize_t written = pwrite(file, cursor, bytes, offset);
        if (written < 0 && errno == EINTR)
            continue;
        if (written <= 0)
            return false;
        cursor += written;
        bytes -= (size_t)written;
        offset += written;
    }
    return true;
}
#endif

uint32_t Sectors(uint64_t bytes)
{
    return (uint32_t)((bytes + TexCache::SECTOR_BYTES - 1) / TexCache::SECTOR_BYTES);
}

double Seconds(std::chrono::steady_clock::time_point start)
{
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}

std::vector<std::string> ImgCandidates(const std::string &game)
{
    std::vector<std::string> candidates;
    candidates.push_back("models/gta3.img");
    candidates.push_back("models/gta_int.img");
    std::string dat = ResolveCase(game, "data/gta.dat");
    if (!dat.empty()) {
        FILE *file = PathUtil::OpenFileUtf8(Join(game, dat), "rb");
        char line[512];
        while (file && fgets(line, sizeof(line), file)) {
            if (strncmp(line, "IMG", 3) != 0 || (line[3] != ' ' && line[3] != '\t'))
                continue;
            const char *p = line + 3;
            while (*p == ' ' || *p == '\t')
                p++;
            std::string path(p);
            while (!path.empty() &&
                   (path.back() == '\r' || path.back() == '\n' || path.back() == ' ' || path.back() == '\t'))
                path.pop_back();
            if (IsSafeRelativePath(path))
                candidates.push_back(path);
        }
        if (file)
            fclose(file);
    }
    candidates.push_back("models/player.img");
    std::vector<std::string> unique;
    for (const std::string &candidate : candidates) {
        bool seen = false;
        for (const std::string &existing : unique)
            seen = seen || Normalize(existing) == Normalize(candidate);
        if (!seen)
            unique.push_back(candidate);
    }
    return unique;
}

void WalkTxd(const std::string &game, const std::string &relative, std::vector<std::string> *files, unsigned depth = 0)
{
    if (depth >= MAX_WALK_DEPTH)
        return;
    for (const std::string &name : ListDirectory(Join(game, relative))) {
        std::string child = Join(relative, name);
        std::string full = Join(game, child);
        if (IsDirectory(full)) {
            // Skip directory symlinks to avoid infinite recursion on cycles.
            if (!IsSymlink(full) && depth + 1 < MAX_WALK_DEPTH)
                WalkTxd(game, child, files, depth + 1);
        } else if (name.size() > 4 && !CompareNoCase(name.c_str() + name.size() - 4, ".txd") && IsFile(full)) {
            files->push_back(child);
        }
    }
}

bool MatchesOnly(const Options &options, const std::string &path)
{
    if (options.only.empty())
        return true;
    for (const std::string &only : options.only)
        if (Normalize(only) == path)
            return true;
    return false;
}

bool Selected(const Options &options, const std::string &path, FILE *log, unsigned *excluded)
{
    if (!MatchesOnly(options, path))
        return false;
    if (TexCache::IsExcludedSource(path.c_str())) {
        if (excluded)
            (*excluded)++;
        if (options.verbose)
            Logf(log, "texcache: %s excluded: locked for CPU reads\n", path.c_str());
        return false;
    }
    return true;
}

void SetName(TexCache::PackSlot *slot, const char *name)
{
    memset(slot->name, 0, sizeof(slot->name));
    strncpy(slot->name, name, sizeof(slot->name));
}

std::string ItemLabel(const Source &source, const Item &item)
{
    if (source.kind == TexCache::SECTION_LOOSE)
        return source.path;
    return source.path + ":" + std::string(item.slot.name, strnlen(item.slot.name, 24));
}

bool AddImg(const std::string &game, const std::string &candidate, std::vector<std::unique_ptr<Source>> *sources,
            std::vector<std::unique_ptr<Item>> *items, FILE *log)
{
    std::string relative = ResolveCase(game, candidate);
    if (relative.empty())
        return true;
    std::unique_ptr<Source> source(new Source);
    source->path = Normalize(candidate);
    source->fullPath = Join(game, relative);
    source->kind = TexCache::SECTION_IMG;
    std::string error;
    if (!source->file.Open(source->fullPath, &error)) {
        Logf(log, "texcache: %s\n", error.c_str());
        return false;
    }
    uint32_t count;
    int status = TexCache::ReadImgCount(source->file.data, source->file.size, &count);
    std::vector<TexCache::ImgEntry> entries(count);
    if (status == TexCache::OK)
        status = TexCache::ParseImgDirectory(source->file.data, source->file.size, entries.data(), count);
    if (status != TexCache::OK) {
        Logf(log, "texcache: %s: %s\n", source->path.c_str(), TexCache::StatusText(status));
        return false;
    }
    source->entries = count;
    source->directoryHash =
        TexCache::Fnv1a64(TexCache::FNV_OFFSET, source->file.data, TexCache::ImgDirectoryBytes(count));

    std::vector<size_t> order;
    for (size_t i = 0; i < entries.size(); i++)
        if (TexCache::IsTxdName(entries[i].name))
            order.push_back(i);
    if (order.empty())
        return true;
    std::sort(order.begin(), order.end(), [&](size_t left, size_t right) {
        if (entries[left].sector != entries[right].sector)
            return entries[left].sector < entries[right].sector;
        int names = CompareNoCase(entries[left].name, entries[right].name);
        return names ? names < 0 : left < right;
    });
    source->firstItem = items->size();
    source->itemCount = order.size();
    for (size_t index : order) {
        const TexCache::ImgEntry &entry = entries[index];
        std::unique_ptr<Item> item(new Item);
        item->source = sources->size();
        memset(&item->slot, 0, sizeof(item->slot));
        SetName(&item->slot, entry.name);
        item->slot.sourceSector = entry.sector;
        item->slot.sourceSectors = entry.sectors;
        uint64_t end = ((uint64_t)entry.sector + entry.sectors) * TexCache::SECTOR_BYTES;
        item->inRange = end <= source->file.size;
        if (item->inRange) {
            item->data = source->file.data + (size_t)entry.sector * TexCache::SECTOR_BYTES;
            item->bytes = (size_t)entry.sectors * TexCache::SECTOR_BYTES;
        }
        items->push_back(std::move(item));
    }
    sources->push_back(std::move(source));
    return true;
}

bool AddLoose(const std::string &game, const std::string &relative, std::vector<std::unique_ptr<Source>> *sources,
              std::vector<std::unique_ptr<Item>> *items, FILE *log)
{
    std::unique_ptr<Source> source(new Source);
    source->path = Normalize(relative);
    source->fullPath = Join(game, relative);
    source->kind = TexCache::SECTION_LOOSE;
    source->entries = 1;
    std::string error;
    if (!source->file.Open(source->fullPath, &error)) {
        Logf(log, "texcache: %s\n", error.c_str());
        return false;
    }
    source->firstItem = items->size();
    source->itemCount = 1;
    std::unique_ptr<Item> item(new Item);
    item->source = sources->size();
    memset(&item->slot, 0, sizeof(item->slot));
#ifdef _WIN32
    size_t slash = relative.find_last_of("/\\");
#else
    size_t slash = relative.find_last_of('/');
#endif
    SetName(&item->slot, relative.c_str() + (slash == std::string::npos ? 0 : slash + 1));
    item->slot.sourceSectors = Sectors(source->file.size);
    item->data = source->file.data;
    item->bytes = source->file.size;
    items->push_back(std::move(item));
    sources->push_back(std::move(source));
    return true;
}

void LoadOldPack(const std::string &path, OldPack *old, FILE *log)
{
    if (!IsFile(path))
        return;
    std::string error;
    if (!old->file.Open(path, &error)) {
        Logf(log, "texcache: existing cache ignored: %s\n", error.c_str());
        return;
    }
    int status = TexCache::ReadHeader(old->file.data, old->file.size, &old->header);
    if (status != TexCache::OK) {
        Logf(log, "texcache: existing cache ignored: %s\n", TexCache::StatusText(status));
        return;
    }
    const TexCache::PackHeader &header = old->header;
    if (header.conversionMajor != TexCache::CONVERSION_MAJOR || header.conversionMinor != TexCache::CONVERSION_MINOR ||
        header.conversionPatch != TexCache::CONVERSION_PATCH) {
        Logf(log, "texcache: existing cache ignored: conversion %u.%u.%u, converter %u.%u.%u\n",
             header.conversionMajor, header.conversionMinor, header.conversionPatch, TexCache::CONVERSION_MAJOR,
             TexCache::CONVERSION_MINOR, TexCache::CONVERSION_PATCH);
        return;
    }
    uint64_t sectionEnd = (uint64_t)header.sectionTableSector * TexCache::SECTOR_BYTES +
                          (uint64_t)header.sectionCount * TexCache::SECTION_BYTES;
    uint64_t slotEnd =
        (uint64_t)header.slotTableSector * TexCache::SECTOR_BYTES + (uint64_t)header.slotCount * TexCache::SLOT_BYTES;
    if (sectionEnd > old->file.size || slotEnd > old->file.size) {
        Logf(log, "texcache: existing cache ignored: %s\n", TexCache::StatusText(TexCache::ERR_TRUNCATED));
        return;
    }
    const uint8_t *slots = old->file.data + (size_t)header.slotTableSector * TexCache::SECTOR_BYTES;
    for (uint32_t i = 0; i < header.sectionCount; i++) {
        OldSection entry;
        const uint8_t *data =
            old->file.data + (size_t)header.sectionTableSector * TexCache::SECTOR_BYTES + i * TexCache::SECTION_BYTES;
        if (TexCache::ReadSection(data, &entry.section) != TexCache::OK ||
            (uint64_t)entry.section.firstSlot + entry.section.slotCount > header.slotCount)
            continue;
        for (uint32_t s = 0; s < entry.section.slotCount; s++) {
            TexCache::PackSlot slot;
            if (TexCache::ReadSlot(slots + (size_t)(entry.section.firstSlot + s) * TexCache::SLOT_BYTES, &slot) !=
                TexCache::OK)
                continue;
            char name[25];
            memcpy(name, slot.name, 24);
            name[24] = '\0';
            entry.index[SlotKey(slot.sourceSector, slot.sourceSectors, Lowercase(name))] = entry.slots.size();
            entry.slots.push_back(slot);
        }
        old->sections[entry.section.path] = entry;
    }
    old->valid = true;
}

// Reuse only verified entries matching the requested encoder setting
void CheckReuse(const OldPack &old, const Source &source, Item *item, int encoder)
{
    if (!old.valid)
        return;
    std::map<std::string, OldSection>::const_iterator found = old.sections.find(source.path);
    if (found == old.sections.end() || found->second.section.kind != source.kind)
        return;
    if (source.kind == TexCache::SECTION_LOOSE && found->second.section.sourceBytes != source.file.size)
        return;
    char name[25];
    memcpy(name, item->slot.name, 24);
    name[24] = '\0';
    std::map<SlotKey, size_t>::const_iterator match =
        found->second.index.find(SlotKey(item->slot.sourceSector, item->slot.sourceSectors, Lowercase(name)));
    if (match == found->second.index.end())
        return;
    const TexCache::PackSlot &slot = found->second.slots[match->second];
    if (slot.sourceHash != item->slot.sourceHash)
        return;
    if (slot.state == TexCache::SLOT_UNSUPPORTED) {
        item->slot.state = slot.state;
        item->slot.status = slot.status;
        item->reuse = true;
        return;
    }
    if (!TexCache::SlotUsable(slot) || slot.nativeSector < old.header.dataSector || slot.status != encoder)
        return;
    uint64_t start = (uint64_t)slot.nativeSector * TexCache::SECTOR_BYTES;
    if (start + slot.nativeBytes > old.file.size)
        return;
    const uint8_t *data = old.file.data + start;
    if (TexCache::Crc32(0, data, slot.nativeBytes) != slot.nativeCrc)
        return;
    item->slot.state = slot.state;
    item->slot.status = slot.status;
    item->slot.textureCount = slot.textureCount;
    item->slot.nativeBytes = slot.nativeBytes;
    item->slot.nativeCrc = slot.nativeCrc;
    item->reuseData = data;
    item->reuse = true;
}

std::string HexEncode(const uint8_t *bytes, size_t count)
{
    static const char digits[] = "0123456789abcdef";
    std::string hex;
    hex.reserve(count * 2);
    for (size_t i = 0; i < count; i++) {
        hex.push_back(digits[bytes[i] >> 4]);
        hex.push_back(digits[bytes[i] & 0x0fu]);
    }
    return hex;
}

struct Sha256 {
    uint32_t state[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
    };
    uint8_t buffer[64] = {0};
    size_t buffered = 0;
    uint64_t totalBytes = 0;

    static uint32_t Ror(uint32_t value, unsigned bits)
    {
        return (value >> bits) | (value << (32 - bits));
    }

    void Transform(const uint8_t block[64])
    {
        static const uint32_t k[64] = {
            0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
            0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
            0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
            0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
            0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
            0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
            0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
            0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
        };
        uint32_t w[64];
        for (int i = 0; i < 16; i++)
            w[i] = ((uint32_t)block[i * 4] << 24) | ((uint32_t)block[i * 4 + 1] << 16) |
                   ((uint32_t)block[i * 4 + 2] << 8) | (uint32_t)block[i * 4 + 3];
        for (int i = 16; i < 64; i++) {
            uint32_t s0 = Ror(w[i - 15], 7) ^ Ror(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = Ror(w[i - 2], 17) ^ Ror(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
        uint32_t e = state[4], f = state[5], g = state[6], h = state[7];
        for (int i = 0; i < 64; i++) {
            uint32_t s1 = Ror(e, 6) ^ Ror(e, 11) ^ Ror(e, 25);
            uint32_t ch = (e & f) ^ ((~e) & g);
            uint32_t temp1 = h + s1 + ch + k[i] + w[i];
            uint32_t s0 = Ror(a, 2) ^ Ror(a, 13) ^ Ror(a, 22);
            uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t temp2 = s0 + maj;
            h = g;
            g = f;
            f = e;
            e = d + temp1;
            d = c;
            c = b;
            b = a;
            a = temp1 + temp2;
        }
        state[0] += a;
        state[1] += b;
        state[2] += c;
        state[3] += d;
        state[4] += e;
        state[5] += f;
        state[6] += g;
        state[7] += h;
    }

    void Update(const uint8_t *data, size_t bytes)
    {
        totalBytes += bytes;
        while (bytes > 0) {
            if (buffered == 0 && bytes >= 64) {
                Transform(data);
                data += 64;
                bytes -= 64;
                continue;
            }
            size_t take = std::min<size_t>(64 - buffered, bytes);
            memcpy(buffer + buffered, data, take);
            buffered += take;
            data += take;
            bytes -= take;
            if (buffered == 64) {
                Transform(buffer);
                buffered = 0;
            }
        }
    }

    void Final(uint8_t digest[32])
    {
        uint64_t bits = totalBytes * 8;
        buffer[buffered++] = 0x80u;
        if (buffered > 56) {
            memset(buffer + buffered, 0, 64 - buffered);
            Transform(buffer);
            buffered = 0;
        }
        memset(buffer + buffered, 0, 56 - buffered);
        for (int i = 0; i < 8; i++)
            buffer[56 + i] = (uint8_t)(bits >> (56 - 8 * i));
        Transform(buffer);
        for (int i = 0; i < 8; i++) {
            digest[i * 4] = (uint8_t)(state[i] >> 24);
            digest[i * 4 + 1] = (uint8_t)(state[i] >> 16);
            digest[i * 4 + 2] = (uint8_t)(state[i] >> 8);
            digest[i * 4 + 3] = (uint8_t)state[i];
        }
    }
};

struct Md5 {
    uint32_t state[4] = {0x67452301u, 0xefcdab89u, 0x98badcfeu, 0x10325476u};
    uint8_t buffer[64] = {0};
    size_t buffered = 0;
    uint64_t totalBytes = 0;

    static uint32_t Rol(uint32_t value, unsigned bits)
    {
        return (value << bits) | (value >> (32 - bits));
    }

    void Transform(const uint8_t block[64])
    {
        static const unsigned s[64] = {
            7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
            5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20,
            4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
            6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21,
        };
        static const uint32_t k[64] = {
            0xd76aa478u, 0xe8c7b756u, 0x242070dbu, 0xc1bdceeeu, 0xf57c0fafu, 0x4787c62au, 0xa8304613u, 0xfd469501u,
            0x698098d8u, 0x8b44f7afu, 0xffff5bb1u, 0x895cd7beu, 0x6b901122u, 0xfd987193u, 0xa679438eu, 0x49b40821u,
            0xf61e2562u, 0xc040b340u, 0x265e5a51u, 0xe9b6c7aau, 0xd62f105du, 0x02441453u, 0xd8a1e681u, 0xe7d3fbc8u,
            0x21e1cde6u, 0xc33707d6u, 0xf4d50d87u, 0x455a14edu, 0xa9e3e905u, 0xfcefa3f8u, 0x676f02d9u, 0x8d2a4c8au,
            0xfffa3942u, 0x8771f681u, 0x6d9d6122u, 0xfde5380cu, 0xa4beea44u, 0x4bdecfa9u, 0xf6bb4b60u, 0xbebfbc70u,
            0x289b7ec6u, 0xeaa127fau, 0xd4ef3085u, 0x04881d05u, 0xd9d4d039u, 0xe6db99e5u, 0x1fa27cf8u, 0xc4ac5665u,
            0xf4292244u, 0x432aff97u, 0xab9423a7u, 0xfc93a039u, 0x655b59c3u, 0x8f0ccc92u, 0xffeff47du, 0x85845dd1u,
            0x6fa87e4fu, 0xfe2ce6e0u, 0xa3014314u, 0x4e0811a1u, 0xf7537e82u, 0xbd3af235u, 0x2ad7d2bbu, 0xeb86d391u,
        };
        uint32_t m[16];
        for (int i = 0; i < 16; i++)
            m[i] = (uint32_t)block[i * 4] | ((uint32_t)block[i * 4 + 1] << 8) | ((uint32_t)block[i * 4 + 2] << 16) |
                   ((uint32_t)block[i * 4 + 3] << 24);
        uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
        for (unsigned i = 0; i < 64; i++) {
            uint32_t f, g;
            if (i < 16) {
                f = (b & c) | ((~b) & d);
                g = i;
            } else if (i < 32) {
                f = (d & b) | ((~d) & c);
                g = (5 * i + 1) & 15u;
            } else if (i < 48) {
                f = b ^ c ^ d;
                g = (3 * i + 5) & 15u;
            } else {
                f = c ^ (b | (~d));
                g = (7 * i) & 15u;
            }
            uint32_t temp = d;
            d = c;
            c = b;
            b = b + Rol(a + f + k[i] + m[g], s[i]);
            a = temp;
        }
        state[0] += a;
        state[1] += b;
        state[2] += c;
        state[3] += d;
    }

    void Update(const uint8_t *data, size_t bytes)
    {
        totalBytes += bytes;
        while (bytes > 0) {
            if (buffered == 0 && bytes >= 64) {
                Transform(data);
                data += 64;
                bytes -= 64;
                continue;
            }
            size_t take = std::min<size_t>(64 - buffered, bytes);
            memcpy(buffer + buffered, data, take);
            buffered += take;
            data += take;
            bytes -= take;
            if (buffered == 64) {
                Transform(buffer);
                buffered = 0;
            }
        }
    }

    void Final(uint8_t digest[16])
    {
        uint64_t bits = totalBytes * 8;
        buffer[buffered++] = 0x80u;
        if (buffered > 56) {
            memset(buffer + buffered, 0, 64 - buffered);
            Transform(buffer);
            buffered = 0;
        }
        memset(buffer + buffered, 0, 56 - buffered);
        for (int i = 0; i < 8; i++)
            buffer[56 + i] = (uint8_t)(bits >> (8 * i));
        Transform(buffer);
        for (int i = 0; i < 4; i++) {
            digest[i * 4] = (uint8_t)state[i];
            digest[i * 4 + 1] = (uint8_t)(state[i] >> 8);
            digest[i * 4 + 2] = (uint8_t)(state[i] >> 16);
            digest[i * 4 + 3] = (uint8_t)(state[i] >> 24);
        }
    }
};

template <typename Hasher, size_t DigestBytes> bool HashFile(const std::string &path, std::string *hex)
{
    FILE *file = PathUtil::OpenFileUtf8(path, "rb");
    if (!file)
        return false;
    Hasher hasher;
    uint8_t chunk[65536];
    for (;;) {
        size_t read = fread(chunk, 1, sizeof(chunk), file);
        if (read > 0)
            hasher.Update(chunk, read);
        if (read < sizeof(chunk))
            break;
    }
    bool failed = ferror(file) != 0;
    fclose(file);
    if (failed)
        return false;
    uint8_t digest[DigestBytes];
    hasher.Final(digest);
    *hex = HexEncode(digest, DigestBytes);
    return true;
}

unsigned CountGameSources(const std::string &game, bool *hasGta3Img)
{
    if (hasGta3Img)
        *hasGta3Img = false;
    unsigned count = 0;
    std::string gta3 = ResolveCase(game, "models/gta3.img");
    if (!gta3.empty() && IsFile(Join(game, gta3))) {
        if (hasGta3Img)
            *hasGta3Img = true;
    }
    for (const std::string &candidate : ImgCandidates(game)) {
        std::string normalized = Normalize(candidate);
        if (TexCache::IsExcludedSource(normalized.c_str()))
            continue;
        std::string relative = ResolveCase(game, candidate);
        if (!relative.empty() && IsFile(Join(game, relative)))
            count++;
    }
    std::string models = ResolveCase(game, "models");
    if (!models.empty() && IsDirectory(Join(game, models))) {
        std::vector<std::string> loose;
        WalkTxd(game, models, &loose);
        std::sort(loose.begin(), loose.end(), [](const std::string &left, const std::string &right) {
            std::string a = Normalize(left), b = Normalize(right);
            return a != b ? a < b : left < right;
        });
        for (size_t i = 0; i < loose.size(); i++) {
            std::string normalized = Normalize(loose[i]);
            if (i && normalized == Normalize(loose[i - 1]))
                continue;
            if (!TexCache::IsExcludedSource(normalized.c_str()))
                count++;
        }
    }
    return count;
}

bool LooksLikeGameRoot(const std::string &directory)
{
    if (directory.empty() || !IsDirectory(directory))
        return false;
    std::string gta3 = ResolveCase(directory, "models/gta3.img");
    return !gta3.empty() && IsFile(Join(directory, gta3));
}

struct ThreadJoiner {
    std::vector<std::thread> &workers;
    std::atomic<bool> &aborted;
    std::condition_variable *cv = nullptr;
    std::mutex *cvMutex = nullptr;

    ~ThreadJoiner()
    {
        if (cv && cvMutex) {
            {
                std::lock_guard<std::mutex> guard(*cvMutex);
                aborted.store(true, std::memory_order_release);
            }
            cv->notify_all();
        } else {
            aborted.store(true, std::memory_order_release);
        }
        for (std::thread &worker : workers)
            if (worker.joinable())
                worker.join();
    }
};

enum class ParallelResult {
    Ok,
    Cancelled,
    SpawnFailed,
};

template <typename Work, typename Tick>
ParallelResult RunParallelWithProgress(size_t count, unsigned threads, std::atomic<bool> *cancel, Work work,
                                       Tick onTick)
{
    auto isCancelled = [&]() -> bool { return cancel && cancel->load(std::memory_order_relaxed); };
    if (isCancelled())
        return ParallelResult::Cancelled;
    if (count == 0)
        return ParallelResult::Ok;

    unsigned workerCount = (unsigned)std::min<size_t>(ResolveThreads(threads), count);
    std::atomic<size_t> next(0);
    std::atomic<bool> aborted(false);
    std::mutex doneLock;
    std::condition_variable doneCv;
    unsigned remaining = 0;
    std::vector<std::thread> workers;
    ThreadJoiner joiner{workers, aborted, &doneCv, &doneLock};

    bool spawnFailed = false;
    {
        std::lock_guard<std::mutex> guard(doneLock);
        try {
            workers.reserve(workerCount);
            for (unsigned t = 0; t < workerCount; t++) {
                workers.emplace_back([&]() {
                    LowerWorkerPriority();
                    for (;;) {
                        if (aborted.load(std::memory_order_acquire) || isCancelled())
                            break;
                        size_t index = next.fetch_add(1, std::memory_order_relaxed);
                        if (index >= count)
                            break;
                        work(index);
                    }
                    {
                        std::lock_guard<std::mutex> exitGuard(doneLock);
                        if (remaining > 0)
                            remaining--;
                    }
                    doneCv.notify_one();
                });
                remaining++;
            }
        } catch (...) {
            spawnFailed = true;
            aborted.store(true, std::memory_order_release);
        }
    }

    if (spawnFailed)
        return ParallelResult::SpawnFailed;

    bool cancelled = false;
    {
        std::unique_lock<std::mutex> guard(doneLock);
        while (remaining > 0) {
            if (isCancelled()) {
                cancelled = true;
                aborted.store(true, std::memory_order_release);
                break;
            }
            doneCv.wait_for(guard, std::chrono::milliseconds(100), [&]() { return remaining == 0 || isCancelled(); });
            if (isCancelled()) {
                cancelled = true;
                aborted.store(true, std::memory_order_release);
                break;
            }
            if (remaining > 0) {
                guard.unlock();
                onTick();
                guard.lock();
            }
        }
    }

    for (std::thread &worker : workers)
        if (worker.joinable())
            worker.join();
    workers.clear();

    return (cancelled || isCancelled()) ? ParallelResult::Cancelled : ParallelResult::Ok;
}

void BuildTables(const std::vector<std::unique_ptr<Source>> &sources, const std::vector<std::unique_ptr<Item>> &items,
                 const TexCache::PackHeader &header, std::vector<uint8_t> *tables)
{
    tables->assign((size_t)header.dataSector * TexCache::SECTOR_BYTES, 0);
    TexCache::WriteHeader(header, tables->data());
    for (size_t i = 0; i < sources.size(); i++) {
        const Source &source = *sources[i];
        TexCache::PackSection section;
        memset(&section, 0, sizeof(section));
        strncpy(section.path, source.path.c_str(), sizeof(section.path) - 1);
        section.kind = source.kind;
        section.firstSlot = (uint32_t)source.firstItem;
        section.slotCount = (uint32_t)source.itemCount;
        section.sourceEntries = source.entries;
        section.sourceBytes = source.file.size;
        section.sourceDirectoryHash = source.directoryHash;
        TexCache::WriteSection(section, tables->data() + (size_t)header.sectionTableSector * TexCache::SECTOR_BYTES +
                                            i * TexCache::SECTION_BYTES);
    }
    for (size_t i = 0; i < items.size(); i++)
        TexCache::WriteSlot(items[i]->slot,
                            tables->data() + (size_t)header.slotTableSector * TexCache::SECTOR_BYTES +
                                i * TexCache::SLOT_BYTES);
}

void AddStats(TexCache::ConvertStats *total, const TexCache::ConvertStats &stats)
{
    total->textures += stats.textures;
    total->etc1 += stats.etc1;
    total->etc1a4 += stats.etc1a4;
    total->keptLevels += stats.keptLevels;
    total->generatedLevels += stats.generatedLevels;
    total->upscaled += stats.upscaled;
    for (int format = 0; format < TexCache::PIXEL_COUNT; format++)
        total->sourceFormats[format] += stats.sourceFormats[format];
    total->payloadBytes += stats.payloadBytes;
    total->pixels += stats.pixels;
}

double MiB(uint64_t bytes)
{
    return (double)bytes / 1048576.0;
}

void PrintSummary(const Summary &summary, const TexCache::ConvertStats &stats, FILE *log)
{
    if (!log)
        return;
    fprintf(log, "%-28s %6s %8s %11s %11s %11s %8s\n", "section", "dicts", "textures", "unsupported", "source MiB",
            "cache MiB", "cpu s");
    for (const SectionSummary &section : summary.sections)
        fprintf(log, "%-28s %6u %8u %11u %11.2f %11.2f %8.1f\n", section.path.c_str(), section.dictionaries,
                section.textures, section.unsupported, MiB(section.sourceBytes), MiB(section.cacheBytes),
                section.cpuSeconds);
    fprintf(log, "dictionaries: %u (converted %u, reused %u, unsupported %u); textures: %u\n", summary.dictionaries,
            summary.converted, summary.reused, summary.unsupported, summary.textures);
    if (stats.textures) {
        fprintf(log, "converted textures: %u (ETC1 %u, ETC1A4 %u); levels kept %u, generated %u; upscaled %u\n",
                stats.textures, stats.etc1, stats.etc1a4, stats.keptLevels, stats.generatedLevels, stats.upscaled);
        fprintf(log, "source formats:");
        for (int format = 1; format < TexCache::PIXEL_COUNT; format++)
            if (stats.sourceFormats[format])
                fprintf(log, " %s %u", TexCache::PixelFormatName(format), stats.sourceFormats[format]);
        fprintf(log, "\n");
    }
    fprintf(log, "cache: %llu bytes (%.2f MiB); largest entry %s, %u sectors\n",
            (unsigned long long)summary.cacheBytes, MiB(summary.cacheBytes), summary.largestEntry.c_str(),
            summary.largestEntrySectors);
    fprintf(log, "wall time: %.2f s; threads: %u; encoder: %s%s\n", summary.seconds, summary.threads,
            TexCache::EncoderName(summary.encoder), summary.upToDate ? "; cache was up to date" : "");
    fflush(log);
}

std::string SafeName(const std::string &name)
{
    std::string safe;
    for (char c : name)
        safe += (isalnum((unsigned char)c) || c == '-' || c == '_' || c == '.') ? c : '_';
    return safe;
}

bool FindChunk(const uint8_t *data, size_t end, size_t *offset, uint32_t type, uint32_t *length)
{
    while (*offset + 12 <= end) {
        uint32_t found = TexCache::Read32(data + *offset);
        uint32_t size = TexCache::Read32(data + *offset + 4);
        if (size > end - *offset - 12)
            return false;
        if (found == type) {
            *length = size;
            return true;
        }
        *offset += 12 + size;
    }
    return false;
}

// Visits each TEXTURENATIVE struct payload
template <typename Visit> bool ForEachTexture(const uint8_t *data, size_t bytes, Visit visit)
{
    size_t offset = 0;
    uint32_t length;
    if (!FindChunk(data, bytes, &offset, TexCache::RW_TEXDICTIONARY, &length))
        return false;
    size_t end = offset + 12 + length;
    offset += 12;
    while (FindChunk(data, end, &offset, TexCache::RW_TEXTURENATIVE, &length)) {
        size_t nativeEnd = offset + 12 + length;
        size_t inner = offset + 12;
        uint32_t structLength;
        if (FindChunk(data, nativeEnd, &inner, TexCache::RW_STRUCT, &structLength))
            visit(data + inner + 12, (size_t)structLength);
        offset = nativeEnd;
    }
    return true;
}

}  // namespace

bool WritePng(const std::string &path, const uint8_t *rgba, unsigned width, unsigned height)
{
    if (!rgba || width == 0 || height == 0 || width > 0x7FFFFFFFu || height > 0x7FFFFFFFu)
        return false;
    const size_t widthSz = (size_t)width;
    const size_t heightSz = (size_t)height;
    if (widthSz > (SIZE_MAX - 1u) / 4u)
        return false;
    const size_t rowBytes = widthSz * 4u + 1u;
    if (rowBytes > SIZE_MAX / heightSz)
        return false;
    std::vector<uint8_t> raw;
    raw.reserve(rowBytes * heightSz);
    for (unsigned y = 0; y < height; y++) {
        raw.push_back(0);
        raw.insert(raw.end(), rgba + (size_t)y * widthSz * 4u, rgba + ((size_t)y + 1u) * widthSz * 4u);
    }
    std::vector<uint8_t> zlib;
    zlib.push_back(0x78);
    zlib.push_back(0x01);
    uint32_t a = 1, b = 0;
    for (uint8_t value : raw) {
        a = (a + value) % 65521;
        b = (b + a) % 65521;
    }
    size_t offset = 0;
    do {
        size_t block = std::min<size_t>(65535, raw.size() - offset);
        bool final = offset + block == raw.size();
        zlib.push_back(final ? 1 : 0);
        zlib.push_back((uint8_t)block);
        zlib.push_back((uint8_t)(block >> 8));
        zlib.push_back((uint8_t)~block);
        zlib.push_back((uint8_t)(~block >> 8));
        zlib.insert(zlib.end(), raw.begin() + offset, raw.begin() + offset + block);
        offset += block;
    } while (offset < raw.size());
    uint32_t adler = (b << 16) | a;
    for (int shift = 24; shift >= 0; shift -= 8)
        zlib.push_back((uint8_t)(adler >> shift));
    if (zlib.size() > UINT32_MAX)
        return false;

    FILE *file = PathUtil::OpenFileUtf8(path, "wb");
    if (!file)
        return false;
    static const uint8_t signature[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
    bool ok = fwrite(signature, 1, 8, file) == 8;
    auto chunk = [&](const char *type, const std::vector<uint8_t> &data) {
        uint8_t length[4] = {(uint8_t)(data.size() >> 24), (uint8_t)(data.size() >> 16), (uint8_t)(data.size() >> 8),
                             (uint8_t)data.size()};
        uint32_t crc = TexCache::Crc32(0, type, 4);
        if (!data.empty())
            crc = TexCache::Crc32(crc, data.data(), data.size());
        uint8_t crcBytes[4] = {(uint8_t)(crc >> 24), (uint8_t)(crc >> 16), (uint8_t)(crc >> 8), (uint8_t)crc};
        ok = ok && fwrite(length, 1, 4, file) == 4 && fwrite(type, 1, 4, file) == 4 &&
             (data.empty() || fwrite(data.data(), 1, data.size(), file) == data.size()) &&
             fwrite(crcBytes, 1, 4, file) == 4;
    };
    std::vector<uint8_t> ihdr(13, 0);
    for (int i = 0; i < 4; i++) {
        ihdr[i] = (uint8_t)(width >> (24 - 8 * i));
        ihdr[4 + i] = (uint8_t)(height >> (24 - 8 * i));
    }
    ihdr[8] = 8;
    ihdr[9] = 6;
    chunk("IHDR", ihdr);
    chunk("IDAT", zlib);
    chunk("IEND", std::vector<uint8_t>());
    bool closed = fclose(file) == 0;
    if (!closed || !ok) {
        RemoveFilePath(path);
        return false;
    }
    return true;
}

GameInspection InspectGameDirectory(const std::string &path)
{
    GameInspection result;
    if (path.empty()) {
        result.status = GameStatus::Missing;
        result.detail = "No game directory specified";
        return result;
    }
    if (!PathExists(path)) {
        result.status = GameStatus::Missing;
        result.normalizedPath = ProspectivePath(path);
        result.detail = "Folder does not exist";
        return result;
    }

    std::string resolved = RealPath(path);
    result.normalizedPath = resolved.empty() ? path : resolved;

    if (!IsDirectory(result.normalizedPath)) {
        result.status = GameStatus::NotDirectory;
        std::string parent = ParentDirectory(result.normalizedPath);
        if (LooksLikeGameRoot(parent)) {
            std::string realParent = RealPath(parent);
            result.suggestedPath = realParent.empty() ? parent : realParent;
        } else {
            std::string grandparent = ParentDirectory(parent);
            if (LooksLikeGameRoot(grandparent)) {
                std::string realGrandparent = RealPath(grandparent);
                result.suggestedPath = realGrandparent.empty() ? grandparent : realGrandparent;
            }
        }
        if (!result.suggestedPath.empty())
            result.detail = "Selected a file instead of a folder; use " + result.suggestedPath;
        else
            result.detail = "Path is a file, not a folder";
        return result;
    }

    result.sourceCount = CountGameSources(result.normalizedPath, &result.hasGta3Img);
    if (result.sourceCount == 0) {
        result.status = GameStatus::NotGameFolder;
        std::string parent = ParentDirectory(result.normalizedPath);
        if (!parent.empty() && parent != result.normalizedPath && LooksLikeGameRoot(parent)) {
            std::string realParent = RealPath(parent);
            result.suggestedPath = realParent.empty() ? parent : realParent;
        }
        if (result.suggestedPath.empty()) {
            std::string grandparent = ParentDirectory(parent);
            if (!grandparent.empty() && grandparent != parent && LooksLikeGameRoot(grandparent)) {
                std::string realGrandparent = RealPath(grandparent);
                result.suggestedPath = realGrandparent.empty() ? grandparent : realGrandparent;
            }
        }
        if (result.suggestedPath.empty()) {
            std::vector<std::string> matches;
            for (const std::string &name : ListDirectory(result.normalizedPath)) {
                if (name.empty() || name[0] == '.' || name == "__MACOSX")
                    continue;
                std::string child = Join(result.normalizedPath, name);
                if (IsSymlink(child) || !IsDirectory(child))
                    continue;
                if (LooksLikeGameRoot(child)) {
                    std::string realChild = RealPath(child);
                    matches.push_back(realChild.empty() ? child : realChild);
                    if (matches.size() > 1)
                        break;
                }
            }
            if (matches.size() == 1)
                result.suggestedPath = matches[0];
        }
        if (!result.suggestedPath.empty())
            result.detail = "No GTA San Andreas game files here; found game folder at " + result.suggestedPath;
        else
            result.detail = "No GTA San Andreas models/gta3.img or texture files found in this folder";
        return result;
    }

    std::string mainRel = ResolveCase(result.normalizedPath, "data/script/main.scm");
    if (!mainRel.empty()) {
        std::string mainFull = Join(result.normalizedPath, mainRel);
        if (IsFile(mainFull)) {
            result.hasMainScm = true;
            std::string digest;
            if (HashFile<Sha256, 32>(mainFull, &digest))
                result.mainScmMatches10 = digest == MAIN_SCM_SHA256;
        }
    }

    std::string trakRel = ResolveCase(result.normalizedPath, "audio/CONFIG/TrakLkup.dat");
    if (!trakRel.empty()) {
        std::string trakFull = Join(result.normalizedPath, trakRel);
        if (IsFile(trakFull)) {
            result.hasTrakLkup = true;
            std::string digest;
            if (HashFile<Md5, 16>(trakFull, &digest))
                result.trakLkupMatches10 = (digest == TRAK_LKUP_MD5_A || digest == TRAK_LKUP_MD5_B);
        }
    }

    if (result.hasGta3Img && result.hasMainScm && result.mainScmMatches10 && result.hasTrakLkup &&
        result.trakLkupMatches10) {
        result.status = GameStatus::CleanPC10;
        result.detail = "Verified clean GTA San Andreas PC 1.0 installation";
    } else {
        result.status = GameStatus::UnverifiedOrModified;
        if (!result.hasGta3Img)
            result.detail = "models/gta3.img not found; found loose TXD sources only";
        else if (!result.hasMainScm || !result.hasTrakLkup)
            result.detail = "Missing PC 1.0 verification files (data/script/main.scm or audio/CONFIG/TrakLkup.dat)";
        else if (!result.mainScmMatches10 && !result.trakLkupMatches10)
            result.detail = "main.scm and TrakLkup.dat do not match clean PC 1.0";
        else if (!result.mainScmMatches10)
            result.detail = "data/script/main.scm does not match clean PC 1.0";
        else
            result.detail = "audio/CONFIG/TrakLkup.dat does not match clean PC 1.0";
    }
    return result;
}

bool QueryFreeDiskBytes(const std::string &path, uint64_t *freeBytes)
{
    if (!freeBytes)
        return false;
    *freeBytes = 0;
    try {
        std::error_code ec;
        std::filesystem::path probe = path.empty() ? std::filesystem::current_path(ec) : PathUtil::PathFromUtf8(path);
        if (ec || probe.empty())
            return false;
        std::filesystem::path absolute = std::filesystem::absolute(probe, ec);
        if (!ec && !absolute.empty())
            probe = absolute;
        while (!probe.empty()) {
            std::error_code statusEc;
            if (std::filesystem::exists(probe, statusEc) && !statusEc) {
                if (std::filesystem::is_directory(probe, statusEc) && !statusEc)
                    break;
            }
            std::filesystem::path parent = probe.parent_path();
            if (parent == probe)
                break;
            probe = parent;
        }
        if (probe.empty())
            return false;
        std::filesystem::space_info info = std::filesystem::space(probe, ec);
        if (ec || info.available == static_cast<std::uintmax_t>(-1))
            return false;
        *freeBytes = static_cast<uint64_t>(info.available);
        return true;
    } catch (...) {
        return false;
    }
}

std::string NormalizeOutputDirectory(const std::string &path, bool *strippedFilename)
{
    if (strippedFilename)
        *strippedFilename = false;
    if (path.empty() || IsDirectory(path))
        return path;

#ifdef _WIN32
    size_t sep = path.find_last_of("/\\");
    if (sep == std::string::npos && path.size() > 2 && isalpha((unsigned char)path[0]) && path[1] == ':') {
        if (!CompareNoCase(path.c_str() + 2, CACHE_FILE)) {
            if (strippedFilename)
                *strippedFilename = true;
            return path.substr(0, 2) + ".";
        }
        return path;
    }
#else
    size_t sep = path.find_last_of('/');
#endif
    std::string tail = (sep == std::string::npos) ? path : path.substr(sep + 1);
    if (CompareNoCase(tail.c_str(), CACHE_FILE) != 0)
        return path;

    if (strippedFilename)
        *strippedFilename = true;
    if (sep == std::string::npos)
        return ".";
    if (sep == 0)
        return path.substr(0, 1);
#ifdef _WIN32
    if (sep == 2 && isalpha((unsigned char)path[0]) && path[1] == ':')
        return path.substr(0, 3);
#endif
    size_t end = sep;
    while (end > 1 && IsSeparator(path[end - 1])) {
#ifdef _WIN32
        if (end == 3 && isalpha((unsigned char)path[0]) && path[1] == ':')
            break;
#endif
        end--;
    }
    return path.substr(0, end);
}

int Convert(const Options &options, Summary *summary)
{
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    FILE *log = options.log;
    Summary localSummary;
    if (!summary)
        summary = &localSummary;
    *summary = Summary();

    auto isCancelled = [&]() -> bool { return options.cancel && options.cancel->load(std::memory_order_relaxed); };
    if (isCancelled()) {
        summary->cancelled = true;
        summary->seconds = Seconds(start);
        Logf(log, "texcache: cancelled\n");
        return 130;
    }

    std::string game = RealPath(options.gameDirectory);
    if (game.empty() || !IsDirectory(game)) {
        GameInspection inspection = InspectGameDirectory(options.gameDirectory);
        if (!inspection.suggestedPath.empty())
            Logf(log, "texcache: %s is not a game directory (try %s)\n", options.gameDirectory.c_str(),
                 inspection.suggestedPath.c_str());
        else
            Logf(log, "texcache: %s is not a directory\n", options.gameDirectory.c_str());
        return 1;
    }

    bool strippedFilename = false;
    std::string normalizedOutput = NormalizeOutputDirectory(options.outputDirectory, &strippedFilename);
    std::string output = normalizedOutput.empty() ? std::string() : ProspectivePath(normalizedOutput);
    if (output.empty() || (!options.allowOutputInsideGame && Inside(output, game))) {
        Logf(log, "texcache: output %s must be outside the game directory %s\n", options.outputDirectory.c_str(),
             game.c_str());
        return 1;
    }

    TexCache::Initialise();
    std::vector<std::unique_ptr<Source>> sources;
    std::vector<std::unique_ptr<Item>> items;
    for (const std::string &candidate : ImgCandidates(game)) {
        if (isCancelled()) {
            summary->cancelled = true;
            summary->seconds = Seconds(start);
            Logf(log, "texcache: cancelled\n");
            return 130;
        }
        if (ResolveCase(game, candidate).empty())
            continue;
        if (Selected(options, Normalize(candidate), log, &summary->excluded) &&
            !AddImg(game, candidate, &sources, &items, log))
            return 1;
    }
    std::string models = ResolveCase(game, "models");
    std::vector<std::string> loose;
    if (!models.empty())
        WalkTxd(game, models, &loose);
    std::sort(loose.begin(), loose.end(), [](const std::string &left, const std::string &right) {
        std::string a = Normalize(left), b = Normalize(right);
        return a != b ? a < b : left < right;
    });
    for (size_t i = 0; i < loose.size(); i++) {
        if (isCancelled()) {
            summary->cancelled = true;
            summary->seconds = Seconds(start);
            Logf(log, "texcache: cancelled\n");
            return 130;
        }
        if (i && Normalize(loose[i]) == Normalize(loose[i - 1])) {
            Logf(log, "texcache: %s skipped: duplicate of %s\n", loose[i].c_str(), loose[i - 1].c_str());
            continue;
        }
        if (Selected(options, Normalize(loose[i]), log, &summary->excluded) &&
            !AddLoose(game, loose[i], &sources, &items, log))
            return 1;
    }
    if (sources.empty()) {
        if (!options.only.empty()) {
            Logf(log, "texcache: no matching texture sources found in %s\n", game.c_str());
        } else {
            GameInspection inspection = InspectGameDirectory(game);
            if (!inspection.suggestedPath.empty())
                Logf(log, "texcache: no GTA San Andreas texture sources found in %s (try %s)\n", game.c_str(),
                     inspection.suggestedPath.c_str());
            else
                Logf(log, "texcache: no GTA San Andreas texture sources found in %s\n", game.c_str());
        }
        return 1;
    }
    for (const std::unique_ptr<Source> &source : sources)
        if (source->path.size() >= sizeof(((TexCache::PackSection *)0)->path)) {
            Logf(log, "texcache: %s: path too long for the cache\n", source->path.c_str());
            return 1;
        }

    if (!MakeDirectories(output)) {
        Logf(log, "texcache: cannot use output directory %s\n", output.c_str());
        return 1;
    }
    const std::string realOutput = RealPath(output);
    if (realOutput.empty() || (!options.allowOutputInsideGame && Inside(realOutput, game))) {
        Logf(log, "texcache: cannot use output directory %s\n", output.c_str());
        return 1;
    }
    output = realOutput;
    if (strippedFilename && options.verbose)
        Logf(log, "texcache: using output directory %s\n", output.c_str());

    unsigned threads = ResolveThreads(options.jobs);
    summary->threads = threads;
    summary->encoder = options.encoder;
    std::string cachePath = Join(output, CACHE_FILE);
    if (IsDirectory(cachePath)) {
        Logf(log, "texcache: %s: output path is an existing directory\n", cachePath.c_str());
        return 1;
    }
    OldPack old;
    if (!options.rebuild)
        LoadOldPack(cachePath, &old, log);

    uint64_t totalSourceBytes = 0;
    for (const std::unique_ptr<Item> &item : items)
        totalSourceBytes += item->bytes;

    // Pass 1: source identity and reuse
    std::atomic<unsigned> scanned(0);
    std::atomic<unsigned> scannedReused(0);
    std::atomic<uint64_t> scannedBytes(0);
    auto emitScanning = [&]() {
        if (!options.onProgress)
            return;
        Progress progress;
        progress.phase = ProgressPhase::Scanning;
        progress.completed = scanned.load(std::memory_order_relaxed);
        progress.total = (unsigned)items.size();
        progress.reused = scannedReused.load(std::memory_order_relaxed);
        progress.sourceBytes = scannedBytes.load(std::memory_order_relaxed);
        progress.totalSourceBytes = totalSourceBytes;
        progress.elapsedSeconds = Seconds(start);
        options.onProgress(progress);
    };
    emitScanning();

    ParallelResult scanResult = RunParallelWithProgress(
        items.size(), threads, options.cancel,
        [&](size_t index) {
            Item &item = *items[index];
            const Source &source = *sources[item.source];
            item.slot.sourceHash = item.inRange ? TexCache::Fnv1a64(TexCache::FNV_OFFSET, item.data, item.bytes) : 0;
            CheckReuse(old, source, &item, options.encoder);
            scanned.fetch_add(1, std::memory_order_relaxed);
            scannedBytes.fetch_add(item.bytes, std::memory_order_relaxed);
            if (item.reuse)
                scannedReused.fetch_add(1, std::memory_order_relaxed);
        },
        emitScanning);
    if (scanResult == ParallelResult::Cancelled) {
        summary->cancelled = true;
        summary->seconds = Seconds(start);
        Logf(log, "texcache: cancelled\n");
        return 130;
    }
    if (scanResult == ParallelResult::SpawnFailed) {
        Logf(log, "texcache: failed to create worker threads\n");
        return 1;
    }
    emitScanning();

    for (const std::unique_ptr<Source> &source : sources)
        if (source->kind == TexCache::SECTION_LOOSE)
            source->directoryHash = items[source->firstItem]->slot.sourceHash;

    TexCache::PackHeader header;
    memset(&header, 0, sizeof(header));
    header.formatMajor = TexCache::FORMAT_MAJOR;
    header.formatMinor = TexCache::FORMAT_MINOR;
    header.formatPatch = TexCache::FORMAT_PATCH;
    header.conversionMajor = TexCache::CONVERSION_MAJOR;
    header.conversionMinor = TexCache::CONVERSION_MINOR;
    header.conversionPatch = TexCache::CONVERSION_PATCH;
    header.generator = TexCache::GENERATOR_HOST;
    header.flags = TexCache::HEADER_CANONICAL;
    // Reused entries share the setting
    header.encoders = 1u << options.encoder;
    header.sectionCount = (uint32_t)sources.size();
    header.sectionTableSector = 1;
    header.slotCount = (uint32_t)items.size();
    header.slotTableSector = header.sectionTableSector + Sectors((uint64_t)header.sectionCount * TexCache::SECTION_BYTES);
    header.dataSector = header.slotTableSector + Sectors((uint64_t)header.slotCount * TexCache::SLOT_BYTES);

    bool allReused = old.valid && (old.header.flags & TexCache::HEADER_CANONICAL);
    for (const std::unique_ptr<Item> &item : items)
        allReused = allReused && item->reuse;
    if (allReused) {
        uint32_t sector = header.dataSector;
        bool sectorOk = true;
        for (const std::unique_ptr<Item> &item : items) {
            if (item->slot.state == TexCache::SLOT_CONVERTED) {
                uint32_t entrySectors = Sectors(item->slot.nativeBytes);
                if ((uint64_t)sector + (uint64_t)entrySectors >= MAX_SECTORS) {
                    sectorOk = false;
                    break;
                }
                item->slot.nativeSector = sector;
                item->slot.nativeSectors = entrySectors;
                sector += entrySectors;
            }
        }
        if (sectorOk) {
            std::vector<uint8_t> tables;
            BuildTables(sources, items, header, &tables);
            uint64_t expected = (uint64_t)sector * TexCache::SECTOR_BYTES;
            summary->upToDate = old.file.size == expected && old.file.size >= tables.size() &&
                                memcmp(old.file.data, tables.data(), tables.size()) == 0;
        }
    }

    uint64_t oldCacheBytes = old.file.size;

    // Pass 2: convert and write in canonical order
    std::mutex lock;
    std::condition_variable changed;
    std::atomic<bool> aborted(false);
    size_t written = 0;
    size_t next = 0;
    std::string temporary = cachePath + ".tmp";
#ifdef _WIN32
    FILE *file = nullptr;
#else
    int file = -1;
#endif
    auto closeTemp = [&]() {
#ifdef _WIN32
        if (file) {
            fclose(file);
            file = nullptr;
        }
#else
        if (file >= 0) {
            close(file);
            file = -1;
        }
#endif
    };
    auto abortCleanup = [&]() {
        closeTemp();
        RemoveFilePath(temporary);
        old.file.Close();
    };
    bool tempActive = false;
    struct TempFileGuard {
        bool &active;
        std::function<void()> cleanup;
        ~TempFileGuard()
        {
            if (active)
                cleanup();
        }
    } tempGuard{tempActive, abortCleanup};

    bool ok = true;
    bool cancelled = false;
    std::string writeError;

    std::atomic<unsigned> progCompleted(0);
    std::atomic<unsigned> progConverted(0);
    std::atomic<unsigned> progReused(0);
    std::atomic<unsigned> progTextures(0);
    std::atomic<unsigned> progUnsupported(0);
    std::atomic<uint64_t> progSourceBytes(0);
    std::atomic<uint64_t> progCacheBytes(0);
    std::string latestLabel;

    auto emitConverting = [&](const std::string &label) {
        if (!options.onProgress)
            return;
        Progress progress;
        progress.phase = ProgressPhase::Converting;
        progress.completed = progCompleted.load(std::memory_order_relaxed);
        progress.total = (unsigned)items.size();
        progress.converted = progConverted.load(std::memory_order_relaxed);
        progress.reused = progReused.load(std::memory_order_relaxed);
        progress.textures = progTextures.load(std::memory_order_relaxed);
        progress.unsupported = progUnsupported.load(std::memory_order_relaxed);
        progress.sourceBytes = progSourceBytes.load(std::memory_order_relaxed);
        progress.totalSourceBytes = totalSourceBytes;
        progress.cacheBytes = progCacheBytes.load(std::memory_order_relaxed);
        progress.elapsedSeconds = Seconds(start);
        progress.currentLabel = label;
        options.onProgress(progress);
    };

    std::vector<std::thread> workers;
    ThreadJoiner joiner{workers, aborted, &changed, &lock};
    if (!summary->upToDate) {
        if (isCancelled()) {
            summary->cancelled = true;
            summary->seconds = Seconds(start);
            Logf(log, "texcache: cancelled\n");
            return 130;
        }
        if (IsSymlink(cachePath)) {
            Logf(log, "texcache: %s: refusing to overwrite symlink\n", cachePath.c_str());
            return 1;
        }
        if (IsSymlink(temporary)) {
            Logf(log, "texcache: %s: refusing to use symlink temporary file\n", temporary.c_str());
            return 1;
        }
        {
            const std::string baseTemp = temporary;
            std::string openErr;
            bool opened = false;
#ifdef _WIN32
            const unsigned long pid = (unsigned long)GetCurrentProcessId();
            for (unsigned attempt = 0; attempt < 64; ++attempt) {
                std::string candidate = (attempt == 0)
                                            ? baseTemp
                                            : (baseTemp + "." + std::to_string(pid) + "." + std::to_string(attempt));
                std::wstring wideTemp;
                if (!PathUtil::Utf8ToWide(candidate, &wideTemp)) {
                    openErr = candidate + ": invalid UTF-8 path";
                    break;
                }
                HANDLE h = CreateFileW(wideTemp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                       FILE_ATTRIBUTE_NORMAL, nullptr);
                if (h != INVALID_HANDLE_VALUE) {
                    int fd = _open_osfhandle(reinterpret_cast<intptr_t>(h), _O_WRONLY | _O_BINARY);
                    if (fd < 0) {
                        CloseHandle(h);
                        DeleteFileW(wideTemp.c_str());
                        openErr = candidate + ": failed to open file descriptor";
                        break;
                    }
                    file = _fdopen(fd, "wb");
                    if (!file) {
                        _close(fd);
                        DeleteFileW(wideTemp.c_str());
                        openErr = candidate + ": failed to open output stream";
                        break;
                    }
                    temporary = candidate;
                    opened = true;
                    break;
                }
                DWORD code = GetLastError();
                if (code == ERROR_FILE_EXISTS || code == ERROR_ALREADY_EXISTS) {
                    if (IsSymlink(candidate)) {
                        openErr = candidate + ": refusing to use symlink temporary file";
                        break;
                    }
                    continue;
                }
                openErr = candidate + ": " + WinError(code);
                break;
            }
#else
            const unsigned long pid = (unsigned long)getpid();
            for (unsigned attempt = 0; attempt < 64; ++attempt) {
                std::string candidate = (attempt == 0)
                                            ? baseTemp
                                            : (baseTemp + "." + std::to_string(pid) + "." + std::to_string(attempt));
                errno = 0;
                file = open(candidate.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
                if (file >= 0) {
                    temporary = candidate;
                    opened = true;
                    break;
                }
                int openErrno = errno;
                if (openErrno == EEXIST) {
                    if (IsSymlink(candidate)) {
                        openErr = candidate + ": refusing to use symlink temporary file";
                        break;
                    }
                    continue;
                }
                if (openErrno == ELOOP) {
                    openErr = candidate + ": refusing to use symlink temporary file";
                    break;
                }
                openErr = candidate + ": " + strerror(openErrno);
                break;
            }
#endif
            if (!opened) {
                if (openErr.empty())
                    openErr = baseTemp + ": unable to allocate exclusive temporary file";
                Logf(log, "texcache: %s\n", openErr.c_str());
                return 1;
            }
            tempActive = true;
        }

        std::vector<uint8_t> zeros((size_t)header.dataSector * TexCache::SECTOR_BYTES, 0);
        errno = 0;
        if (!WriteAll(file, zeros.data(), zeros.size())) {
            writeError = errno ? strerror(errno) : "short write";
            abortCleanup();
            Logf(log, "texcache: writing %s failed: %s\n", cachePath.c_str(), writeError.c_str());
            return 1;
        }
        progCacheBytes.store((uint64_t)zeros.size(), std::memory_order_relaxed);
        emitConverting(std::string());

        unsigned workerCount = (unsigned)std::min<size_t>(threads, items.size());
        bool spawnFailed = false;
        try {
            workers.reserve(workerCount);
            for (unsigned t = 0; t < workerCount; t++) {
                workers.emplace_back([&]() {
                    LowerWorkerPriority();
                    for (;;) {
                        size_t index = 0;
                        {
                            std::unique_lock<std::mutex> guard(lock);
                            for (;;) {
                                if (aborted.load(std::memory_order_acquire) || isCancelled()) {
                                    aborted.store(true, std::memory_order_release);
                                    changed.notify_all();
                                    return;
                                }
                                bool skippedReuse = false;
                                while (next < items.size() && items[next]->reuse) {
                                    items[next]->done = true;
                                    next++;
                                    skippedReuse = true;
                                }
                                if (skippedReuse)
                                    changed.notify_all();
                                if (next >= items.size()) {
                                    changed.notify_all();
                                    return;
                                }
                                if (next < written + WINDOW) {
                                    index = next++;
                                    break;
                                }
                                changed.wait(guard, [&]() {
                                    return aborted.load(std::memory_order_acquire) || isCancelled() ||
                                           next >= items.size() || next < written + WINDOW;
                                });
                            }
                        }
                        if (aborted.load(std::memory_order_acquire) || isCancelled()) {
                            std::lock_guard<std::mutex> guard(lock);
                            aborted.store(true, std::memory_order_release);
                            changed.notify_all();
                            return;
                        }
                        Item &item = *items[index];
                        std::chrono::steady_clock::time_point begin = std::chrono::steady_clock::now();
                        memset(&item.stats, 0, sizeof(item.stats));
                        int status = TexCache::ERR_RANGE;
                        unsigned textures = 0;
                        if (item.inRange)
                            status = TexCache::ConvertDictionary(item.data, item.bytes, &item.native, &textures,
                                                                 &item.stats, options.encoder);
                        if (status == TexCache::OK) {
                            item.slot.state = TexCache::SLOT_CONVERTED;
                            item.slot.status = (uint8_t)options.encoder;
                            item.slot.textureCount = (uint16_t)textures;
                        } else {
                            item.slot.state = TexCache::SLOT_UNSUPPORTED;
                            item.slot.status = (uint8_t)status;
                            item.native.Release();
                        }
                        item.seconds = Seconds(begin);
                        progConverted.fetch_add(1, std::memory_order_relaxed);
                        progCompleted.fetch_add(1, std::memory_order_relaxed);
                        progSourceBytes.fetch_add(item.bytes, std::memory_order_relaxed);
                        if (item.slot.state == TexCache::SLOT_CONVERTED)
                            progTextures.fetch_add(item.slot.textureCount, std::memory_order_relaxed);
                        else
                            progUnsupported.fetch_add(1, std::memory_order_relaxed);
                        {
                            std::lock_guard<std::mutex> guard(lock);
                            item.done = true;
                            latestLabel = ItemLabel(*sources[item.source], item);
                        }
                        changed.notify_all();
                    }
                });
            }
        } catch (...) {
            spawnFailed = true;
        }
        if (spawnFailed) {
            {
                std::lock_guard<std::mutex> guard(lock);
                aborted.store(true, std::memory_order_release);
            }
            changed.notify_all();
            for (std::thread &worker : workers)
                if (worker.joinable())
                    worker.join();
            workers.clear();
            abortCleanup();
            Logf(log, "texcache: failed to create worker threads\n");
            return 1;
        }
    }

    TexCache::ConvertStats stats;
    memset(&stats, 0, sizeof(stats));
    uint32_t sector = header.dataSector;
    static const uint8_t padding[TexCache::SECTOR_BYTES] = {0};
    summary->sections.resize(sources.size());
    std::chrono::steady_clock::time_point lastEmit = std::chrono::steady_clock::now();

    for (size_t i = 0; i < items.size(); i++) {
        Item &item = *items[i];
        if (!summary->upToDate) {
            std::unique_lock<std::mutex> guard(lock);
            for (;;) {
                if (isCancelled()) {
                    cancelled = true;
                    aborted.store(true, std::memory_order_release);
                    changed.notify_all();
                    break;
                }
                if (item.done || aborted.load(std::memory_order_acquire))
                    break;
                changed.wait_for(guard, std::chrono::milliseconds(100), [&]() {
                    return item.done || aborted.load(std::memory_order_acquire) || isCancelled();
                });
                if (isCancelled()) {
                    cancelled = true;
                    aborted.store(true, std::memory_order_release);
                    changed.notify_all();
                    break;
                }
                if (!item.done && !aborted.load(std::memory_order_acquire) && options.onProgress) {
                    std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
                    if (now - lastEmit >= std::chrono::milliseconds(100)) {
                        std::string label = latestLabel;
                        guard.unlock();
                        emitConverting(label);
                        lastEmit = now;
                        guard.lock();
                    }
                }
            }
            if (cancelled || aborted.load(std::memory_order_acquire))
                break;
        }
        SectionSummary &section = summary->sections[item.source];
        if (item.slot.state == TexCache::SLOT_CONVERTED && !summary->upToDate) {
            const uint8_t *data = item.reuse ? item.reuseData : item.native.Data();
            size_t bytes = item.reuse ? item.slot.nativeBytes : item.native.Size();
            if (bytes > UINT32_MAX) {
                writeError = "cache entry exceeds maximum size";
                ok = false;
            } else {
                uint32_t entrySectors = Sectors(bytes);
                if ((uint64_t)sector + (uint64_t)entrySectors >= MAX_SECTORS) {
                    writeError = "cache exceeds maximum size";
                    ok = false;
                } else {
                    item.slot.nativeSector = sector;
                    item.slot.nativeBytes = (uint32_t)bytes;
                    item.slot.nativeSectors = entrySectors;
                    if (!item.reuse)
                        item.slot.nativeCrc = TexCache::Crc32(0, data, bytes);
                    size_t pad = (size_t)item.slot.nativeSectors * TexCache::SECTOR_BYTES - bytes;
                    errno = 0;
                    if (!WriteAll(file, data, bytes) || !WriteAll(file, padding, pad)) {
                        writeError = errno ? strerror(errno) : "short write";
                        ok = false;
                    } else {
                        sector += item.slot.nativeSectors;
                    }
                }
            }
            if (!ok) {
                item.native.Release();
                {
                    std::lock_guard<std::mutex> guard(lock);
                    aborted.store(true, std::memory_order_release);
                }
                changed.notify_all();
                break;
            }
            progCacheBytes.fetch_add((uint64_t)item.slot.nativeSectors * TexCache::SECTOR_BYTES,
                                     std::memory_order_relaxed);
        }
        if (!summary->upToDate && item.reuse) {
            progReused.fetch_add(1, std::memory_order_relaxed);
            progCompleted.fetch_add(1, std::memory_order_relaxed);
            progSourceBytes.fetch_add(item.bytes, std::memory_order_relaxed);
            if (item.slot.state == TexCache::SLOT_CONVERTED)
                progTextures.fetch_add(item.slot.textureCount, std::memory_order_relaxed);
            else
                progUnsupported.fetch_add(1, std::memory_order_relaxed);
            std::lock_guard<std::mutex> guard(lock);
            latestLabel = ItemLabel(*sources[item.source], item);
        }
        if (item.slot.state == TexCache::SLOT_UNSUPPORTED) {
            const Source &source = *sources[item.source];
            Logf(log, "texcache: unsupported %s:%.24s: %s\n", source.path.c_str(), item.slot.name,
                 TexCache::StatusText(item.slot.status));
            section.unsupported++;
            summary->unsupported++;
        } else {
            section.textures += item.slot.textureCount;
            section.cacheBytes += (uint64_t)item.slot.nativeSectors * TexCache::SECTOR_BYTES;
            summary->textures += item.slot.textureCount;
            if (item.slot.nativeSectors > summary->largestEntrySectors) {
                summary->largestEntrySectors = item.slot.nativeSectors;
                summary->largestEntry =
                    sources[item.source]->path + ":" + std::string(item.slot.name, strnlen(item.slot.name, 24));
            }
        }
        if (item.reuse)
            summary->reused++;
        else
            summary->converted++;
        section.dictionaries++;
        section.sourceBytes += item.bytes;
        section.cpuSeconds += item.seconds;
        AddStats(&stats, item.stats);
        item.native.Release();
        if (!summary->upToDate) {
            {
                std::lock_guard<std::mutex> guard(lock);
                written = i + 1;
            }
            changed.notify_all();
            if (isCancelled()) {
                cancelled = true;
                {
                    std::lock_guard<std::mutex> guard(lock);
                    aborted.store(true, std::memory_order_release);
                }
                changed.notify_all();
                break;
            }
            if (options.onProgress) {
                std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
                if (now - lastEmit >= std::chrono::milliseconds(100)) {
                    std::string label;
                    {
                        std::lock_guard<std::mutex> guard(lock);
                        label = latestLabel;
                    }
                    emitConverting(label);
                    lastEmit = now;
                }
            }
        }
    }

    for (std::thread &worker : workers)
        if (worker.joinable())
            worker.join();
    workers.clear();

    if (!summary->upToDate && (cancelled || isCancelled())) {
        abortCleanup();
        summary->cancelled = true;
        summary->seconds = Seconds(start);
        Logf(log, "texcache: cancelled\n");
        return 130;
    }
    if (!summary->upToDate && !ok) {
        abortCleanup();
        summary->seconds = Seconds(start);
        Logf(log, "texcache: writing %s failed: %s\n", cachePath.c_str(), writeError.c_str());
        return 1;
    }

    for (size_t i = 0; i < sources.size(); i++)
        summary->sections[i].path = sources[i]->path;
    summary->dictionaries = (uint32_t)items.size();
    uint64_t finalCacheBytes = summary->upToDate ? oldCacheBytes : (uint64_t)sector * TexCache::SECTOR_BYTES;

    if (options.onProgress) {
        Progress progress;
        progress.phase = ProgressPhase::Converting;
        progress.completed = (unsigned)items.size();
        progress.total = (unsigned)items.size();
        progress.converted = summary->converted;
        progress.reused = summary->reused;
        progress.textures = summary->textures;
        progress.unsupported = summary->unsupported;
        progress.sourceBytes = totalSourceBytes;
        progress.totalSourceBytes = totalSourceBytes;
        progress.cacheBytes = finalCacheBytes;
        progress.elapsedSeconds = Seconds(start);
        progress.currentLabel = latestLabel;
        options.onProgress(progress);
    }

    if (!summary->upToDate) {
        if (options.onProgress) {
            Progress progress;
            progress.phase = ProgressPhase::Finalizing;
            progress.completed = (unsigned)items.size();
            progress.total = (unsigned)items.size();
            progress.converted = summary->converted;
            progress.reused = summary->reused;
            progress.textures = summary->textures;
            progress.unsupported = summary->unsupported;
            progress.sourceBytes = totalSourceBytes;
            progress.totalSourceBytes = totalSourceBytes;
            progress.cacheBytes = finalCacheBytes;
            progress.elapsedSeconds = Seconds(start);
            progress.currentLabel = CACHE_FILE;
            options.onProgress(progress);
        }

        std::vector<uint8_t> tables;
        BuildTables(sources, items, header, &tables);
        errno = 0;
        if (!WriteAllAt(file, tables.data(), tables.size(), 0)) {
            writeError = errno ? strerror(errno) : "short write";
            ok = false;
        }
#ifdef _WIN32
        if (ok && fflush(file) != 0) {
            writeError = strerror(errno);
            ok = false;
        }
        errno = 0;
        if (ok && _commit(_fileno(file)) != 0) {
            writeError = strerror(errno);
            ok = false;
        }
        errno = 0;
        if (fclose(file) != 0 && ok) {
            writeError = strerror(errno);
            ok = false;
        }
        file = nullptr;
        old.file.Close();
        if (ok && IsSymlink(cachePath)) {
            writeError = "refusing to overwrite symlink";
            ok = false;
        }
        DWORD moveError = ERROR_SUCCESS;
        if (!ok || !MoveReplaceWithRetry(temporary, cachePath, &moveError)) {
            std::string reason = !ok ? writeError : WinError(moveError);
            Logf(log, "texcache: writing %s failed: %s\n", cachePath.c_str(), reason.c_str());
            tempActive = false;
            RemoveFilePath(temporary);
            return 1;
        }
        tempActive = false;
#else
        errno = 0;
        if (ok && fsync(file) != 0) {
            writeError = strerror(errno);
            ok = false;
        }
        errno = 0;
        if (close(file) != 0 && ok) {
            writeError = strerror(errno);
            ok = false;
        }
        file = -1;
        old.file.Close();
        if (!ok) {
            Logf(log, "texcache: writing %s failed: %s\n", cachePath.c_str(), writeError.c_str());
            tempActive = false;
            RemoveFilePath(temporary);
            return 1;
        }
        errno = 0;
        if (rename(temporary.c_str(), cachePath.c_str()) != 0) {
            std::string reason = strerror(errno);
            Logf(log, "texcache: writing %s failed: %s\n", cachePath.c_str(), reason.c_str());
            tempActive = false;
            RemoveFilePath(temporary);
            return 1;
        }
        tempActive = false;
        int directory = open(output.c_str(), O_RDONLY | O_CLOEXEC);
        if (directory >= 0) {
            fsync(directory);
            close(directory);
        }
#endif
    }
    summary->cacheBytes = finalCacheBytes;
    summary->seconds = Seconds(start);
    Logf(log, "texcache: game %s\ntexcache: cache %s\n", game.c_str(), cachePath.c_str());
    PrintSummary(*summary, stats, log);
    return 0;
}

int Verify(const std::string &gameDirectory, const std::string &cacheFile, unsigned jobs, FILE *log)
{
    return Verify(gameDirectory, cacheFile, jobs, log, ProgressCallback(), nullptr);
}

int Verify(const std::string &gameDirectory, const std::string &cacheFile, unsigned jobs, FILE *log,
           ProgressCallback onProgress, std::atomic<bool> *cancel)
{
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    std::string game = RealPath(gameDirectory);
    if (game.empty() || !IsDirectory(game)) {
        Logf(log, "texcache: %s is not a directory\n", gameDirectory.c_str());
        return 1;
    }

    MappedFile cache;
    std::string error;
    TexCache::PackHeader header;
    if (!cache.Open(cacheFile, &error)) {
        Logf(log, "texcache: %s: not a readable cache (%s)\n", cacheFile.c_str(), error.c_str());
        return 1;
    }
    int headerStatus = TexCache::ReadHeader(cache.data, cache.size, &header);
    if (headerStatus != TexCache::OK) {
        Logf(log, "texcache: %s: not a readable cache (%s)\n", cacheFile.c_str(), TexCache::StatusText(headerStatus));
        return 1;
    }
    uint64_t sectionEnd = (uint64_t)header.sectionTableSector * TexCache::SECTOR_BYTES +
                          (uint64_t)header.sectionCount * TexCache::SECTION_BYTES;
    uint64_t slotEnd =
        (uint64_t)header.slotTableSector * TexCache::SECTOR_BYTES + (uint64_t)header.slotCount * TexCache::SLOT_BYTES;
    if ((uint64_t)header.dataSector * TexCache::SECTOR_BYTES > cache.size || sectionEnd > cache.size ||
        slotEnd > cache.size) {
        Logf(log, "texcache: %s: not a readable cache (%s)\n", cacheFile.c_str(),
             TexCache::StatusText(TexCache::ERR_TRUNCATED));
        return 1;
    }
    if (header.sectionCount == 0) {
        Logf(log, "texcache: %s: cache contains no sections\n", cacheFile.c_str());
        return 1;
    }

    TexCache::Initialise();
    struct Check {
        TexCache::PackSlot slot;
        bool valid = false;
        bool inRange = false;
        const uint8_t *source = nullptr;
        size_t sourceBytes = 0;
        std::string label;
        int result = 0;
    };
    std::vector<std::unique_ptr<MappedFile>> files;
    std::vector<Check> checks(header.slotCount);
    const uint8_t *slots = cache.data + (size_t)header.slotTableSector * TexCache::SECTOR_BYTES;
    unsigned missingSources = 0;
    uint64_t totalSourceBytes = 0;
    for (uint32_t i = 0; i < header.sectionCount; i++) {
        TexCache::PackSection section;
        if (TexCache::ReadSection(cache.data + (size_t)header.sectionTableSector * TexCache::SECTOR_BYTES +
                                      i * TexCache::SECTION_BYTES,
                                  &section) != TexCache::OK ||
            (uint64_t)section.firstSlot + section.slotCount > header.slotCount) {
            Logf(log, "texcache: %s: corrupt section table\n", cacheFile.c_str());
            return 1;
        }
        std::string relative = ResolveCase(game, section.path);
        std::unique_ptr<MappedFile> file(new MappedFile);
        if (relative.empty()) {
            Logf(log, "texcache: missing required source %s in %s\n", section.path, game.c_str());
            missingSources++;
            continue;
        }
        if (!file->Open(Join(game, relative), &error)) {
            Logf(log, "texcache: cannot read required source %s (%s)\n", section.path, error.c_str());
            missingSources++;
            continue;
        }
        for (uint32_t s = section.firstSlot; s < section.firstSlot + section.slotCount; s++) {
            Check &check = checks[s];
            check.valid = TexCache::ReadSlot(slots + (size_t)s * TexCache::SLOT_BYTES, &check.slot) == TexCache::OK;
            if (check.valid) {
                if (section.kind == TexCache::SECTION_LOOSE)
                    check.label = section.path;
                else
                    check.label =
                        std::string(section.path) + ":" + std::string(check.slot.name, strnlen(check.slot.name, 24));
            }
            uint64_t offset = section.kind == TexCache::SECTION_IMG
                                  ? (uint64_t)check.slot.sourceSector * TexCache::SECTOR_BYTES
                                  : 0;
            uint64_t bytes = section.kind == TexCache::SECTION_IMG
                                 ? (uint64_t)check.slot.sourceSectors * TexCache::SECTOR_BYTES
                                 : file->size;
            if (offset + bytes <= file->size) {
                check.inRange = true;
                check.source = file->data + offset;
                check.sourceBytes = (size_t)bytes;
                totalSourceBytes += bytes;
            }
        }
        files.push_back(std::move(file));
    }
    if (missingSources > 0) {
        Logf(log, "texcache: verify failed: %u required source(s) missing from %s\n", missingSources, game.c_str());
        return 1;
    }

    std::atomic<unsigned> completed(0);
    std::atomic<uint64_t> verifiedBytes(0);
    std::mutex labelLock;
    std::string latestLabel;
    auto emitVerifying = [&]() {
        if (!onProgress)
            return;
        std::string label;
        {
            std::lock_guard<std::mutex> guard(labelLock);
            label = latestLabel;
        }
        Progress progress;
        progress.phase = ProgressPhase::Verifying;
        progress.completed = completed.load(std::memory_order_relaxed);
        progress.total = (unsigned)checks.size();
        progress.sourceBytes = verifiedBytes.load(std::memory_order_relaxed);
        progress.totalSourceBytes = totalSourceBytes;
        progress.cacheBytes = cache.size;
        progress.elapsedSeconds = Seconds(start);
        progress.currentLabel = label;
        onProgress(progress);
    };
    emitVerifying();

    // 0 skipped, 1 same, 2 different
    ParallelResult verifyResult = RunParallelWithProgress(
        checks.size(), ResolveThreads(jobs), cancel,
        [&](size_t index) {
            Check &check = checks[index];
            if (check.valid && check.slot.state != TexCache::SLOT_EMPTY) {
                if (!check.inRange) {
                    bool expectedRange = check.slot.state == TexCache::SLOT_UNSUPPORTED &&
                                         check.slot.status == TexCache::ERR_RANGE && check.slot.sourceHash == 0;
                    check.result = expectedRange ? 1 : 2;
                } else {
                    TexCache::Buffer native;
                    unsigned textures = 0;
                    int encoder =
                        check.slot.state == TexCache::SLOT_CONVERTED ? check.slot.status : TexCache::ENCODER_MEDIUM;
                    bool same =
                        TexCache::Fnv1a64(TexCache::FNV_OFFSET, check.source, check.sourceBytes) == check.slot.sourceHash;
                    if (encoder >= TexCache::ENCODER_COUNT) {
                        check.result = 2;
                    } else {
                        int status = TexCache::ConvertDictionary(check.source, check.sourceBytes, &native, &textures,
                                                                 nullptr, encoder);
                        if (check.slot.state == TexCache::SLOT_UNSUPPORTED) {
                            same = same && status == check.slot.status;
                        } else {
                            uint64_t offset = (uint64_t)check.slot.nativeSector * TexCache::SECTOR_BYTES;
                            same = same && status == TexCache::OK && offset + check.slot.nativeBytes <= cache.size &&
                                   native.Size() == check.slot.nativeBytes && textures == check.slot.textureCount &&
                                   (native.Size() == 0 || memcmp(native.Data(), cache.data + offset, native.Size()) == 0) &&
                                   TexCache::Crc32(0, native.Data(), native.Size()) == check.slot.nativeCrc;
                        }
                        check.result = same ? 1 : 2;
                    }
                }
            }
            completed.fetch_add(1, std::memory_order_relaxed);
            verifiedBytes.fetch_add(check.sourceBytes, std::memory_order_relaxed);
            if (!check.label.empty()) {
                std::lock_guard<std::mutex> guard(labelLock);
                latestLabel = check.label;
            }
        },
        emitVerifying);

    if (verifyResult == ParallelResult::Cancelled) {
        Logf(log, "texcache: verify cancelled\n");
        return 130;
    }
    if (verifyResult == ParallelResult::SpawnFailed) {
        Logf(log, "texcache: failed to create worker threads\n");
        return 1;
    }
    emitVerifying();

    unsigned same = 0, different = 0, skipped = 0, settings[TexCache::ENCODER_COUNT] = {};
    // Same, by the setting each slot records
    for (const Check &check : checks) {
        if (check.result == 1) {
            same++;
            if (check.slot.state == TexCache::SLOT_CONVERTED && check.slot.status < TexCache::ENCODER_COUNT)
                settings[check.slot.status]++;
        } else if (check.result == 2) {
            different++;
            if (different <= 20)
                Logf(log, "different: %.24s sector %u\n", check.slot.name, check.slot.sourceSector);
        } else {
            skipped++;
        }
    }
    std::string bySetting;
    for (int e = 0; e < TexCache::ENCODER_COUNT; e++)
        if (settings[e])
            bySetting += std::string(bySetting.empty() ? "" : ", ") + TexCache::EncoderName(e) + " " +
                         std::to_string(settings[e]);
    Logf(log, "verify: %u entries identical to a fresh conversion (%s), %u different, %u not committed\n", same,
         bySetting.c_str(), different, skipped);
    return different ? 1 : 0;
}

int Plan(const std::string &gameDirectory, const std::string &cacheDirectory, FILE *log)
{
    TexCache::CacheGenerator generator(TexCache::ENCODER_MEDIUM, TexCache::GENERATOR_CONSOLE);
    std::string game = RealPath(gameDirectory);
    if (game.empty() || !IsDirectory(game) || !generator.Plan(game.c_str())) {
        Logf(log, "texcache: %s: sources unreadable\n", gameDirectory.c_str());
        return 1;
    }
    std::string cache = Join(cacheDirectory, CACHE_FILE);
    int status = generator.Open(cache.c_str(), (cache + ".tmp").c_str(), true);
    if (status != TexCache::OK) {
        Logf(log, "texcache: %s: %s\n", cache.c_str(), TexCache::StatusText(status));
        return 1;
    }
    static const char *const targets[] = {"complete", "fill in place", "new file", "left as is"};
    unsigned copies = 0;
    for (uint32_t i = 0; i < generator.ItemCount(); i++)
        copies += generator.Item(i).action == TexCache::GENERATE_COPY;
    Logf(log, "plan: %u sources, %u dictionaries; %s (%s); pending %u (%u copies), %llu source bytes to convert\n",
         (unsigned)generator.SourceCount(), (unsigned)generator.ItemCount(), targets[generator.Target()],
         generator.TargetReason(), (unsigned)generator.PendingCount(), copies,
         (unsigned long long)generator.PendingSourceBytes());
    // Left as is: nothing pending to list
    for (uint32_t i = 0, shown = 0; generator.PendingCount() && i < generator.ItemCount() && shown < 20; i++) {
        const TexCache::GenerateItem &item = generator.Item(i);
        if (item.action == TexCache::GENERATE_KEEP)
            continue;
        Logf(log, "pending: %s:%.24s %s\n", generator.Source(item.source).path, item.slot.name,
             item.action == TexCache::GENERATE_COPY ? "copy" : "convert");
        shown++;
    }
    return 0;
}

int Dump(const std::string &gameDirectory, const std::string &cacheDirectory, const std::string &sectionPath,
         const std::string &entry, const std::string &pngDirectory)
{
    TexCache::Initialise();
    MappedFile pack;
    std::string error;
    if (!pack.Open(Join(cacheDirectory, CACHE_FILE), &error)) {
        fprintf(stderr, "texcache: %s\n", error.c_str());
        return 1;
    }
    TexCache::PackHeader header;
    int status = TexCache::ReadHeader(pack.data, pack.size, &header);
    if (status != TexCache::OK) {
        fprintf(stderr, "texcache: %s\n", TexCache::StatusText(status));
        return 1;
    }
    std::string wanted = Normalize(sectionPath);
    for (uint32_t i = 0; i < header.sectionCount; i++) {
        TexCache::PackSection section;
        size_t offset = (size_t)header.sectionTableSector * TexCache::SECTOR_BYTES + i * TexCache::SECTION_BYTES;
        if (offset + TexCache::SECTION_BYTES > pack.size ||
            TexCache::ReadSection(pack.data + offset, &section) != TexCache::OK || wanted != section.path)
            continue;
        if ((uint64_t)section.firstSlot + section.slotCount > header.slotCount) {
            fprintf(stderr, "texcache: section %s slot range exceeds header\n", section.path);
            return 1;
        }
        for (uint32_t s = 0; s < section.slotCount; s++) {
            TexCache::PackSlot slot;
            size_t slotOffset = (size_t)header.slotTableSector * TexCache::SECTOR_BYTES +
                                (size_t)(section.firstSlot + s) * TexCache::SLOT_BYTES;
            if (slotOffset + TexCache::SLOT_BYTES > pack.size ||
                TexCache::ReadSlot(pack.data + slotOffset, &slot) != TexCache::OK ||
                CompareNoCaseN(slot.name, entry.c_str(), 24) != 0)
                continue;
            if (!TexCache::SlotUsable(slot) ||
                (uint64_t)slot.nativeSector * TexCache::SECTOR_BYTES + slot.nativeBytes > pack.size) {
                fprintf(stderr, "texcache: %s has no native data\n", entry.c_str());
                return 1;
            }
            MakeDirectories(pngDirectory);
            std::string stem = SafeName(entry.substr(0, entry.find('.')));
            int files = 0;
            ForEachTexture(pack.data + (size_t)slot.nativeSector * TexCache::SECTOR_BYTES, slot.nativeBytes,
                           [&](const uint8_t *data, size_t bytes) {
                               TexCache::NativeHeader native;
                               if (TexCache::ReadNativeHeader(data, bytes, &native) != TexCache::OK)
                                   return;
                               bool alpha = native.gpuFormat == TexCache::GPU_FORMAT_ETC1A4;
                               uint32_t level0 = TexCache::Level0Bytes(native.gpuFormat, native.width, native.height);
                               for (unsigned level = 0; level < native.levels; level++) {
                                   unsigned w = native.width >> level, h = native.height >> level;
                                   std::vector<uint8_t> rgba((size_t)w * h * 4);
                                   TexCache::DecodeEtc(data + TexCache::NATIVE_HEADER_BYTES +
                                                           TexCache::LevelOffset(level0, level),
                                                       w, h, alpha, rgba.data());
                                   TexCache::FlipRows(rgba.data(), w, h);
                                   std::string path = Join(pngDirectory, stem + "-" + SafeName(native.name) + "-native-L" +
                                                                             std::to_string(level) + ".png");
                                   if (WritePng(path, rgba.data(), w, h)) {
                                       printf("%s %ux%u %s\n", path.c_str(), w, h, alpha ? "ETC1A4" : "ETC1");
                                       files++;
                                   }
                               }
                           });

            MappedFile source;
            const std::string realGame = RealPath(gameDirectory);
            std::string relative = realGame.empty() ? std::string() : ResolveCase(realGame, section.path);
            if (!realGame.empty() && !relative.empty() && source.Open(Join(realGame, relative), &error)) {
                const uint8_t *data = source.data;
                size_t bytes = source.size;
                if (section.kind == TexCache::SECTION_IMG) {
                    uint64_t end = ((uint64_t)slot.sourceSector + slot.sourceSectors) * TexCache::SECTOR_BYTES;
                    if (end > source.size)
                        bytes = 0;
                    else {
                        data += (size_t)slot.sourceSector * TexCache::SECTOR_BYTES;
                        bytes = (size_t)slot.sourceSectors * TexCache::SECTOR_BYTES;
                    }
                }
                ForEachTexture(data, bytes, [&](const uint8_t *textureData, size_t textureBytes) {
                    TexCache::SourceTexture texture;
                    if (TexCache::ParseTexture(textureData, textureBytes, &texture) != TexCache::OK)
                        return;
                    for (unsigned level = 0; level < texture.levels; level++) {
                        unsigned w = std::max(1u, texture.width >> level), h = std::max(1u, texture.height >> level);
                        std::vector<uint8_t> rgba((size_t)w * h * 4);
                        if (TexCache::DecodeLevel(texture, level, rgba.data()) != TexCache::OK)
                            break;
                        std::string path = Join(pngDirectory, stem + "-" + SafeName(texture.name) + "-source-L" +
                                                                  std::to_string(level) + ".png");
                        if (WritePng(path, rgba.data(), w, h)) {
                            printf("%s %ux%u %s\n", path.c_str(), w, h, TexCache::PixelFormatName(texture.pixelFormat));
                            files++;
                        }
                    }
                });
            }
            return files ? 0 : 1;
        }
    }
    fprintf(stderr, "texcache: %s:%s not found in the cache\n", sectionPath.c_str(), entry.c_str());
    return 1;
}

}  // namespace TexCacheHost
