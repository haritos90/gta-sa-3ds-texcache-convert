#ifndef _WIN32
#ifndef _FILE_OFFSET_BITS
#define _FILE_OFFSET_BITS 64
#endif
#endif

#include "pc_downgrade.h"

#include "utf8_path.h"
#include "zip_reader.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <limits>
#include <mutex>
#include <set>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace PcDowngrade {

namespace fs = std::filesystem;

namespace {

constexpr size_t COPY_BUFFER_SIZE = 256u * 1024u;
constexpr size_t MAX_EXE_ARCHIVE_BYTES = 64u * 1024u * 1024u;
constexpr uint64_t MIN_PATCH_OUTPUT_CAP = 512ULL * 1024u * 1024u;
constexpr uint64_t MAX_PATCH_OUTPUT_CAP = 2ULL * 1024u * 1024u * 1024u;
constexpr char CACHE_APP_DIR_NAME[] = "gta-sa-multiplatform-downgrader";

const char *const LAYOUT_PREFIXES[] = {
    "jpd/files/patches/",
    "files/patches/",
    "patches/",
    "",
};

void SetError(std::string *error, const std::string &message)
{
    if (error)
        *error = message;
}

bool PathToStringNoThrow(const fs::path &p, std::string *out)
{
    return PathUtil::PathToUtf8NoThrow(p, out);
}

bool PathToGenericStringNoThrow(const fs::path &p, std::string *out)
{
    return PathUtil::PathToGenericUtf8NoThrow(p, out);
}

std::string SafePathString(const fs::path &p)
{
    return PathUtil::SafePathString(p);
}

bool IsAsciiSpace(unsigned char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f';
}

bool IsAsciiAlpha(unsigned char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

std::string BytesToHex(const uint8_t *bytes, size_t count)
{
    static const char HEX[] = "0123456789abcdef";
    std::string out(count * 2u, '0');
    for (size_t i = 0; i < count; i++) {
        out[i * 2u] = HEX[bytes[i] >> 4];
        out[i * 2u + 1u] = HEX[bytes[i] & 0x0Fu];
    }
    return out;
}

std::string AsciiLower(std::string text)
{
    for (char &ch : text) {
        if (ch >= 'A' && ch <= 'Z')
            ch = static_cast<char>(ch - 'A' + 'a');
    }
    return text;
}

bool EqualsIgnoreCase(const std::string &a, const std::string &b)
{
    if (a.size() != b.size())
        return false;
    for (size_t i = 0; i < a.size(); i++) {
        unsigned char ca = static_cast<unsigned char>(a[i]);
        unsigned char cb = static_cast<unsigned char>(b[i]);
        if (ca >= 'A' && ca <= 'Z')
            ca = static_cast<unsigned char>(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z')
            cb = static_cast<unsigned char>(cb - 'A' + 'a');
        if (ca != cb)
            return false;
    }
    return true;
}

bool HasSuffixIgnoreCase(const std::string &text, const char *suffix)
{
    size_t slen = std::strlen(suffix);
    if (text.size() < slen)
        return false;
    for (size_t i = 0; i < slen; i++) {
        unsigned char ca = static_cast<unsigned char>(text[text.size() - slen + i]);
        unsigned char cb = static_cast<unsigned char>(suffix[i]);
        if (ca >= 'A' && ca <= 'Z')
            ca = static_cast<unsigned char>(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z')
            cb = static_cast<unsigned char>(cb - 'A' + 'a');
        if (ca != cb)
            return false;
    }
    return true;
}

std::string TrimWhitespace(const std::string &s)
{
    size_t start = 0;
    while (start < s.size() && IsAsciiSpace(static_cast<unsigned char>(s[start])))
        start++;
    size_t end = s.size();
    while (end > start && IsAsciiSpace(static_cast<unsigned char>(s[end - 1u])))
        end--;
    return s.substr(start, end - start);
}

std::string CleanPosixPath(const std::string &raw)
{
    std::string slash = raw;
    for (char &ch : slash) {
        if (ch == '\\')
            ch = '/';
    }

    std::vector<std::string> parts;
    size_t pos = 0;
    while (pos < slash.size()) {
        size_t next = slash.find('/', pos);
        if (next == std::string::npos)
            next = slash.size();
        std::string seg = slash.substr(pos, next - pos);
        pos = next + 1u;
        if (seg.empty() || seg == ".")
            continue;
        if (seg == "..") {
            if (!parts.empty() && parts.back() != "..")
                parts.pop_back();
            else
                parts.push_back(seg);
        } else {
            parts.push_back(std::move(seg));
        }
    }

    if (parts.empty())
        return ".";
    std::string out;
    for (size_t i = 0; i < parts.size(); i++) {
        if (i > 0)
            out.push_back('/');
        out += parts[i];
    }
    return out;
}

std::string NormalizeRelPath(const std::string &relPath)
{
    std::string s = relPath;
    for (char &ch : s) {
        if (ch == '\\')
            ch = '/';
    }
    while (s.size() >= 2u && s[0] == '.' && s[1] == '/')
        s.erase(0, 2u);
    while (!s.empty() && s[0] == '/')
        s.erase(0, 1u);
    if (s.empty())
        return "";
    return CleanPosixPath(s);
}

std::string PosixBaseName(const std::string &path)
{
    std::string s = path;
    for (char &ch : s) {
        if (ch == '\\')
            ch = '/';
    }
    while (s.size() > 1u && s.back() == '/')
        s.pop_back();
    size_t slash = s.rfind('/');
    return slash == std::string::npos ? s : s.substr(slash + 1u);
}

bool HasDotDotSegment(const std::string &slashPath)
{
    size_t pos = 0;
    while (pos < slashPath.size()) {
        size_t next = slashPath.find('/', pos);
        if (next == std::string::npos)
            next = slashPath.size();
        if (next - pos == 2u && slashPath[pos] == '.' && slashPath[pos + 1u] == '.')
            return true;
        pos = next + 1u;
    }
    return false;
}

std::string NormalizeEntryName(const std::string &name)
{
    if (name.find('\0') != std::string::npos)
        return "";
    std::string s = name;
    for (char &ch : s) {
        if (ch == '\\')
            ch = '/';
    }
    if (s.size() >= 2u && IsAsciiAlpha(static_cast<unsigned char>(s[0])) && s[1] == ':')
        return "";
    size_t start = 0;
    while (start < s.size() && s[start] == '/')
        start++;
    if (start >= s.size())
        return "";
    const std::string trimmed = s.substr(start);
    if ((trimmed.size() >= 2u && IsAsciiAlpha(static_cast<unsigned char>(trimmed[0])) && trimmed[1] == ':') ||
        HasDotDotSegment(trimmed)) {
        return "";
    }
    std::string cleaned = CleanPosixPath(trimmed);
    if (cleaned.empty() || cleaned == "." || cleaned == ".." || cleaned.rfind("../", 0) == 0)
        return "";
    return AsciiLower(cleaned);
}

bool NormalizePatchQueryPath(const std::string &relPath, std::string *out, std::string *error)
{
    if (relPath.find('\0') != std::string::npos) {
        SetError(error, "patches: invalid patch path \"" + relPath + "\"");
        return false;
    }
    std::string s = TrimWhitespace(relPath);
    for (char &ch : s) {
        if (ch == '\\')
            ch = '/';
    }
    if (s.size() >= 2u && IsAsciiAlpha(static_cast<unsigned char>(s[0])) && s[1] == ':') {
        SetError(error, "patches: invalid patch path \"" + relPath + "\"");
        return false;
    }
    size_t start = 0;
    while (start < s.size() && s[start] == '/')
        start++;
    if (start >= s.size()) {
        SetError(error, "patches: empty patch path");
        return false;
    }
    const std::string trimmed = s.substr(start);
    if ((trimmed.size() >= 2u && IsAsciiAlpha(static_cast<unsigned char>(trimmed[0])) && trimmed[1] == ':') ||
        HasDotDotSegment(trimmed)) {
        SetError(error, "patches: invalid patch path \"" + relPath + "\"");
        return false;
    }
    std::string cleaned = CleanPosixPath(trimmed);
    if (cleaned.empty() || cleaned == "." || cleaned == ".." || cleaned.rfind("../", 0) == 0) {
        SetError(error, "patches: invalid patch path \"" + relPath + "\"");
        return false;
    }
    *out = AsciiLower(cleaned);
    return true;
}

int ClampJobs(int jobs, size_t itemCount)
{
    if (itemCount == 0)
        return 0;
    if (jobs <= 0) {
        unsigned hw = std::thread::hardware_concurrency();
        jobs = hw > 0 ? static_cast<int>(hw) : 1;
    }
    if (jobs < 1)
        jobs = 1;
    if (static_cast<size_t>(jobs) > itemCount)
        jobs = static_cast<int>(itemCount);
    return jobs;
}

bool IsCancelled(const std::atomic<bool> *cancel, const std::atomic<bool> *secondary = nullptr)
{
    return (cancel && cancel->load(std::memory_order_relaxed)) ||
           (secondary && secondary->load(std::memory_order_relaxed));
}

bool HashFileInternal(const std::string &path, bool computeSha256, std::string *md5Out,
                      std::string *sha256Out, std::string *error, const std::atomic<bool> *cancelA,
                      const std::atomic<bool> *cancelB)
{
    FILE *file = PathUtil::OpenFileUtf8(path, "rb");
    if (!file) {
        const int err = errno;
        SetError(error, "open \"" + path + "\": " + std::generic_category().message(err));
        return false;
    }

    Md5Hasher md5;
    Sha256Hasher sha256;
    std::vector<uint8_t> buf(COPY_BUFFER_SIZE);

    for (;;) {
        if (IsCancelled(cancelA, cancelB)) {
            std::fclose(file);
            SetError(error, "operation cancelled");
            return false;
        }
        errno = 0;
        size_t got = std::fread(buf.data(), 1, buf.size(), file);
        if (got > 0) {
            md5.Update(buf.data(), got);
            if (computeSha256)
                sha256.Update(buf.data(), got);
        }
        if (got < buf.size()) {
            if (std::ferror(file)) {
                const int err = errno;
                std::fclose(file);
                SetError(error, "read \"" + path + "\": " + std::generic_category().message(err));
                return false;
            }
            break;
        }
    }

    std::fclose(file);
    if (md5Out)
        *md5Out = md5.FinalHex();
    if (sha256Out)
        *sha256Out = computeSha256 ? sha256.FinalHex() : std::string();
    return true;
}

bool ResolveExistingPrefix(const fs::path &absPath, fs::path *resolvedOut, std::string *error)
{
    fs::path cur = absPath.lexically_normal();
    std::vector<fs::path> tail;
    for (;;) {
        std::error_code ec;
        fs::path resolved = fs::canonical(cur, ec);
        if (!ec) {
            for (size_t i = tail.size(); i-- > 0;)
                resolved /= tail[i];
            *resolvedOut = std::move(resolved);
            return true;
        }
        std::error_code symEc;
        fs::file_status symStatus = fs::symlink_status(cur, symEc);
        if (symStatus.type() != fs::file_type::not_found ||
            (symEc && symEc != std::errc::no_such_file_or_directory)) {
            SetError(error, "resolve symlinks for \"" + SafePathString(absPath) + "\": " +
                                (ec ? ec.message() : std::string("dangling or inaccessible symlink")));
            return false;
        }
        fs::path parent = cur.parent_path();
        if (parent == cur || parent.empty()) {
            *resolvedOut = absPath;
            return true;
        }
        tail.push_back(cur.filename());
        cur = parent;
    }
}

bool ResolveCaseInsensitive(const fs::path &root, const std::string &relPath, fs::path *foundPath,
                            bool *found, std::string *error)
{
    *found = false;
    foundPath->clear();

    std::string clean = NormalizeRelPath(relPath);
    if (clean.empty() || clean == ".")
        return true;

    fs::path direct = root / PathUtil::PathFromUtf8(clean);
    std::error_code ec;
    fs::file_status directStatus = fs::status(direct, ec);
    if (!ec && fs::exists(directStatus)) {
        if (!fs::is_directory(directStatus)) {
            *foundPath = direct;
            *found = true;
        }
        return true;
    }

    fs::path cur = root;
    size_t pos = 0;
    while (pos < clean.size()) {
        size_t next = clean.find('/', pos);
        if (next == std::string::npos)
            next = clean.size();
        std::string part = clean.substr(pos, next - pos);
        pos = next + 1u;

        std::error_code dirEc;
        fs::directory_iterator it(cur, dirEc);
        if (dirEc) {
            std::error_code existEc;
            if (!fs::exists(cur, existEc))
                return true;
            SetError(error, "read directory \"" + SafePathString(cur) + "\": " + dirEc.message());
            return false;
        }

        std::string matched;
        for (const fs::directory_entry &entry : it) {
            std::string name;
            if (!PathToStringNoThrow(entry.path().filename(), &name))
                continue;
            if (name == part) {
                matched = std::move(name);
                break;
            }
            if (matched.empty() && EqualsIgnoreCase(name, part))
                matched = std::move(name);
        }
        if (matched.empty())
            return true;
        cur /= PathUtil::PathFromUtf8(matched);
    }

    std::error_code finalEc;
    fs::file_status finalStatus = fs::status(cur, finalEc);
    if (finalEc) {
        std::error_code existEc;
        if (!fs::exists(cur, existEc))
            return true;
        SetError(error, "stat \"" + SafePathString(cur) + "\": " + finalEc.message());
        return false;
    }
    if (!fs::exists(finalStatus) || fs::is_directory(finalStatus))
        return true;

    *foundPath = cur;
    *found = true;
    return true;
}

bool FindSubdirCaseInsensitive(const fs::path &base, const std::vector<std::string> &parts,
                               fs::path *resolved)
{
    fs::path cur = base;
    for (const std::string &part : parts) {
        std::error_code ec;
        fs::directory_iterator it(cur, ec);
        if (ec)
            return false;
        fs::path matched;
        for (const fs::directory_entry &entry : it) {
            std::string name;
            if (!PathToStringNoThrow(entry.path().filename(), &name))
                continue;
            if (!EqualsIgnoreCase(name, part))
                continue;
            std::error_code stEc;
            if (fs::is_directory(entry.path(), stEc) && !stEc) {
                matched = entry.path();
                break;
            }
        }
        if (matched.empty())
            return false;
        cur = matched;
    }
    *resolved = cur;
    return true;
}

fs::path LocatePatchesRoot(const fs::path &baseDir)
{
    const std::vector<std::vector<std::string>> candidates = {
        {"JPD", "files", "patches"},
        {"files", "patches"},
        {"patches"},
    };
    for (const auto &parts : candidates) {
        fs::path found;
        if (FindSubdirCaseInsensitive(baseDir, parts, &found))
            return found;
    }
    return baseDir;
}

class ZipStreamAdapter final : public JojoDiff::SequentialReader {
public:
    explicit ZipStreamAdapter(std::unique_ptr<ZipReader::EntryStream> stream)
        : stream_(std::move(stream))
    {
    }

    bool Read(uint8_t *dst, size_t maxBytes, size_t *bytesRead, std::string *error) override
    {
        return stream_->Read(dst, maxBytes, bytesRead, error);
    }

private:
    std::unique_ptr<ZipReader::EntryStream> stream_;
};

std::unique_ptr<JojoDiff::SequentialReader> ExtractExecutableFromBytes(std::vector<uint8_t> data,
                                                                       const std::string &sourceDesc,
                                                                       std::string *error,
                                                                       const std::atomic<bool> *cancel = nullptr)
{
    if (IsCancelled(cancel)) {
        SetError(error, "operation cancelled");
        return nullptr;
    }
    if (data.size() > MAX_EXE_ARCHIVE_BYTES) {
        SetError(error, "patches: executable payload in \"" + sourceDesc +
                            "\" exceeds maximum allowed size");
        return nullptr;
    }
    if (data.size() >= 2u && data[0] == 'M' && data[1] == 'Z') {
        return std::make_unique<JojoDiff::MemoryReader>(std::move(data));
    }

    ZipReader::Archive nested;
    if (!nested.OpenMemory(std::move(data), error)) {
        if (error)
            *error = "patches: open nested executable archive from \"" + sourceDesc + "\": " + *error;
        return nullptr;
    }

    const auto &entries = nested.Entries();
    for (size_t i = 0; i < entries.size(); i++) {
        if (entries[i].isDirectory)
            continue;
        std::vector<uint8_t> exeBytes;
        if (!nested.ReadEntry(i, &exeBytes, error, MAX_EXE_ARCHIVE_BYTES, cancel)) {
            if (error && !IsCancelled(cancel)) {
                *error = "patches: extract \"" + entries[i].name +
                         "\" from nested executable archive: " + *error;
            }
            return nullptr;
        }
        return std::make_unique<JojoDiff::MemoryReader>(std::move(exeBytes));
    }

    SetError(error, "patches: nested executable archive in \"" + sourceDesc + "\" contains no files");
    return nullptr;
}

class ZipPatchProvider final : public PatchProvider {
public:
    ZipPatchProvider(ZipReader::Archive archive, std::string source)
        : archive_(std::move(archive)), source_(std::move(source))
    {
        const auto &entries = archive_.Entries();
        for (size_t i = 0; i < entries.size(); i++) {
            const auto &e = entries[i];
            if (e.isDirectory)
                continue;
            std::string key = NormalizeEntryName(e.name);
            if (!key.empty())
                index_[key] = i;
        }
    }

    std::string Source() const override { return source_; }

    std::unique_ptr<JojoDiff::SequentialReader> OpenPatch(const std::string &relPath,
                                                          std::string *error) const override
    {
        std::string norm;
        if (!NormalizePatchQueryPath(relPath, &norm, error))
            return nullptr;
        size_t entryIndex = 0;
        if (!FindEntry(norm + ".jpp", &entryIndex)) {
            SetError(error, "patches: patch \"" + relPath + "\" not found in \"" + source_ + "\"");
            return nullptr;
        }
        auto stream = archive_.OpenEntry(entryIndex, error);
        if (!stream)
            return nullptr;
        return std::make_unique<ZipStreamAdapter>(std::move(stream));
    }

    std::unique_ptr<JojoDiff::SequentialReader> OpenExecutable(std::string *error) const override
    {
        return OpenExecutable(error, nullptr);
    }

    std::unique_ptr<JojoDiff::SequentialReader> OpenExecutable(
        std::string *error, const std::atomic<bool> *cancel) const override
    {
        if (IsCancelled(cancel)) {
            SetError(error, "operation cancelled");
            return nullptr;
        }
        size_t entryIndex = 0;
        if (!FindEntry("game.jpp", &entryIndex)) {
            SetError(error, "patches: game.jpp not found in \"" + source_ + "\"");
            return nullptr;
        }
        std::vector<uint8_t> data;
        if (!archive_.ReadEntry(entryIndex, &data, error, MAX_EXE_ARCHIVE_BYTES, cancel))
            return nullptr;
        return ExtractExecutableFromBytes(std::move(data), source_, error, cancel);
    }

private:
    bool FindEntry(const std::string &suffix, size_t *indexOut) const
    {
        for (const char *prefix : LAYOUT_PREFIXES) {
            auto it = index_.find(std::string(prefix) + suffix);
            if (it != index_.end()) {
                *indexOut = it->second;
                return true;
            }
        }
        return false;
    }

    ZipReader::Archive archive_;
    std::string source_;
    std::unordered_map<std::string, size_t> index_;
};

class DirPatchProvider final : public PatchProvider {
public:
    DirPatchProvider(std::string root, std::unordered_map<std::string, std::string> index)
        : root_(std::move(root)), index_(std::move(index))
    {
    }

    std::string Source() const override { return root_; }

    std::unique_ptr<JojoDiff::SequentialReader> OpenPatch(const std::string &relPath,
                                                          std::string *error) const override
    {
        std::string norm;
        if (!NormalizePatchQueryPath(relPath, &norm, error))
            return nullptr;
        auto it = index_.find(norm + ".jpp");
        if (it == index_.end()) {
            SetError(error, "patches: patch \"" + relPath + "\" not found in \"" + root_ + "\"");
            return nullptr;
        }
        auto reader = std::make_unique<JojoDiff::FileReader>();
        if (!reader->Open(it->second, error))
            return nullptr;
        return reader;
    }

    std::unique_ptr<JojoDiff::SequentialReader> OpenExecutable(std::string *error) const override
    {
        return OpenExecutable(error, nullptr);
    }

    std::unique_ptr<JojoDiff::SequentialReader> OpenExecutable(
        std::string *error, const std::atomic<bool> *cancel) const override
    {
        if (IsCancelled(cancel)) {
            SetError(error, "operation cancelled");
            return nullptr;
        }
        auto it = index_.find("game.jpp");
        if (it == index_.end()) {
            SetError(error, "patches: game.jpp not found in \"" + root_ + "\"");
            return nullptr;
        }
        FILE *f = PathUtil::OpenFileUtf8(it->second, "rb");
        if (!f) {
            const int err = errno;
            SetError(error, "patches: open \"" + it->second + "\": " +
                                std::generic_category().message(err));
            return nullptr;
        }
        std::vector<uint8_t> data;
        uint8_t buf[65536];
        for (;;) {
            if (IsCancelled(cancel)) {
                std::fclose(f);
                SetError(error, "operation cancelled");
                return nullptr;
            }
            errno = 0;
            size_t got = std::fread(buf, 1, sizeof(buf), f);
            if (got > 0) {
                if (got > MAX_EXE_ARCHIVE_BYTES - data.size()) {
                    std::fclose(f);
                    SetError(error, "patches: executable archive \"" + it->second +
                                        "\" exceeds maximum allowed size");
                    return nullptr;
                }
                data.insert(data.end(), buf, buf + got);
            }
            if (got < sizeof(buf)) {
                if (std::ferror(f)) {
                    const int err = errno;
                    std::fclose(f);
                    SetError(error, "patches: read \"" + it->second + "\": " +
                                        std::generic_category().message(err));
                    return nullptr;
                }
                break;
            }
        }
        std::fclose(f);
        return ExtractExecutableFromBytes(std::move(data), root_, error, cancel);
    }

private:
    std::string root_;
    std::unordered_map<std::string, std::string> index_;
};

class RawFileStreamWriter final : public JojoDiff::StreamWriter {
public:
    RawFileStreamWriter(FILE *file, std::string label) : file_(file), label_(std::move(label)) {}

    bool Write(const uint8_t *src, size_t bytes, std::string *error) override
    {
        if (!file_) {
            SetError(error, "write to closed file \"" + label_ + "\"");
            return false;
        }
        if (bytes == 0)
            return true;
        errno = 0;
        if (std::fwrite(src, 1, bytes, file_) != bytes) {
            const int err = errno;
            SetError(error, "write \"" + label_ + "\": " + std::generic_category().message(err));
            return false;
        }
        return true;
    }

    bool Flush(std::string *error) override
    {
        if (!file_)
            return true;
        errno = 0;
        if (std::fflush(file_) != 0) {
            const int err = errno;
            SetError(error, "flush \"" + label_ + "\": " + std::generic_category().message(err));
            return false;
        }
        return true;
    }

private:
    FILE *file_ = nullptr;
    std::string label_;
};

class HashingFileWriter final : public JojoDiff::StreamWriter {
public:
    HashingFileWriter(JojoDiff::StreamWriter *sink, bool hashSha256, uint64_t maxOutputBytes,
                      const std::atomic<bool> *cancelA, const std::atomic<bool> *cancelB)
        : sink_(sink),
          hashSha256_(hashSha256),
          maxOutputBytes_(maxOutputBytes),
          cancelA_(cancelA),
          cancelB_(cancelB)
    {
    }

    bool Write(const uint8_t *src, size_t bytes, std::string *error) override
    {
        if (IsCancelled(cancelA_, cancelB_)) {
            SetError(error, "operation cancelled");
            return false;
        }
        if (bytes == 0)
            return true;
        if (bytes > maxOutputBytes_ || static_cast<uint64_t>(written_) > maxOutputBytes_ - bytes) {
            SetError(error, "patched output exceeds maximum allowed size (" +
                                std::to_string(maxOutputBytes_) + " bytes)");
            return false;
        }
        if (!sink_->Write(src, bytes, error))
            return false;
        md5_.Update(src, bytes);
        if (hashSha256_)
            sha256_.Update(src, bytes);
        written_ += static_cast<int64_t>(bytes);
        return true;
    }

    bool Flush(std::string *error) override { return sink_->Flush(error); }

    std::string FinalMd5Hex() { return md5_.FinalHex(); }
    std::string FinalSha256Hex() { return hashSha256_ ? sha256_.FinalHex() : std::string(); }
    int64_t BytesWritten() const { return written_; }

private:
    JojoDiff::StreamWriter *sink_ = nullptr;
    bool hashSha256_ = false;
    uint64_t maxOutputBytes_ = MAX_PATCH_OUTPUT_CAP;
    const std::atomic<bool> *cancelA_ = nullptr;
    const std::atomic<bool> *cancelB_ = nullptr;
    Md5Hasher md5_;
    Sha256Hasher sha256_;
    int64_t written_ = 0;
};

bool VerifyFileSha256(const std::string &filePath, const std::string &expectedHex, std::string *error,
                      const std::atomic<bool> *cancel = nullptr)
{
    std::string gotMd5;
    std::string gotSha;
    if (!HashFile(filePath, true, &gotMd5, &gotSha, error, cancel))
        return false;
    if (!EqualsIgnoreCase(gotSha, expectedHex)) {
        SetError(error, "patches: SHA-256 mismatch for \"" + filePath + "\": got " + gotSha +
                            ", want " + AsciiLower(expectedHex));
        return false;
    }
    return true;
}

void RemoveQuietly(const fs::path &path)
{
    std::error_code ec;
    fs::remove(path, ec);
}

fs::path StripTrailingSeparators(const fs::path &path)
{
    const fs::path::string_type &native = path.native();
    const size_t minLen = path.root_path().native().size();
    size_t end = native.size();
    while (end > minLen && (native[end - 1] == static_cast<fs::path::value_type>('/') ||
                            native[end - 1] == static_cast<fs::path::value_type>('\\'))) {
        --end;
    }
    if (end == native.size())
        return path;
    return fs::path(native.substr(0, end));
}

bool IsSymlinkOrReparsePoint(const fs::path &path)
{
    const fs::path clean = StripTrailingSeparators(path);
    std::error_code ec;
    fs::file_status st = fs::symlink_status(clean, ec);
    if (!ec && fs::is_symlink(st))
        return true;
#ifdef _WIN32
    const DWORD attrs = GetFileAttributesW(clean.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
        return true;
#endif
    return false;
}

bool RefuseSymlinkOrDirectoryTarget(const fs::path &dstPath, std::string *error)
{
    const fs::path clean = StripTrailingSeparators(dstPath);
    if (IsSymlinkOrReparsePoint(clean)) {
        SetError(error, "refusing to overwrite symlink in output directory \"" + SafePathString(clean) + "\"");
        return false;
    }
    std::error_code ec;
    fs::file_status st = fs::symlink_status(clean, ec);
    if (ec && st.type() == fs::file_type::not_found)
        return true;
    if (ec) {
        SetError(error, "inspect output target \"" + SafePathString(clean) + "\": " + ec.message());
        return false;
    }
    if (fs::is_symlink(st)) {
        SetError(error, "refusing to overwrite symlink in output directory \"" + SafePathString(clean) + "\"");
        return false;
    }
    if (fs::is_directory(st)) {
        SetError(error, "output target \"" + SafePathString(clean) + "\" is an existing directory");
        return false;
    }
    return true;
}

bool EnsureSafeOutputDirectory(const fs::path &outRoot, const fs::path &targetDir, std::string *error)
{
    const fs::path normRoot = StripTrailingSeparators(outRoot.lexically_normal());
    const fs::path normTarget = StripTrailingSeparators(targetDir.lexically_normal());

    if (IsSymlinkOrReparsePoint(normRoot)) {
        SetError(error, "refusing to write through symlink output directory \"" + SafePathString(normRoot) + "\"");
        return false;
    }
    std::error_code rootEc;
    fs::file_status rootSt = fs::symlink_status(normRoot, rootEc);
    if (rootEc && rootSt.type() != fs::file_type::not_found) {
        SetError(error, "inspect output directory \"" + SafePathString(normRoot) + "\": " + rootEc.message());
        return false;
    }
    if (!rootEc && fs::is_symlink(rootSt)) {
        SetError(error, "refusing to write through symlink output directory \"" + SafePathString(normRoot) + "\"");
        return false;
    }
    if (!rootEc && fs::exists(rootSt) && !fs::is_directory(rootSt)) {
        SetError(error, "output path \"" + SafePathString(normRoot) + "\" is not a directory");
        return false;
    }
    if (rootSt.type() == fs::file_type::not_found) {
        std::error_code mkEc;
        fs::create_directories(normRoot, mkEc);
        if (mkEc) {
            SetError(error, "create output directory \"" + SafePathString(normRoot) + "\": " + mkEc.message());
            return false;
        }
        rootSt = fs::symlink_status(normRoot, rootEc);
        if (rootEc || IsSymlinkOrReparsePoint(normRoot) || !fs::is_directory(rootSt)) {
            SetError(error, "output directory \"" + SafePathString(normRoot) + "\" is not a safe directory");
            return false;
        }
    }

    fs::path rel = normTarget.lexically_relative(normRoot);
    if (rel.empty() || rel == ".")
        return true;

    fs::path cur = normRoot;
    for (const fs::path &part : rel) {
        if (part.empty() || part == ".")
            continue;
        if (part == "..") {
            SetError(error, "output path escapes output directory: \"" + SafePathString(normTarget) + "\"");
            return false;
        }
        cur /= part;
        if (IsSymlinkOrReparsePoint(cur)) {
            SetError(error, "refusing to follow symlink subdirectory \"" + SafePathString(cur) + "\"");
            return false;
        }
        std::error_code stEc;
        fs::file_status st = fs::symlink_status(cur, stEc);
        if (stEc && st.type() != fs::file_type::not_found) {
            SetError(error, "inspect output subdirectory \"" + SafePathString(cur) + "\": " + stEc.message());
            return false;
        }
        if (st.type() != fs::file_type::not_found) {
            if (fs::is_symlink(st)) {
                SetError(error, "refusing to follow symlink subdirectory \"" + SafePathString(cur) + "\"");
                return false;
            }
            if (!fs::is_directory(st)) {
                SetError(error, "output path component \"" + SafePathString(cur) + "\" is not a directory");
                return false;
            }
            continue;
        }
        std::error_code mkEc;
        fs::create_directory(cur, mkEc);
        if (mkEc) {
            SetError(error, "create output subdirectory \"" + SafePathString(cur) + "\": " + mkEc.message());
            return false;
        }
        st = fs::symlink_status(cur, stEc);
        if (stEc || IsSymlinkOrReparsePoint(cur) || !fs::is_directory(st)) {
            SetError(error, "refusing to follow symlink subdirectory \"" + SafePathString(cur) + "\"");
            return false;
        }
    }
    return true;
}

bool OpenExclusiveTempFile(const fs::path &dstPath, fs::path *tmpPathOut, FILE **fileOut, std::string *error)
{
    *fileOut = nullptr;
    tmpPathOut->clear();
    if (!RefuseSymlinkOrDirectoryTarget(dstPath, error))
        return false;

    const fs::path baseTmp = dstPath.native() + fs::path(".tmp").native();
#ifdef _WIN32
    const unsigned long pid = static_cast<unsigned long>(GetCurrentProcessId());
#else
    const unsigned long pid = static_cast<unsigned long>(::getpid());
#endif
    for (unsigned attempt = 0; attempt < 64u; ++attempt) {
        fs::path tmpPath = baseTmp;
        if (attempt > 0)
            tmpPath += "." + std::to_string(pid) + "." + std::to_string(attempt);

        if (IsSymlinkOrReparsePoint(tmpPath)) {
            SetError(error, "refusing to write through symlink temporary path \"" + SafePathString(tmpPath) + "\"");
            return false;
        }

        std::string tmpUtf8;
        if (!PathToStringNoThrow(tmpPath, &tmpUtf8)) {
            SetError(error, "unrepresentable temporary output path");
            return false;
        }

#ifdef _WIN32
        std::wstring tmpWide;
        if (!PathUtil::Utf8ToWide(tmpUtf8, &tmpWide)) {
            SetError(error, "invalid UTF-8 temporary output path \"" + tmpUtf8 + "\"");
            return false;
        }
        const DWORD existingAttrs = GetFileAttributesW(tmpWide.c_str());
        if (existingAttrs != INVALID_FILE_ATTRIBUTES && (existingAttrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
            SetError(error, "refusing to write through reparse point \"" + tmpUtf8 + "\"");
            return false;
        }
        HANDLE h = CreateFileW(tmpWide.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                               FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            const DWORD lastErr = GetLastError();
            if (lastErr == ERROR_FILE_EXISTS || lastErr == ERROR_ALREADY_EXISTS) {
                if (IsSymlinkOrReparsePoint(tmpPath)) {
                    SetError(error, "refusing to write through reparse point \"" + tmpUtf8 + "\"");
                    return false;
                }
                continue;
            }
            SetError(error, "create temporary output \"" + tmpUtf8 + "\": Windows error " +
                                std::to_string(static_cast<unsigned long>(lastErr)));
            return false;
        }
        const int fd = _open_osfhandle(reinterpret_cast<intptr_t>(h), _O_BINARY | _O_WRONLY);
        if (fd < 0) {
            CloseHandle(h);
            DeleteFileW(tmpWide.c_str());
            SetError(error, "attach descriptor for temporary output \"" + tmpUtf8 + "\"");
            return false;
        }
        FILE *f = _fdopen(fd, "wb");
        if (!f) {
            _close(fd);
            DeleteFileW(tmpWide.c_str());
            SetError(error, "attach FILE stream for temporary output \"" + tmpUtf8 + "\"");
            return false;
        }
#else
        int flags = O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW;
#ifdef O_CLOEXEC
        flags |= O_CLOEXEC;
#endif
        errno = 0;
        const int fd = ::open(tmpUtf8.c_str(), flags, 0644);
        if (fd < 0) {
            const int err = errno;
            if (err == EEXIST) {
                if (IsSymlinkOrReparsePoint(tmpPath)) {
                    SetError(error, "refusing to write through symlink temporary path \"" + tmpUtf8 + "\"");
                    return false;
                }
                continue;
            }
            SetError(error, "create temporary output \"" + tmpUtf8 + "\": " +
                                std::generic_category().message(err));
            return false;
        }
        errno = 0;
        FILE *f = ::fdopen(fd, "wb");
        if (!f) {
            const int err = errno;
            ::close(fd);
            RemoveQuietly(tmpPath);
            SetError(error, "attach FILE stream for temporary output \"" + tmpUtf8 + "\": " +
                                std::generic_category().message(err));
            return false;
        }
#endif
        *tmpPathOut = std::move(tmpPath);
        *fileOut = f;
        return true;
    }

    SetError(error, "unable to allocate exclusive temporary output for \"" + SafePathString(dstPath) + "\"");
    return false;
}

bool CommitTempFile(const fs::path &tmpPath, const fs::path &dstPath, std::string *error)
{
    if (!RefuseSymlinkOrDirectoryTarget(dstPath, error)) {
        RemoveQuietly(tmpPath);
        return false;
    }
    std::string tmpUtf8;
    std::string dstUtf8;
    if (!PathToStringNoThrow(tmpPath, &tmpUtf8) || !PathToStringNoThrow(dstPath, &dstUtf8)) {
        RemoveQuietly(tmpPath);
        SetError(error, "unrepresentable output path during commit");
        return false;
    }
#ifdef _WIN32
    std::wstring tmpWide;
    std::wstring dstWide;
    if (!PathUtil::Utf8ToWide(tmpUtf8, &tmpWide) || !PathUtil::Utf8ToWide(dstUtf8, &dstWide)) {
        RemoveQuietly(tmpPath);
        SetError(error, "invalid UTF-8 path during commit");
        return false;
    }
    DWORD lastErr = ERROR_SUCCESS;
    for (unsigned attempt = 0; attempt < 5u; ++attempt) {
        const DWORD dstAttrs = GetFileAttributesW(dstWide.c_str());
        if (dstAttrs != INVALID_FILE_ATTRIBUTES && (dstAttrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
            RemoveQuietly(tmpPath);
            SetError(error, "refusing to overwrite reparse point \"" + dstUtf8 + "\"");
            return false;
        }
        if (MoveFileExW(tmpWide.c_str(), dstWide.c_str(),
                        MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            return true;
        }
        lastErr = GetLastError();
        if (lastErr != ERROR_SHARING_VIOLATION && lastErr != ERROR_ACCESS_DENIED)
            break;
        Sleep(20u * (attempt + 1u));
    }
    RemoveQuietly(tmpPath);
    SetError(error, "commit output \"" + dstUtf8 + "\": Windows error " +
                        std::to_string(static_cast<unsigned long>(lastErr)));
    return false;
#else
    errno = 0;
    if (::rename(tmpUtf8.c_str(), dstUtf8.c_str()) != 0) {
        const int err = errno;
        RemoveQuietly(tmpPath);
        SetError(error, "commit output \"" + dstUtf8 + "\": " + std::generic_category().message(err));
        return false;
    }
    return true;
#endif
}

bool ApplyPatchFile(const fs::path &srcPath, const fs::path &dstPath, uint64_t srcSize, const PatchFile &pf,
                    const PatchProvider *provider, std::mutex *openMu, const std::atomic<bool> *cancelA,
                    const std::atomic<bool> *cancelB, int64_t *bytesWritten, std::string *error)
{
    std::string srcUtf8;
    if (!PathToStringNoThrow(srcPath, &srcUtf8)) {
        SetError(error, "unrepresentable source path for " + pf.path);
        return false;
    }
    JojoDiff::FileRandomReader srcReader;
    if (!srcReader.Open(srcUtf8, error))
        return false;

    std::unique_ptr<JojoDiff::SequentialReader> patchReader;
    {
        std::lock_guard<std::mutex> lock(*openMu);
        patchReader = provider->OpenPatch(pf.path, error);
    }
    if (!patchReader) {
        if (error)
            *error = "open patch for " + pf.path + ": " + *error;
        return false;
    }

    fs::path tmpPath;
    FILE *tmpFile = nullptr;
    if (!OpenExclusiveTempFile(dstPath, &tmpPath, &tmpFile, error))
        return false;

    const uint64_t paddedSrc =
        srcSize > MAX_PATCH_OUTPUT_CAP ? MAX_PATCH_OUTPUT_CAP : srcSize + (256ULL * 1024u * 1024u);
    const uint64_t maxOutBytes = std::min(MAX_PATCH_OUTPUT_CAP, std::max(MIN_PATCH_OUTPUT_CAP, paddedSrc));

    RawFileStreamWriter rawSink(tmpFile, SafePathString(tmpPath));
    HashingFileWriter writer(&rawSink, !pf.sha256.empty(), maxOutBytes, cancelA, cancelB);
    std::string applyErr;
    bool applyOk = JojoDiff::Apply(&srcReader, patchReader.get(), &writer, &applyErr);
    errno = 0;
    const int closeRc = std::fclose(tmpFile);
    const int closeErr = (closeRc != 0) ? errno : 0;

    if (!applyOk) {
        RemoveQuietly(tmpPath);
        SetError(error, "apply patch to " + pf.path + ": " + applyErr);
        return false;
    }
    if (closeRc != 0) {
        RemoveQuietly(tmpPath);
        SetError(error, "close patched " + pf.path + ": " + std::generic_category().message(closeErr));
        return false;
    }

    std::string gotMd5 = writer.FinalMd5Hex();
    std::string gotSha = writer.FinalSha256Hex();
    if (!pf.MatchesPatched(gotMd5, gotSha)) {
        RemoveQuietly(tmpPath);
        if (!EqualsIgnoreCase(gotMd5, pf.md5)) {
            SetError(error, "patch verification failed for " + pf.path + ": MD5 mismatch (got " + gotMd5 +
                                ", want " + pf.md5 + ")");
        } else {
            SetError(error, "patch verification failed for " + pf.path + ": SHA-256 mismatch (got " + gotSha +
                                ", want " + pf.sha256 + ")");
        }
        return false;
    }

    if (!CommitTempFile(tmpPath, dstPath, error))
        return false;

    *bytesWritten = writer.BytesWritten();
    return true;
}

bool ExtractExecutableToOutput(const fs::path &outputDir, Edition edition, const std::string &wantMd5,
                               const PatchProvider *provider, std::mutex *openMu,
                               const std::atomic<bool> *cancelA, const std::atomic<bool> *cancelB,
                               std::vector<uint8_t> *buf, int64_t *bytesWritten,
                               std::vector<std::string> *namesOut, std::string *error)
{
    if (IsCancelled(cancelA, cancelB)) {
        SetError(error, "operation cancelled");
        return false;
    }
    std::unique_ptr<JojoDiff::SequentialReader> exeReader;
    {
        std::lock_guard<std::mutex> lock(*openMu);
        exeReader = provider->OpenExecutable(error, cancelA, cancelB);
    }
    if (!exeReader) {
        if (error && !IsCancelled(cancelA, cancelB))
            *error = "open PC 1.0 executable from patches: " + *error;
        return false;
    }

    std::vector<std::string> names = {"gta_sa.exe"};
    if (edition == EditionSteam)
        names.push_back("gta-sa.exe");

    std::vector<fs::path> dstPaths;
    std::vector<fs::path> tmpPaths;
    std::vector<FILE *> files;
    auto cleanup = [&]() {
        for (FILE *&f : files) {
            if (f) {
                std::fclose(f);
                f = nullptr;
            }
        }
        for (const auto &p : tmpPaths)
            RemoveQuietly(p);
    };

    for (const std::string &name : names) {
        fs::path full = outputDir / PathUtil::PathFromUtf8(name);
        fs::path tmpPath;
        FILE *f = nullptr;
        if (!OpenExclusiveTempFile(full, &tmpPath, &f, error)) {
            cleanup();
            return false;
        }
        dstPaths.push_back(std::move(full));
        tmpPaths.push_back(std::move(tmpPath));
        files.push_back(f);
    }

    Md5Hasher md5;
    int64_t singleSize = 0;
    for (;;) {
        if (IsCancelled(cancelA, cancelB)) {
            cleanup();
            SetError(error, "operation cancelled");
            return false;
        }
        size_t got = 0;
        if (!exeReader->Read(buf->data(), buf->size(), &got, error)) {
            cleanup();
            return false;
        }
        if (got == 0)
            break;
        if (got > MAX_EXE_ARCHIVE_BYTES || static_cast<uint64_t>(singleSize) > MAX_EXE_ARCHIVE_BYTES - got) {
            cleanup();
            SetError(error, "PC 1.0 executable exceeds maximum allowed size");
            return false;
        }
        for (size_t i = 0; i < files.size(); i++) {
            errno = 0;
            if (std::fwrite(buf->data(), 1, got, files[i]) != got) {
                const int err = errno;
                cleanup();
                SetError(error, "write \"" + SafePathString(tmpPaths[i]) + "\": " +
                                    std::generic_category().message(err));
                return false;
            }
        }
        md5.Update(buf->data(), got);
        singleSize += static_cast<int64_t>(got);
    }

    for (size_t i = 0; i < files.size(); i++) {
        errno = 0;
        const int rc = std::fclose(files[i]);
        const int err = (rc != 0) ? errno : 0;
        files[i] = nullptr;
        if (rc != 0) {
            cleanup();
            SetError(error, "close \"" + SafePathString(tmpPaths[i]) + "\": " +
                                std::generic_category().message(err));
            return false;
        }
    }

    std::string gotMd5 = md5.FinalHex();
    if (!EqualsIgnoreCase(gotMd5, wantMd5)) {
        cleanup();
        SetError(error, "PC 1.0 executable verification failed: MD5 mismatch (got " + gotMd5 +
                            ", want " + wantMd5 + ")");
        return false;
    }

    for (size_t i = 0; i < tmpPaths.size(); i++) {
        std::error_code permEc;
        fs::permissions(tmpPaths[i],
                        fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec |
                            fs::perms::others_read | fs::perms::others_exec,
                        fs::perm_options::replace, permEc);
        if (!CommitTempFile(tmpPaths[i], dstPaths[i], error)) {
            for (size_t j = i + 1; j < tmpPaths.size(); j++)
                RemoveQuietly(tmpPaths[j]);
            return false;
        }
    }

    *bytesWritten = singleSize * static_cast<int64_t>(names.size());
    *namesOut = std::move(names);
    return true;
}

bool CopyFileWithVerify(const fs::path &srcPath, const fs::path &dstPath, fs::perms mode,
                        const PatchFile *verifyPf, const std::atomic<bool> *cancelA,
                        const std::atomic<bool> *cancelB, std::vector<uint8_t> *buf,
                        int64_t *bytesWritten, std::string *error)
{
    std::string srcUtf8;
    if (!PathToStringNoThrow(srcPath, &srcUtf8)) {
        SetError(error, "unrepresentable source file path");
        return false;
    }
    FILE *src = PathUtil::OpenFileUtf8(srcUtf8, "rb");
    if (!src) {
        const int err = errno;
        SetError(error, "open \"" + srcUtf8 + "\": " + std::generic_category().message(err));
        return false;
    }

    fs::path tmpPath;
    FILE *dst = nullptr;
    if (!OpenExclusiveTempFile(dstPath, &tmpPath, &dst, error)) {
        std::fclose(src);
        return false;
    }

    Md5Hasher md5;
    Sha256Hasher sha256;
    const bool doVerify = (verifyPf != nullptr);
    const bool doSha = doVerify && !verifyPf->sha256.empty();

    int64_t total = 0;
    bool copyOk = true;
    for (;;) {
        if (IsCancelled(cancelA, cancelB)) {
            SetError(error, "operation cancelled");
            copyOk = false;
            break;
        }
        errno = 0;
        size_t got = std::fread(buf->data(), 1, buf->size(), src);
        if (got > 0) {
            errno = 0;
            if (std::fwrite(buf->data(), 1, got, dst) != got) {
                const int err = errno;
                SetError(error, "write \"" + SafePathString(tmpPath) + "\": " +
                                    std::generic_category().message(err));
                copyOk = false;
                break;
            }
            if (doVerify) {
                md5.Update(buf->data(), got);
                if (doSha)
                    sha256.Update(buf->data(), got);
            }
            total += static_cast<int64_t>(got);
        }
        if (got < buf->size()) {
            if (std::ferror(src)) {
                const int err = errno;
                SetError(error, "read \"" + srcUtf8 + "\": " + std::generic_category().message(err));
                copyOk = false;
            }
            break;
        }
    }

    std::fclose(src);
    errno = 0;
    int closeRc = std::fclose(dst);
    const int closeErr = (closeRc != 0) ? errno : 0;
    if (!copyOk) {
        RemoveQuietly(tmpPath);
        return false;
    }
    if (closeRc != 0) {
        RemoveQuietly(tmpPath);
        SetError(error, "close \"" + SafePathString(tmpPath) + "\": " +
                            std::generic_category().message(closeErr));
        return false;
    }

    if (doVerify) {
        std::string gotMd5 = md5.FinalHex();
        std::string gotSha = doSha ? sha256.FinalHex() : std::string();
        if (!verifyPf->MatchesVerify(gotMd5, gotSha)) {
            RemoveQuietly(tmpPath);
            if (!verifyPf->MatchesAnyMD5(gotMd5)) {
                SetError(error, "PC 1.0 verification failed for " + verifyPf->path + ": MD5 mismatch (got " +
                                    gotMd5 + ", want " + verifyPf->md5 + ")");
            } else {
                SetError(error, "PC 1.0 verification failed for " + verifyPf->path +
                                    ": SHA-256 mismatch (got " + gotSha + ", want " + verifyPf->sha256 + ")");
            }
            return false;
        }
    }

    std::error_code permEc;
    fs::permissions(tmpPath, mode, fs::perm_options::replace, permEc);

    if (!CommitTempFile(tmpPath, dstPath, error))
        return false;

    *bytesWritten = total;
    return true;
}

}  // namespace

// --- MD5 ---

Md5Hasher::Md5Hasher()
{
    Reset();
}

void Md5Hasher::Reset()
{
    state_[0] = 0x67452301u;
    state_[1] = 0xefcdab89u;
    state_[2] = 0x98badcfeu;
    state_[3] = 0x10325476u;
    std::memset(buffer_, 0, sizeof(buffer_));
    buffered_ = 0;
    totalBytes_ = 0;
}

void Md5Hasher::Transform(const uint8_t block[64])
{
    static const unsigned S[64] = {
        7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
        5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20,
        4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
        6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21,
    };
    static const uint32_t K[64] = {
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
    for (int i = 0; i < 16; i++) {
        m[i] = static_cast<uint32_t>(block[i * 4]) |
               (static_cast<uint32_t>(block[i * 4 + 1]) << 8) |
               (static_cast<uint32_t>(block[i * 4 + 2]) << 16) |
               (static_cast<uint32_t>(block[i * 4 + 3]) << 24);
    }

    uint32_t a = state_[0];
    uint32_t b = state_[1];
    uint32_t c = state_[2];
    uint32_t d = state_[3];

    for (unsigned i = 0; i < 64u; i++) {
        uint32_t f = 0;
        uint32_t g = 0;
        if (i < 16u) {
            f = (b & c) | ((~b) & d);
            g = i;
        } else if (i < 32u) {
            f = (d & b) | ((~d) & c);
            g = (5u * i + 1u) & 15u;
        } else if (i < 48u) {
            f = b ^ c ^ d;
            g = (3u * i + 5u) & 15u;
        } else {
            f = c ^ (b | (~d));
            g = (7u * i) & 15u;
        }
        uint32_t temp = d;
        d = c;
        c = b;
        uint32_t sum = a + f + K[i] + m[g];
        b = b + ((sum << S[i]) | (sum >> (32u - S[i])));
        a = temp;
    }

    state_[0] += a;
    state_[1] += b;
    state_[2] += c;
    state_[3] += d;
}

void Md5Hasher::Update(const uint8_t *data, size_t bytes)
{
    totalBytes_ += bytes;
    while (bytes > 0) {
        if (buffered_ == 0 && bytes >= 64u) {
            Transform(data);
            data += 64u;
            bytes -= 64u;
            continue;
        }
        size_t take = std::min<size_t>(64u - buffered_, bytes);
        std::memcpy(buffer_ + buffered_, data, take);
        buffered_ += take;
        data += take;
        bytes -= take;
        if (buffered_ == 64u) {
            Transform(buffer_);
            buffered_ = 0;
        }
    }
}

void Md5Hasher::Final(uint8_t digest[16])
{
    uint64_t bits = totalBytes_ * 8u;
    buffer_[buffered_++] = 0x80u;
    if (buffered_ > 56u) {
        std::memset(buffer_ + buffered_, 0, 64u - buffered_);
        Transform(buffer_);
        buffered_ = 0;
    }
    std::memset(buffer_ + buffered_, 0, 56u - buffered_);
    for (int i = 0; i < 8; i++)
        buffer_[56 + i] = static_cast<uint8_t>(bits >> (8 * i));
    Transform(buffer_);
    for (int i = 0; i < 4; i++) {
        digest[i * 4] = static_cast<uint8_t>(state_[i]);
        digest[i * 4 + 1] = static_cast<uint8_t>(state_[i] >> 8);
        digest[i * 4 + 2] = static_cast<uint8_t>(state_[i] >> 16);
        digest[i * 4 + 3] = static_cast<uint8_t>(state_[i] >> 24);
    }
}

std::string Md5Hasher::FinalHex()
{
    uint8_t digest[16];
    Final(digest);
    return BytesToHex(digest, sizeof(digest));
}

// --- SHA-256 ---

Sha256Hasher::Sha256Hasher()
{
    Reset();
}

void Sha256Hasher::Reset()
{
    state_[0] = 0x6a09e667u;
    state_[1] = 0xbb67ae85u;
    state_[2] = 0x3c6ef372u;
    state_[3] = 0xa54ff53au;
    state_[4] = 0x510e527fu;
    state_[5] = 0x9b05688cu;
    state_[6] = 0x1f83d9abu;
    state_[7] = 0x5be0cd19u;
    std::memset(buffer_, 0, sizeof(buffer_));
    buffered_ = 0;
    totalBytes_ = 0;
}

void Sha256Hasher::Transform(const uint8_t block[64])
{
    static const uint32_t K[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
    };
    auto ror = [](uint32_t v, unsigned bits) -> uint32_t { return (v >> bits) | (v << (32u - bits)); };

    uint32_t w[64];
    for (int i = 0; i < 16; i++) {
        w[i] = (static_cast<uint32_t>(block[i * 4]) << 24) |
               (static_cast<uint32_t>(block[i * 4 + 1]) << 16) |
               (static_cast<uint32_t>(block[i * 4 + 2]) << 8) |
               static_cast<uint32_t>(block[i * 4 + 3]);
    }
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ror(w[i - 15], 7u) ^ ror(w[i - 15], 18u) ^ (w[i - 15] >> 3);
        uint32_t s1 = ror(w[i - 2], 17u) ^ ror(w[i - 2], 19u) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    uint32_t a = state_[0];
    uint32_t b = state_[1];
    uint32_t c = state_[2];
    uint32_t d = state_[3];
    uint32_t e = state_[4];
    uint32_t f = state_[5];
    uint32_t g = state_[6];
    uint32_t h = state_[7];

    for (int i = 0; i < 64; i++) {
        uint32_t s1 = ror(e, 6u) ^ ror(e, 11u) ^ ror(e, 25u);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t temp1 = h + s1 + ch + K[i] + w[i];
        uint32_t s0 = ror(a, 2u) ^ ror(a, 13u) ^ ror(a, 22u);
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

    state_[0] += a;
    state_[1] += b;
    state_[2] += c;
    state_[3] += d;
    state_[4] += e;
    state_[5] += f;
    state_[6] += g;
    state_[7] += h;
}

void Sha256Hasher::Update(const uint8_t *data, size_t bytes)
{
    totalBytes_ += bytes;
    while (bytes > 0) {
        if (buffered_ == 0 && bytes >= 64u) {
            Transform(data);
            data += 64u;
            bytes -= 64u;
            continue;
        }
        size_t take = std::min<size_t>(64u - buffered_, bytes);
        std::memcpy(buffer_ + buffered_, data, take);
        buffered_ += take;
        data += take;
        bytes -= take;
        if (buffered_ == 64u) {
            Transform(buffer_);
            buffered_ = 0;
        }
    }
}

void Sha256Hasher::Final(uint8_t digest[32])
{
    uint64_t bits = totalBytes_ * 8u;
    buffer_[buffered_++] = 0x80u;
    if (buffered_ > 56u) {
        std::memset(buffer_ + buffered_, 0, 64u - buffered_);
        Transform(buffer_);
        buffered_ = 0;
    }
    std::memset(buffer_ + buffered_, 0, 56u - buffered_);
    for (int i = 0; i < 8; i++)
        buffer_[56 + i] = static_cast<uint8_t>(bits >> (56 - 8 * i));
    Transform(buffer_);
    for (int i = 0; i < 8; i++) {
        digest[i * 4] = static_cast<uint8_t>(state_[i] >> 24);
        digest[i * 4 + 1] = static_cast<uint8_t>(state_[i] >> 16);
        digest[i * 4 + 2] = static_cast<uint8_t>(state_[i] >> 8);
        digest[i * 4 + 3] = static_cast<uint8_t>(state_[i]);
    }
}

std::string Sha256Hasher::FinalHex()
{
    uint8_t digest[32];
    Final(digest);
    return BytesToHex(digest, sizeof(digest));
}

std::string Md5Hex(const uint8_t *data, size_t bytes)
{
    Md5Hasher h;
    if (bytes > 0)
        h.Update(data, bytes);
    return h.FinalHex();
}

std::string Md5Hex(const std::string &data)
{
    return Md5Hex(reinterpret_cast<const uint8_t *>(data.data()), data.size());
}

std::string Sha256Hex(const uint8_t *data, size_t bytes)
{
    Sha256Hasher h;
    if (bytes > 0)
        h.Update(data, bytes);
    return h.FinalHex();
}

std::string Sha256Hex(const std::string &data)
{
    return Sha256Hex(reinterpret_cast<const uint8_t *>(data.data()), data.size());
}

bool HashFile(const std::string &path, bool computeSha256, std::string *md5Out, std::string *sha256Out,
              std::string *error, const std::atomic<bool> *cancel)
{
    return HashFileInternal(path, computeSha256, md5Out, sha256Out, error, cancel, nullptr);
}

// --- Manifest and Editions ---

const char *EditionName(Edition edition)
{
    switch (edition) {
    case Edition10:
        return "PC 1.0";
    case EditionSteam:
        return "Steam Global";
    case EditionRGL:
        return "Rockstar Games Launcher";
    case Edition20:
        return "Retail 2.0";
    case Edition101:
        return "Retail 1.01";
    case EditionDataOnly:
        return "RGL/Steam (data-only)";
    default:
        return "Unknown";
    }
}

bool EditionNeedsPatchFile(Edition edition, const PatchFile &pf)
{
    switch (edition) {
    case EditionSteam:
    case EditionRGL:
    case EditionDataOnly:
        return true;
    case Edition20:
        return pf.v2Patch;
    default:
        return false;
    }
}

bool EditionNeedsExecutable(Edition edition, bool for3DS)
{
    if (for3DS)
        return false;
    switch (edition) {
    case EditionSteam:
    case EditionRGL:
    case Edition20:
    case Edition101:
    case EditionDataOnly:
        return true;
    default:
        return false;
    }
}

bool EditionNeedsProvider(Edition edition, bool for3DS)
{
    switch (edition) {
    case EditionSteam:
    case EditionRGL:
    case Edition20:
    case EditionDataOnly:
        return true;
    case Edition101:
        return !for3DS;
    default:
        return false;
    }
}

bool PatchFile::MatchesPatched(const std::string &md5Hex, const std::string &sha256Hex) const
{
    if (!EqualsIgnoreCase(md5Hex, md5))
        return false;
    if (!sha256.empty() && !EqualsIgnoreCase(sha256Hex, sha256))
        return false;
    return true;
}

bool PatchFile::MatchesAnyMD5(const std::string &md5Hex) const
{
    if (EqualsIgnoreCase(md5Hex, md5))
        return true;
    for (const std::string &alt : altMd5s) {
        if (EqualsIgnoreCase(md5Hex, alt))
            return true;
    }
    return false;
}

bool PatchFile::MatchesVerify(const std::string &md5Hex, const std::string &sha256Hex) const
{
    if (!MatchesAnyMD5(md5Hex))
        return false;
    if (!sha256.empty() && !EqualsIgnoreCase(sha256Hex, sha256))
        return false;
    return true;
}

bool Manifest::IsValid10ExeMD5(const std::string &md5Hex) const
{
    auto it = exeEditions.find(AsciiLower(md5Hex));
    return it != exeEditions.end() && it->second == Edition10;
}

const PatchFile *Manifest::MainSCM() const
{
    std::string target = mainScmPath.empty() ? "data/script/main.scm" : mainScmPath;
    for (const PatchFile &pf : patchFiles) {
        if (EqualsIgnoreCase(pf.path, target))
            return &pf;
    }
    return nullptr;
}

Manifest DefaultManifest()
{
    Manifest m;
    m.targetExeMd5 = TARGET_EXE_MD5;
    m.mainScmPath = "data/script/main.scm";
    m.exeEditions = {
        {"170b3a9108687b26da2d8901c6948a18", Edition10},
        {"e7697a085336f974a4a6102a51223960", Edition10},
        {"91a9f6611addfb46682b56f9e247db84", Edition10},
        {"9369501599574d19ac93de41547c4ec1", Edition10},
        {"5bfd4dd83989a8264de4b8e771f237fd", EditionSteam},
        {"6687a315558935b3fc80cdbff04437a4", EditionRGL},
        {"bf25c28e9f6c13bd2d9e28f151899373", Edition20},
        {"4e99d762f44b1d5e7652dfa7e73d6b6f", Edition20},
        {"a2929a61e4d63dd3c15749b2b7ed74ae", Edition101},
        {"25405921d1c47747fd01fd0bfe0a05ae", Edition101},
    };
    m.patchFiles = {
        {
            "audio/CONFIG/TrakLkup.dat",
            "78c9a387cd645327f40db34cddb4f54e",
            {"528e75d663b8bae072a01351081a2145"},
            "",
            false,
        },
        {"audio/streams/BEATS", "e26d86c7805d090d8210086876d6c35c", {}, "", false},
        {"audio/streams/CH", "fe31259226e0b4a8a963c70840e1fe8f", {}, "", false},
        {"audio/streams/CR", "900148b8141ea4c1e782c3a48dbfbf3b", {}, "", false},
        {"audio/streams/CUTSCENE", "c25fcaa329b3d48f197ff4ed2a1d2a4d", {}, "", false},
        {"audio/streams/DS", "9b4c18e4f3e82f0fee41e30b2ea2246a", {}, "", false},
        {"audio/streams/MH", "909e7c4a7a29473e3885a96f987d7221", {}, "", false},
        {"audio/streams/MR", "a1ec1cbe16dbb9f73022c6f33658abe2", {}, "", false},
        {"audio/streams/RE", "49b83551c684e17164f2047dcba3e5aa", {}, "", false},
        {"audio/streams/RG", "7491dc5325854c7117af6e31900f38dd", {}, "", false},
        {"anim/anim.img", "3359ba8cb820299161199ee7ef3f1c02", {}, "", true},
        {
            "data/script/main.scm",
            "60ad23e272c3b0aa937053fe3006be93",
            {},
            "601def3baae766ce6a23e2f0b9b48f6b33c9a64e2fc32eb4f22ddea8b868b0fa",
            true,
        },
        {
            "data/script/script.img",
            "9598b82cf1e5ae7a8558057a01f6f2ce",
            {},
            "582b2ad47aafa9867238aff2d2b07cce5cc85496612157e759a4f25aa9e83187",
            true,
        },
        {"models/gta_int.img", "dbe7e372d55914c39eb1d565e8707c8c", {}, "", true},
        {"models/gta3.img", "9282e0df8d7eee3c4a49b44758dd694d", {}, "", true},
    };
    return m;
}

bool IsBackupFile(const std::string &name)
{
    static const char *const SUFFIXES[] = {".jpb", ".bak", ".orig", ".old", "~"};
    std::string base = PosixBaseName(name);
    for (const char *suffix : SUFFIXES) {
        if (HasSuffixIgnoreCase(base, suffix))
            return true;
    }
    return false;
}

bool IsRGLExtra(const std::string &relPath)
{
    std::string base = PosixBaseName(relPath);
    return EqualsIgnoreCase(base, "index.bin") || EqualsIgnoreCase(base, "MTLX.dll");
}

bool IsGameExecutable(const std::string &relPath)
{
    std::string clean = NormalizeRelPath(relPath);
    return EqualsIgnoreCase(clean, "gta_sa.exe") || EqualsIgnoreCase(clean, "gta-sa.exe");
}

static bool IsAllowed3DSDir(const std::string &top)
{
    return top == "anim" || top == "audio" || top == "data" || top == "models" || top == "text";
}

bool ShouldInclude(const std::string &relPath, bool for3DS)
{
    std::string clean = NormalizeRelPath(relPath);
    if (clean.empty() || clean == ".")
        return false;
    std::string base = PosixBaseName(clean);
    if (IsBackupFile(base) || IsRGLExtra(clean))
        return false;
    if (!for3DS)
        return true;

    if (HasSuffixIgnoreCase(base, ".exe") || HasSuffixIgnoreCase(base, ".dll"))
        return false;

    std::string lowerClean = AsciiLower(clean);
    size_t slash = lowerClean.find('/');
    if (slash == std::string::npos)
        return lowerClean == "stream.ini" || lowerClean == "gta3.ini";
    return IsAllowed3DSDir(lowerClean.substr(0, slash));
}

bool ShouldDescendDir(const std::string &relDir, bool for3DS)
{
    if (!for3DS)
        return true;
    std::string clean = NormalizeRelPath(relDir);
    if (clean.empty() || clean == ".")
        return true;
    std::string lowerClean = AsciiLower(clean);
    size_t slash = lowerClean.find('/');
    std::string top = slash == std::string::npos ? lowerClean : lowerClean.substr(0, slash);
    return IsAllowed3DSDir(top);
}

// --- Patch Providers ---

std::string DefaultCachePath(const std::string &cacheDir)
{
    std::string trimmed = TrimWhitespace(cacheDir);
    if (!trimmed.empty())
        return SafePathString(PathUtil::PathFromUtf8(trimmed) / DEFAULT_PATCHES_FILE);

    fs::path base;
#ifdef _WIN32
    const wchar_t *localAppData = _wgetenv(L"LOCALAPPDATA");
    if (localAppData && localAppData[0] != L'\0') {
        base = fs::path(localAppData);
    } else {
        const wchar_t *profile = _wgetenv(L"USERPROFILE");
        if (profile && profile[0] != L'\0')
            base = fs::path(profile) / L"AppData" / L"Local";
    }
#elif defined(__APPLE__)
    const char *home = std::getenv("HOME");
    if (home && home[0] != '\0')
        base = fs::path(home) / "Library" / "Caches";
#else
    const char *xdg = std::getenv("XDG_CACHE_HOME");
    if (xdg && xdg[0] != '\0') {
        base = fs::path(xdg);
    } else {
        const char *home = std::getenv("HOME");
        if (home && home[0] != '\0')
            base = fs::path(home) / ".cache";
    }
#endif
    if (base.empty())
        return "";
    std::string result;
    if (!PathToStringNoThrow(base / CACHE_APP_DIR_NAME / DEFAULT_PATCHES_FILE, &result))
        return "";
    return result;
}

std::unique_ptr<PatchProvider> OpenZipPatchProvider(const std::string &zipPath,
                                                    const std::string &expectedSha256, std::string *error,
                                                    const std::atomic<bool> *cancel)
{
    if (IsCancelled(cancel)) {
        SetError(error, "operation cancelled");
        return nullptr;
    }
    std::string sha = TrimWhitespace(expectedSha256);
    if (!sha.empty() && !VerifyFileSha256(zipPath, sha, error, cancel))
        return nullptr;

    if (IsCancelled(cancel)) {
        SetError(error, "operation cancelled");
        return nullptr;
    }
    ZipReader::Archive archive;
    if (!archive.OpenFile(zipPath, error)) {
        if (error)
            *error = "patches: open zip archive \"" + zipPath + "\": " + *error;
        return nullptr;
    }
    return std::make_unique<ZipPatchProvider>(std::move(archive), zipPath);
}

std::unique_ptr<PatchProvider> OpenMemoryZipPatchProvider(const uint8_t *data, size_t size,
                                                          std::string *error)
{
    ZipReader::Archive archive;
    if (!archive.OpenMemory(data, size, error)) {
        if (error)
            *error = "patches: open in-memory zip archive: " + *error;
        return nullptr;
    }
    return std::make_unique<ZipPatchProvider>(std::move(archive), "<memory>");
}

std::unique_ptr<PatchProvider> OpenDirPatchProvider(const std::string &baseDir, std::string *error,
                                                    const std::atomic<bool> *cancel)
{
    if (IsCancelled(cancel)) {
        SetError(error, "operation cancelled");
        return nullptr;
    }
    fs::path root = LocatePatchesRoot(PathUtil::PathFromUtf8(baseDir).lexically_normal());
    std::error_code stEc;
    if (!fs::is_directory(root, stEc) || stEc) {
        SetError(error, "patches: \"" + baseDir + "\" is not a readable directory");
        return nullptr;
    }

    std::unordered_map<std::string, std::string> index;
    std::error_code ec;
    fs::recursive_directory_iterator it(root, ec);
    fs::recursive_directory_iterator end;
    while (!ec && it != end) {
        if (IsCancelled(cancel)) {
            SetError(error, "operation cancelled");
            return nullptr;
        }
        const fs::path fullPath = it->path();
        std::error_code entryEc;
        bool isDir = it->is_directory(entryEc);
        if (!entryEc && !isDir) {
            fs::path rel = fs::relative(fullPath, root, entryEc);
            if (!entryEc) {
                std::string relStr;
                std::string fullStr;
                if (PathToGenericStringNoThrow(rel, &relStr) &&
                    PathToStringNoThrow(fullPath, &fullStr)) {
                    std::string key = NormalizeEntryName(relStr);
                    if (!key.empty())
                        index[key] = std::move(fullStr);
                }
            }
        }
        it.increment(ec);
    }
    if (ec) {
        SetError(error, "patches: index directory \"" + SafePathString(root) + "\": " + ec.message());
        return nullptr;
    }

    return std::make_unique<DirPatchProvider>(SafePathString(root), std::move(index));
}

std::unique_ptr<PatchProvider> OpenPatchProvider(const PatchSourceOptions &opts, std::string *error)
{
    if (IsCancelled(opts.cancel)) {
        SetError(error, "operation cancelled");
        return nullptr;
    }
    std::string localPath = TrimWhitespace(opts.path);
    if (!localPath.empty()) {
        std::error_code ec;
        fs::file_status st = fs::status(PathUtil::PathFromUtf8(localPath), ec);
        if (ec || !fs::exists(st)) {
            SetError(error, "patches: stat \"" + localPath + "\": " +
                                (ec ? ec.message() : std::string("path does not exist")));
            return nullptr;
        }
        if (fs::is_directory(st))
            return OpenDirPatchProvider(localPath, error, opts.cancel);
        return OpenZipPatchProvider(localPath, opts.expectedSha256, error, opts.cancel);
    }

    std::string cachePath = DefaultCachePath(opts.cacheDir);
    if (cachePath.empty()) {
        SetError(error, "patches: could not determine default cache directory for " +
                            std::string(DEFAULT_PATCHES_FILE));
        return nullptr;
    }

    std::error_code ec;
    fs::file_status st = fs::status(PathUtil::PathFromUtf8(cachePath), ec);
    if (ec || !fs::exists(st)) {
        SetError(error, "patches: " + std::string(DEFAULT_PATCHES_FILE) + " not found at \"" + cachePath +
                            "\"; place " + std::string(DEFAULT_PATCHES_FILE) + " there or pass an explicit path");
        return nullptr;
    }
    if (fs::is_directory(st)) {
        SetError(error, "patches: cache path \"" + cachePath + "\" is a directory, expected archive file");
        return nullptr;
    }

    std::string sha = TrimWhitespace(opts.expectedSha256);
    if (sha.empty() && opts.verifyDefaultSha256)
        sha = DEFAULT_PATCHES_SHA256;
    return OpenZipPatchProvider(cachePath, sha, error, opts.cancel);
}

// --- Validation and Edition Detection ---

bool ValidateDirs(const std::string &sourceDir, const std::string &outputDir, std::string *error)
{
    if (TrimWhitespace(sourceDir).empty()) {
        SetError(error, "source directory must not be empty");
        return false;
    }
    if (TrimWhitespace(outputDir).empty()) {
        SetError(error, "output directory must not be empty");
        return false;
    }

    std::error_code ec;
    fs::path absSrc = fs::absolute(PathUtil::PathFromUtf8(sourceDir), ec);
    if (ec) {
        SetError(error, "resolve source directory: " + ec.message());
        return false;
    }
    fs::file_status srcStatus = fs::status(absSrc, ec);
    if (ec || !fs::exists(srcStatus)) {
        SetError(error, "stat source directory \"" + sourceDir + "\": " +
                            (ec ? ec.message() : std::string("does not exist")));
        return false;
    }
    if (!fs::is_directory(srcStatus)) {
        SetError(error, "source path \"" + sourceDir + "\" is not a directory");
        return false;
    }

    fs::path absOut = StripTrailingSeparators(fs::absolute(PathUtil::PathFromUtf8(outputDir), ec));
    if (ec) {
        SetError(error, "resolve output directory: " + ec.message());
        return false;
    }
    if (IsSymlinkOrReparsePoint(absOut)) {
        SetError(error, "output directory \"" + outputDir + "\" must not be a symlink");
        return false;
    }
    std::error_code outEc;
    fs::file_status outStatus = fs::status(absOut, outEc);
    if (!outEc && fs::exists(outStatus)) {
        if (!fs::is_directory(outStatus)) {
            SetError(error, "output path \"" + outputDir + "\" already exists and is not a directory");
            return false;
        }
        std::error_code eqEc;
        if (fs::equivalent(absSrc, absOut, eqEc) && !eqEc) {
            SetError(error, "output directory \"" + outputDir + "\" must not be the same as source directory \"" +
                                sourceDir + "\"");
            return false;
        }
    }

    fs::path realSrc = fs::canonical(absSrc, ec);
    if (ec) {
        SetError(error, "resolve symlinks for source directory \"" + sourceDir + "\": " + ec.message());
        return false;
    }
    fs::path realOut;
    if (!ResolveExistingPrefix(absOut, &realOut, error))
        return false;

    fs::path rel = realOut.lexically_relative(realSrc);
    if (!rel.empty()) {
        fs::path first = *rel.begin();
        if (rel == "." || first != "..") {
            SetError(error, "output directory \"" + outputDir +
                                "\" must not be the same as or inside source directory \"" + sourceDir + "\"");
            return false;
        }
    }

    // Walk existing ancestors to catch case-insensitive filesystem aliases.
    fs::path cur = absOut.lexically_normal();
    for (;;) {
        std::error_code existEc;
        if (fs::exists(cur, existEc) && !existEc) {
            std::error_code eqEc;
            if (fs::equivalent(absSrc, cur, eqEc) && !eqEc) {
                SetError(error, "output directory \"" + outputDir +
                                    "\" must not be the same as or inside source directory \"" + sourceDir + "\"");
                return false;
            }
        }
        fs::path parent = cur.parent_path();
        if (parent == cur || parent.empty())
            break;
        cur = parent;
    }

    return true;
}

bool DetectEdition(const std::string &dir, EditionResult *out, std::string *error, int jobs,
                   const Manifest *manifestPtr, const std::atomic<bool> *cancel)
{
    if (!out) {
        SetError(error, "edition output parameter must be non-null");
        return false;
    }
    *out = EditionResult{};

    Manifest defaultManifest;
    const Manifest &manifest = manifestPtr ? *manifestPtr : defaultManifest;
    if (!manifestPtr)
        defaultManifest = DefaultManifest();

    std::error_code ec;
    fs::path root = PathUtil::PathFromUtf8(dir);
    fs::file_status st = fs::status(root, ec);
    if (ec || !fs::exists(st)) {
        SetError(error, "stat game directory \"" + dir + "\": " +
                            (ec ? ec.message() : std::string("does not exist")));
        return false;
    }
    if (!fs::is_directory(st)) {
        SetError(error, "game path \"" + dir + "\" is not a directory");
        return false;
    }

    const char *const exeCandidates[] = {"gta-sa.exe", "gta_sa.exe"};
    std::string unknownExeDetail;
    for (const char *exeName : exeCandidates) {
        if (IsCancelled(cancel)) {
            SetError(error, "operation cancelled");
            return false;
        }
        fs::path exePath;
        bool found = false;
        if (!ResolveCaseInsensitive(root, exeName, &exePath, &found, error))
            return false;
        if (!found)
            continue;

        std::string exeUtf8;
        if (!PathToStringNoThrow(exePath, &exeUtf8)) {
            SetError(error, "unrepresentable executable path");
            return false;
        }
        std::string md5Hex;
        if (!HashFile(exeUtf8, false, &md5Hex, nullptr, error, cancel))
            return false;
        auto it = manifest.exeEditions.find(AsciiLower(md5Hex));
        const std::string exeBase = SafePathString(exePath.filename());
        if (it != manifest.exeEditions.end() && it->second != EditionUnknown) {
            out->edition = it->second;
            out->detail = exeBase + " MD5 " + md5Hex;
            return true;
        }
        if (unknownExeDetail.empty())
            unknownExeDetail = "unrecognized " + exeBase + " MD5 " + md5Hex;
    }

    if (!unknownExeDetail.empty()) {
        out->edition = EditionUnknown;
        out->detail = unknownExeDetail;
        return true;
    }

    // Fall back to data-only detection when no game executable is present.
    const PatchFile *mainScm = manifest.MainSCM();
    if (!mainScm) {
        out->edition = EditionUnknown;
        out->detail = "no executable found and manifest has no main.scm entry";
        return true;
    }

    fs::path mainPath;
    bool mainFound = false;
    if (!ResolveCaseInsensitive(root, mainScm->path, &mainPath, &mainFound, error))
        return false;
    if (!mainFound) {
        out->edition = EditionUnknown;
        out->detail = "no executable found and missing " + mainScm->path;
        return true;
    }

    std::string mainUtf8;
    if (!PathToStringNoThrow(mainPath, &mainUtf8)) {
        SetError(error, "unrepresentable path for " + mainScm->path);
        return false;
    }
    std::string mainMd5;
    if (!HashFile(mainUtf8, false, &mainMd5, nullptr, error, cancel))
        return false;
    if (mainScm->MatchesAnyMD5(mainMd5)) {
        out->edition = Edition10;
        out->detail = mainScm->path + " matches PC 1.0";
        return true;
    }

    struct ResolvedPatch {
        const PatchFile *pf = nullptr;
        fs::path path;
        uint64_t size = 0;
    };

    std::vector<ResolvedPatch> toCheck;
    for (const PatchFile &pf : manifest.patchFiles) {
        if (IsCancelled(cancel)) {
            SetError(error, "operation cancelled");
            return false;
        }
        fs::path p;
        bool ok = false;
        if (!ResolveCaseInsensitive(root, pf.path, &p, &ok, error))
            return false;
        if (!ok) {
            out->edition = EditionUnknown;
            out->detail = "no executable found and missing " + pf.path;
            return true;
        }
        if (EqualsIgnoreCase(pf.path, mainScm->path))
            continue;
        std::error_code szEc;
        uint64_t fileSize = fs::file_size(p, szEc);
        if (szEc) {
            SetError(error, "stat " + pf.path + ": " + szEc.message());
            return false;
        }
        toCheck.push_back({&pf, std::move(p), fileSize});
    }

    // Hash smallest files first so already-1.0 files stop detection quickly.
    std::sort(toCheck.begin(), toCheck.end(),
              [](const ResolvedPatch &a, const ResolvedPatch &b) { return a.size < b.size; });

    std::atomic<bool> localCancel(false);
    std::atomic<size_t> nextIdx(0);
    std::mutex mu;
    std::string matchedPath;
    std::string firstErr;

    int workers = ClampJobs(jobs, toCheck.size());
    std::vector<std::thread> pool;
    pool.reserve(static_cast<size_t>(workers));
    for (int w = 0; w < workers; w++) {
        try {
            pool.emplace_back([&]() {
                for (;;) {
                    if (localCancel.load(std::memory_order_relaxed) || IsCancelled(cancel))
                        return;
                    size_t idx = nextIdx.fetch_add(1u, std::memory_order_relaxed);
                    if (idx >= toCheck.size())
                        return;
                    const ResolvedPatch &item = toCheck[idx];
                    std::string itemUtf8;
                    if (!PathToStringNoThrow(item.path, &itemUtf8)) {
                        std::lock_guard<std::mutex> lock(mu);
                        if (firstErr.empty()) {
                            firstErr = "unrepresentable path for " + item.pf->path;
                            localCancel.store(true, std::memory_order_relaxed);
                        }
                        return;
                    }
                    std::string gotMd5;
                    std::string hashErr;
                    if (!HashFileInternal(itemUtf8, false, &gotMd5, nullptr, &hashErr, cancel, &localCancel)) {
                        if (!localCancel.load(std::memory_order_relaxed) && !IsCancelled(cancel)) {
                            std::lock_guard<std::mutex> lock(mu);
                            if (firstErr.empty()) {
                                firstErr = "hash " + item.pf->path + ": " + hashErr;
                                localCancel.store(true, std::memory_order_relaxed);
                            }
                        }
                        return;
                    }
                    if (item.pf->MatchesAnyMD5(gotMd5)) {
                        std::lock_guard<std::mutex> lock(mu);
                        if (matchedPath.empty()) {
                            matchedPath = item.pf->path;
                            localCancel.store(true, std::memory_order_relaxed);
                        }
                        return;
                    }
                }
            });
        } catch (const std::exception &ex) {
            std::lock_guard<std::mutex> lock(mu);
            if (firstErr.empty()) {
                firstErr = std::string("failed to start detection worker thread: ") + ex.what();
                localCancel.store(true, std::memory_order_relaxed);
            }
            break;
        } catch (...) {
            std::lock_guard<std::mutex> lock(mu);
            if (firstErr.empty()) {
                firstErr = "failed to start detection worker thread";
                localCancel.store(true, std::memory_order_relaxed);
            }
            break;
        }
    }
    for (auto &t : pool) {
        if (t.joinable())
            t.join();
    }

    if (!firstErr.empty()) {
        SetError(error, firstErr);
        return false;
    }
    if (IsCancelled(cancel)) {
        SetError(error, "operation cancelled");
        return false;
    }
    if (!matchedPath.empty()) {
        out->edition = EditionUnknown;
        out->detail = "no executable found and " + matchedPath + " already matches PC 1.0";
        return true;
    }

    out->edition = EditionDataOnly;
    out->detail = "all " + std::to_string(manifest.patchFiles.size()) +
                  " patchable data files present and unpatched";
    return true;
}

// --- Non-Destructive Downgrade Run ---

bool Run(const Options &opts, Result *result, std::string *error)
{
    auto startTime = std::chrono::steady_clock::now();
    if (!ValidateDirs(opts.sourceDir, opts.outputDir, error))
        return false;

    Manifest defaultManifest;
    const Manifest &manifest = opts.manifest ? *opts.manifest : defaultManifest;
    if (!opts.manifest)
        defaultManifest = DefaultManifest();

    int jobs = opts.jobs;
    if (jobs <= 0) {
        unsigned hw = std::thread::hardware_concurrency();
        jobs = hw > 0 ? static_cast<int>(hw) : 1;
    }
    if (jobs < 1)
        jobs = 1;

    Edition edition = opts.edition;
    std::string detail;
    if (edition == EditionUnknown) {
        EditionResult det;
        if (!DetectEdition(opts.sourceDir, &det, error, jobs, &manifest, opts.cancel))
            return false;
        edition = det.edition;
        detail = det.detail;
    }
    if (edition == EditionUnknown) {
        SetError(error, "unsupported or unrecognized GTA: San Andreas installation in \"" + opts.sourceDir +
                            "\" (" + detail + ")");
        return false;
    }
    if (EditionNeedsProvider(edition, opts.for3DS) && !opts.provider) {
        SetError(error, std::string("patch provider is required to downgrade ") + EditionName(edition));
        return false;
    }

    struct WalkedFile {
        fs::path srcPath;
        std::string rel;
        uint64_t size = 0;
        fs::perms mode = fs::perms::owner_read | fs::perms::owner_write | fs::perms::group_read |
                         fs::perms::others_read;
    };

    const bool replaceExe = EditionNeedsExecutable(edition, opts.for3DS);
    std::unordered_map<std::string, std::string> canonicalLower;
    for (const PatchFile &pf : manifest.patchFiles)
        canonicalLower[AsciiLower(pf.path)] = pf.path;

    std::vector<WalkedFile> walked;
    std::unordered_map<std::string, size_t> lowerToIndex;
    int skippedFiles = 0;

    fs::path srcRoot = PathUtil::PathFromUtf8(opts.sourceDir);
    std::error_code walkEc;
    fs::recursive_directory_iterator it(srcRoot, fs::directory_options::none, walkEc);
    fs::recursive_directory_iterator end;
    while (!walkEc && it != end) {
        if (IsCancelled(opts.cancel)) {
            SetError(error, "operation cancelled");
            return false;
        }

        const fs::path p = it->path();
        std::error_code relEc;
        fs::path relPath = fs::relative(p, srcRoot, relEc);
        if (relEc) {
            SetError(error, "scan source directory: " + relEc.message());
            return false;
        }
        std::string rel;
        if (!PathToGenericStringNoThrow(relPath, &rel)) {
            std::error_code symEc;
            fs::file_status symStatus = fs::symlink_status(p, symEc);
            if (!symEc && fs::is_directory(symStatus))
                it.disable_recursion_pending();
            else
                skippedFiles++;
            it.increment(walkEc);
            continue;
        }

        std::error_code symEc;
        fs::file_status symStatus = fs::symlink_status(p, symEc);
        if (symEc) {
            SetError(error, "scan source directory: " + symEc.message());
            return false;
        }
        if (fs::is_directory(symStatus)) {
            if (!ShouldDescendDir(rel, opts.for3DS))
                it.disable_recursion_pending();
            it.increment(walkEc);
            continue;
        }

        std::error_code stEc;
        fs::file_status st = fs::status(p, stEc);
        if (stEc || !fs::exists(st) || !fs::is_regular_file(st)) {
            skippedFiles++;
            it.increment(walkEc);
            continue;
        }

        if (!ShouldInclude(rel, opts.for3DS)) {
            skippedFiles++;
            it.increment(walkEc);
            continue;
        }
        if (replaceExe && IsGameExecutable(rel)) {
            it.increment(walkEc);
            continue;
        }

        std::error_code szEc;
        uint64_t fileSize = fs::file_size(p, szEc);
        if (szEc) {
            SetError(error, "stat \"" + SafePathString(p) + "\": " + szEc.message());
            return false;
        }

        fs::perms perm = (st.permissions() & fs::perms::mask) | fs::perms::owner_write;
        if (perm == fs::perms::owner_write) {
            perm = fs::perms::owner_read | fs::perms::owner_write | fs::perms::group_read |
                   fs::perms::others_read;
        }

        WalkedFile entry{p, rel, fileSize, perm};
        std::string lower = AsciiLower(rel);
        auto existing = lowerToIndex.find(lower);
        if (existing != lowerToIndex.end()) {
            auto canon = canonicalLower.find(lower);
            if (canon != canonicalLower.end() && rel == canon->second)
                walked[existing->second] = std::move(entry);
        } else {
            lowerToIndex[lower] = walked.size();
            walked.push_back(std::move(entry));
        }

        it.increment(walkEc);
    }
    if (walkEc) {
        SetError(error, "scan source directory: " + walkEc.message());
        return false;
    }

    std::unordered_map<std::string, const PatchFile *> manifestByLower;
    std::unordered_map<std::string, const PatchFile *> activePatches;
    std::vector<std::string> missingRequired;

    for (const PatchFile &pf : manifest.patchFiles) {
        std::string lower = AsciiLower(pf.path);
        manifestByLower[lower] = &pf;
        if (EditionNeedsPatchFile(edition, pf)) {
            activePatches[lower] = &pf;
            if (lowerToIndex.find(lower) == lowerToIndex.end())
                missingRequired.push_back(pf.path);
        } else if (edition == Edition10 || edition == Edition20 || edition == Edition101) {
            if (lowerToIndex.find(lower) == lowerToIndex.end())
                missingRequired.push_back(pf.path);
        }
    }
    if (!missingRequired.empty()) {
        std::string joined;
        for (size_t i = 0; i < missingRequired.size(); i++) {
            if (i > 0)
                joined += ", ";
            joined += missingRequired[i];
        }
        SetError(error, "missing required source files: " + joined);
        return false;
    }

    enum class WorkKind {
        Copy,
        Patch,
        Exe,
    };
    struct WorkItem {
        WorkKind kind = WorkKind::Copy;
        fs::path srcPath;
        fs::path dstPath;
        std::string rel;
        fs::perms mode = fs::perms::none;
        uint64_t size = 0;
        const PatchFile *pf = nullptr;
        bool verify10 = false;
    };

    fs::path outRoot = PathUtil::PathFromUtf8(opts.outputDir);
    std::vector<WorkItem> items;
    items.reserve(walked.size() + (replaceExe ? 1u : 0u));

    for (const WalkedFile &wf : walked) {
        fs::path dstPath = outRoot / PathUtil::PathFromUtf8(wf.rel);
        std::string lower = AsciiLower(wf.rel);
        auto patchIt = activePatches.find(lower);
        if (patchIt != activePatches.end()) {
            WorkItem item;
            item.kind = WorkKind::Patch;
            item.srcPath = wf.srcPath;
            item.dstPath = std::move(dstPath);
            item.rel = wf.rel;
            item.size = wf.size;
            item.pf = patchIt->second;
            items.push_back(std::move(item));
            continue;
        }
        WorkItem item;
        item.kind = WorkKind::Copy;
        item.srcPath = wf.srcPath;
        item.dstPath = std::move(dstPath);
        item.rel = wf.rel;
        item.mode = wf.mode;
        item.size = wf.size;
        if (edition == Edition10 || edition == Edition20 || edition == Edition101) {
            auto mIt = manifestByLower.find(lower);
            if (mIt != manifestByLower.end()) {
                item.pf = mIt->second;
                item.verify10 = true;
            }
        }
        items.push_back(std::move(item));
    }

    if (replaceExe) {
        WorkItem item;
        item.kind = WorkKind::Exe;
        item.dstPath = outRoot / "gta_sa.exe";
        item.rel = "gta_sa.exe";
        item.size = 15u * 1024u * 1024u;
        items.push_back(std::move(item));
    }

    if (!EnsureSafeOutputDirectory(outRoot, outRoot, error))
        return false;

    std::set<std::string> createdDirs;
    std::string outRootKey;
    if (!PathToStringNoThrow(outRoot.lexically_normal(), &outRootKey)) {
        SetError(error, "unrepresentable output directory path");
        return false;
    }
    createdDirs.insert(outRootKey);
    for (const WorkItem &item : items) {
        fs::path parent = item.dstPath.parent_path().lexically_normal();
        std::string key;
        if (!PathToStringNoThrow(parent, &key)) {
            SetError(error, "unrepresentable output subdirectory path");
            return false;
        }
        if (createdDirs.insert(key).second) {
            if (!EnsureSafeOutputDirectory(outRoot, parent, error))
                return false;
        }
    }

    // Schedule largest files first so long patches start immediately.
    std::sort(items.begin(), items.end(), [](const WorkItem &a, const WorkItem &b) {
        if (a.size != b.size)
            return a.size > b.size;
        return a.rel < b.rel;
    });

    std::atomic<bool> localCancel(false);
    std::atomic<size_t> nextIdx(0);
    std::atomic<int> patchedCount(0);
    std::atomic<int> copiedCount(0);
    std::atomic<unsigned> completedCount(0);
    std::atomic<int64_t> bytesWritten(0);
    std::atomic<bool> exeReplaced(false);

    std::mutex openMu;
    std::mutex logMu;
    std::mutex errMu;
    std::string firstErr;

    auto logLine = [&](const std::string &line) {
        if (!opts.log)
            return;
        std::lock_guard<std::mutex> lock(logMu);
        opts.log(line);
    };

    auto reportProgress = [&](const std::string &label) {
        unsigned done = completedCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
        if (!opts.onProgress)
            return;
        std::lock_guard<std::mutex> lock(logMu);
        opts.onProgress(done, static_cast<unsigned>(items.size()), label);
    };

    auto setErr = [&](const std::string &msg) {
        std::lock_guard<std::mutex> lock(errMu);
        if (firstErr.empty()) {
            firstErr = msg;
            localCancel.store(true, std::memory_order_relaxed);
        }
    };

    int workers = ClampJobs(jobs, items.size());
    std::vector<std::thread> pool;
    pool.reserve(static_cast<size_t>(workers));
    for (int w = 0; w < workers; w++) {
        try {
            pool.emplace_back([&]() {
                std::vector<uint8_t> buf(COPY_BUFFER_SIZE);
                for (;;) {
                    if (localCancel.load(std::memory_order_relaxed) || IsCancelled(opts.cancel))
                        return;
                    size_t idx = nextIdx.fetch_add(1u, std::memory_order_relaxed);
                    if (idx >= items.size())
                        return;
                    const WorkItem &item = items[idx];

                    if (item.kind == WorkKind::Patch) {
                        int64_t n = 0;
                        std::string err;
                        if (!ApplyPatchFile(item.srcPath, item.dstPath, item.size, *item.pf, opts.provider, &openMu,
                                            opts.cancel, &localCancel, &n, &err)) {
                            setErr(err);
                            return;
                        }
                        bytesWritten.fetch_add(n, std::memory_order_relaxed);
                        patchedCount.fetch_add(1, std::memory_order_relaxed);
                        if (!item.pf->sha256.empty())
                            logLine("  [PATCHED]  " + item.pf->path + " (MD5 + SHA-256 verified)\n");
                        else
                            logLine("  [PATCHED]  " + item.pf->path + " (MD5 verified)\n");
                        reportProgress(item.pf->path);
                    } else if (item.kind == WorkKind::Exe) {
                        int64_t n = 0;
                        std::vector<std::string> names;
                        std::string err;
                        if (!ExtractExecutableToOutput(outRoot, edition, manifest.targetExeMd5, opts.provider,
                                                       &openMu, opts.cancel, &localCancel, &buf, &n, &names,
                                                       &err)) {
                            setErr(err);
                            return;
                        }
                        bytesWritten.fetch_add(n, std::memory_order_relaxed);
                        exeReplaced.store(true, std::memory_order_relaxed);
                        std::string joined;
                        for (size_t i = 0; i < names.size(); i++) {
                            if (i > 0)
                                joined += ", ";
                            joined += names[i];
                        }
                        logLine("  [EXE]      " + joined + " (MD5 verified)\n");
                        reportProgress("gta_sa.exe");
                    } else {
                        int64_t n = 0;
                        std::string err;
                        const PatchFile *verifyPf = item.verify10 ? item.pf : nullptr;
                        if (!CopyFileWithVerify(item.srcPath, item.dstPath, item.mode, verifyPf, opts.cancel,
                                                &localCancel, &buf, &n, &err)) {
                            setErr(err);
                            return;
                        }
                        bytesWritten.fetch_add(n, std::memory_order_relaxed);
                        copiedCount.fetch_add(1, std::memory_order_relaxed);
                        reportProgress(item.rel);
                    }
                }
            });
        } catch (const std::exception &ex) {
            setErr(std::string("failed to start downgrade worker thread: ") + ex.what());
            break;
        } catch (...) {
            setErr("failed to start downgrade worker thread");
            break;
        }
    }
    for (auto &t : pool) {
        if (t.joinable())
            t.join();
    }

    if (!firstErr.empty()) {
        SetError(error, firstErr);
        return false;
    }
    if (IsCancelled(opts.cancel)) {
        SetError(error, "operation cancelled");
        return false;
    }

    auto elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - startTime).count();
    if (result) {
        result->edition = edition;
        result->patchedFiles = patchedCount.load();
        result->copiedFiles = copiedCount.load();
        result->skippedFiles = skippedFiles;
        result->exeReplaced = exeReplaced.load();
        result->bytesWritten = bytesWritten.load();
        result->durationSeconds = elapsed;
    }
    return true;
}

// --- Verification ---

const char *FileCheckStatusName(FileCheckStatus status)
{
    switch (status) {
    case FileCheckStatus::OK:
        return "OK";
    case FileCheckStatus::Mismatch:
        return "MISMATCH";
    case FileCheckStatus::Missing:
        return "MISSING";
    default:
        return "ERROR";
    }
}

bool Verify(const std::string &dir, bool for3DS, VerifyResult *result, std::string *error, int jobs,
            const Manifest *manifestPtr, const std::atomic<bool> *cancel)
{
    if (!result) {
        SetError(error, "verify result output must be non-null");
        return false;
    }
    auto startTime = std::chrono::steady_clock::now();

    Manifest defaultManifest;
    const Manifest &manifest = manifestPtr ? *manifestPtr : defaultManifest;
    if (!manifestPtr)
        defaultManifest = DefaultManifest();

    fs::path root = PathUtil::PathFromUtf8(dir);
    std::error_code ec;
    fs::file_status st = fs::status(root, ec);
    if (ec || !fs::exists(st)) {
        SetError(error, "stat verify directory \"" + dir + "\": " +
                            (ec ? ec.message() : std::string("does not exist")));
        return false;
    }
    if (!fs::is_directory(st)) {
        SetError(error, "verify path \"" + dir + "\" is not a directory");
        return false;
    }

    struct CheckSpec {
        std::string path;
        std::string wantMd5;
        std::string wantSha256;
        bool isExe = false;
        const PatchFile *pf = nullptr;
    };

    std::vector<CheckSpec> specs;
    specs.reserve(manifest.patchFiles.size() + (for3DS ? 0u : 1u));
    if (!for3DS)
        specs.push_back({"gta_sa.exe", manifest.targetExeMd5, "", true, nullptr});
    for (const PatchFile &pf : manifest.patchFiles)
        specs.push_back({pf.path, pf.md5, pf.sha256, false, &pf});

    std::vector<FileCheck> checks(specs.size());
    std::atomic<size_t> nextIdx(0);
    int workers = ClampJobs(jobs, specs.size());

    std::vector<std::thread> pool;
    pool.reserve(static_cast<size_t>(workers));
    std::string spawnErr;
    std::atomic<bool> localAbort(false);
    for (int w = 0; w < workers; w++) {
        try {
            pool.emplace_back([&]() {
                for (;;) {
                    if (localAbort.load(std::memory_order_relaxed) || IsCancelled(cancel))
                        return;
                    size_t idx = nextIdx.fetch_add(1u, std::memory_order_relaxed);
                    if (idx >= specs.size())
                        return;
                    const CheckSpec &spec = specs[idx];
                    FileCheck fc;
                    fc.path = spec.path;
                    fc.wantMd5 = spec.wantMd5;
                    fc.wantSha256 = spec.wantSha256;

                    fs::path resolved;
                    bool found = false;
                    std::string resolveErr;
                    if (!ResolveCaseInsensitive(root, spec.path, &resolved, &found, &resolveErr)) {
                        fc.status = FileCheckStatus::Error;
                        fc.error = resolveErr;
                        checks[idx] = std::move(fc);
                        continue;
                    }
                    if (!found) {
                        fc.status = FileCheckStatus::Missing;
                        checks[idx] = std::move(fc);
                        continue;
                    }

                    std::string resolvedUtf8;
                    if (!PathToStringNoThrow(resolved, &resolvedUtf8)) {
                        fc.status = FileCheckStatus::Error;
                        fc.error = "unrepresentable path for " + spec.path;
                        checks[idx] = std::move(fc);
                        continue;
                    }
                    std::string gotMd5;
                    std::string gotSha;
                    std::string hashErr;
                    if (!HashFileInternal(resolvedUtf8, !spec.wantSha256.empty(), &gotMd5, &gotSha, &hashErr,
                                          cancel, &localAbort)) {
                        fc.status = FileCheckStatus::Error;
                        fc.error = hashErr;
                        checks[idx] = std::move(fc);
                        continue;
                    }
                    fc.gotMd5 = gotMd5;
                    fc.gotSha256 = gotSha;

                    bool ok = spec.isExe ? manifest.IsValid10ExeMD5(gotMd5)
                                         : spec.pf->MatchesVerify(gotMd5, gotSha);
                    fc.status = ok ? FileCheckStatus::OK : FileCheckStatus::Mismatch;
                    checks[idx] = std::move(fc);
                }
            });
        } catch (const std::exception &ex) {
            spawnErr = std::string("failed to start verification worker thread: ") + ex.what();
            localAbort.store(true, std::memory_order_relaxed);
            break;
        } catch (...) {
            spawnErr = "failed to start verification worker thread";
            localAbort.store(true, std::memory_order_relaxed);
            break;
        }
    }
    for (auto &t : pool) {
        if (t.joinable())
            t.join();
    }
    if (!spawnErr.empty()) {
        SetError(error, spawnErr);
        return false;
    }

    if (IsCancelled(cancel)) {
        SetError(error, "operation cancelled");
        return false;
    }

    VerifyResult res;
    res.dir = dir;
    res.for3DS = for3DS;
    res.checks = std::move(checks);
    res.durationSeconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - startTime).count();
    for (const FileCheck &c : res.checks) {
        if (c.status == FileCheckStatus::OK)
            res.passed++;
        else if (c.status == FileCheckStatus::Missing)
            res.missing++;
        else
            res.failed++;
    }
    *result = std::move(res);
    return true;
}

}  // namespace PcDowngrade
