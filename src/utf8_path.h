#ifndef GTASA_3DS_UTF8_PATH_H
#define GTASA_3DS_UTF8_PATH_H

#include <cerrno>
#include <cstdio>
#include <filesystem>
#include <limits>
#include <string>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace PathUtil {

#ifdef _WIN32

inline bool Utf8ToWide(const std::string &utf8, std::wstring *out)
{
    if (!out)
        return false;
    out->clear();
    if (utf8.empty())
        return true;
    if (utf8.find('\0') != std::string::npos ||
        utf8.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
        return false;
    }
    const int wideLen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(),
                                            static_cast<int>(utf8.size()), nullptr, 0);
    if (wideLen <= 0)
        return false;
    std::wstring wide(static_cast<size_t>(wideLen), L'\0');
    const int written = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(),
                                            static_cast<int>(utf8.size()), &wide[0], wideLen);
    if (written != wideLen)
        return false;
    *out = std::move(wide);
    return true;
}

inline bool WideToUtf8(const wchar_t *wide, size_t wideLen, std::string *out)
{
    if (!out)
        return false;
    out->clear();
    if (wideLen == 0)
        return true;
    if (!wide || wideLen > static_cast<size_t>(std::numeric_limits<int>::max()))
        return false;
    const DWORD flags = WC_ERR_INVALID_CHARS;
    const int utf8Len = WideCharToMultiByte(CP_UTF8, flags, wide, static_cast<int>(wideLen),
                                            nullptr, 0, nullptr, nullptr);
    if (utf8Len <= 0)
        return false;
    std::string utf8(static_cast<size_t>(utf8Len), '\0');
    const int written = WideCharToMultiByte(CP_UTF8, flags, wide, static_cast<int>(wideLen),
                                            &utf8[0], utf8Len, nullptr, nullptr);
    if (written != utf8Len)
        return false;
    *out = std::move(utf8);
    return true;
}

inline bool WideToUtf8(const std::wstring &wide, std::string *out)
{
    return WideToUtf8(wide.data(), wide.size(), out);
}

#endif

inline std::filesystem::path PathFromUtf8(const std::string &utf8)
{
#ifdef _WIN32
    if (utf8.empty())
        return std::filesystem::path();
    std::wstring wide;
    if (!Utf8ToWide(utf8, &wide))
        return std::filesystem::path();
    return std::filesystem::path(std::move(wide));
#else
    return std::filesystem::path(utf8);
#endif
}

inline bool PathToUtf8NoThrow(const std::filesystem::path &path, std::string *out)
{
    if (!out)
        return false;
#ifdef _WIN32
    try {
        const std::wstring &native = path.native();
        return WideToUtf8(native.data(), native.size(), out);
    } catch (...) {
        out->clear();
        return false;
    }
#else
    try {
        *out = path.string();
        return true;
    } catch (...) {
        out->clear();
        return false;
    }
#endif
}

inline bool PathToGenericUtf8NoThrow(const std::filesystem::path &path, std::string *out)
{
    if (!out)
        return false;
#ifdef _WIN32
    if (!PathToUtf8NoThrow(path, out))
        return false;
    for (char &c : *out) {
        if (c == '\\')
            c = '/';
    }
    return true;
#else
    try {
        *out = path.generic_string();
        return true;
    } catch (...) {
        out->clear();
        return false;
    }
#endif
}

inline std::string SafePathString(const std::filesystem::path &path)
{
    std::string out;
    if (PathToUtf8NoThrow(path, &out))
        return out;
    return "<unrepresentable path>";
}

inline FILE *OpenFileUtf8(const std::string &path, const char *mode)
{
    if (path.empty() || !mode || mode[0] == '\0' || path.find('\0') != std::string::npos) {
        errno = EINVAL;
        return nullptr;
    }
#ifdef _WIN32
    std::wstring widePath;
    if (!Utf8ToWide(path, &widePath)) {
        errno = EINVAL;
        return nullptr;
    }
    std::wstring wideMode;
    for (const char *p = mode; *p != '\0'; ++p) {
        if (static_cast<unsigned char>(*p) >= 0x80u) {
            errno = EINVAL;
            return nullptr;
        }
        wideMode.push_back(static_cast<wchar_t>(*p));
    }
    errno = 0;
    return _wfopen(widePath.c_str(), wideMode.c_str());
#else
    errno = 0;
    return std::fopen(path.c_str(), mode);
#endif
}

inline bool RemoveFileUtf8(const std::string &path)
{
    if (path.empty() || path.find('\0') != std::string::npos)
        return false;
    try {
        std::error_code ec;
        const std::filesystem::path fsPath = PathFromUtf8(path);
        if (fsPath.empty())
            return false;
        return std::filesystem::remove(fsPath, ec) && !ec;
    } catch (...) {
        return false;
    }
}

}  // namespace PathUtil

#endif
