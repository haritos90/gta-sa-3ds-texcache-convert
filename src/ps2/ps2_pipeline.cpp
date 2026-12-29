#ifndef _WIN32
#ifndef _FILE_OFFSET_BITS
#define _FILE_OFFSET_BITS 64
#endif
#endif

#include "ps2/ps2_pipeline.h"

#include "ps2/ps2_textures.h"
#include "utf8_path.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <limits>
#include <mutex>
#include <system_error>
#include <unordered_map>
#include <utility>

#ifndef _WIN32
#include <fcntl.h>
#include <unistd.h>
#endif

namespace Ps2 {

namespace {

namespace fs = std::filesystem;

constexpr size_t STREAM_COPY_CHUNK = 1u << 20;
constexpr uint64_t FAT32_MAX_FILE_BYTES = 0xFFFFFFFFULL;

void SetError(std::string *error, const std::string &message)
{
    if (error)
        *error = message;
}

bool IsCancelled(const std::atomic<bool> *cancel)
{
    return cancel && cancel->load(std::memory_order_relaxed);
}

std::string ToLowerAscii(std::string text)
{
    for (char &c : text) {
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    }
    return text;
}

char ToLowerAsciiChar(unsigned char c)
{
    if (c >= 'A' && c <= 'Z')
        return static_cast<char>(c - 'A' + 'a');
    return static_cast<char>(c);
}

bool HasIsoExtension(const std::string &path)
{
    if (path.size() < 4)
        return false;
    const size_t n = path.size();
    return path[n - 4] == '.' &&
           ToLowerAsciiChar(static_cast<unsigned char>(path[n - 3])) == 'i' &&
           ToLowerAsciiChar(static_cast<unsigned char>(path[n - 2])) == 's' &&
           ToLowerAsciiChar(static_cast<unsigned char>(path[n - 1])) == 'o';
}

bool HasIso9660Header(const std::string &path)
{
    FILE *file = OpenFileRead(path);
    if (!file)
        return false;
    const uint64_t pvdOffset = static_cast<uint64_t>(16) * DISC_SECTOR;
    uint8_t header[6] = {};
    const bool ok = SeekFile64(file, pvdOffset, SEEK_SET) && ReadExact(file, header, sizeof(header)) &&
                    header[0] == 1 && std::memcmp(header + 1, "CD001", 5) == 0;
    std::fclose(file);
    return ok;
}

bool EnsureParentDirectory(const fs::path &filePath, std::string *error)
{
    const fs::path parent = filePath.parent_path();
    if (parent.empty())
        return true;
    std::error_code ec;
    fs::create_directories(parent, ec);
    if (ec) {
        SetError(error, "failed to create directory " + PathUtil::SafePathString(parent) + ": " +
                            ec.message());
        return false;
    }
    return true;
}

bool WriteWholeOutputFile(const fs::path &destPath, const uint8_t *data, size_t size,
                          std::string *error)
{
    const std::string destUtf8 = PathUtil::SafePathString(destPath);
    if (size > FAT32_MAX_FILE_BYTES) {
        SetError(error, destUtf8 + " exceeds the 4 GiB FAT32 file limit");
        return false;
    }
    if (!EnsureParentDirectory(destPath, error))
        return false;
    FILE *file = OpenFileWrite(destUtf8);
    if (!file) {
        SetError(error, "cannot open output file " + destUtf8);
        return false;
    }
    if (size > 0 && !WriteExact(file, data, size)) {
        std::fclose(file);
        std::error_code rmEc;
        fs::remove(destPath, rmEc);
        SetError(error, "failed writing output file " + destUtf8);
        return false;
    }
    if (std::fclose(file) != 0) {
        std::error_code rmEc;
        fs::remove(destPath, rmEc);
        SetError(error, "failed closing output file " + destUtf8);
        return false;
    }
    return true;
}

bool StreamCopyDiscFile(const DiscImage &disc, const FileEntry &entry, const fs::path &destPath,
                        const std::atomic<bool> *cancel, std::vector<uint8_t> *buffer,
                        std::string *error)
{
    const std::string destUtf8 = PathUtil::SafePathString(destPath);
    if (entry.size > FAT32_MAX_FILE_BYTES) {
        SetError(error, entry.path + " exceeds the 4 GiB FAT32 file limit");
        return false;
    }
    if (!EnsureParentDirectory(destPath, error))
        return false;
    FILE *out = OpenFileWrite(destUtf8);
    if (!out) {
        SetError(error, "cannot open output file " + destUtf8);
        return false;
    }

    if (buffer->size() < STREAM_COPY_CHUNK)
        buffer->resize(STREAM_COPY_CHUNK);

    uint64_t offset = 0;
    while (offset < entry.size) {
        if (IsCancelled(cancel)) {
            std::fclose(out);
            std::error_code rmEc;
            fs::remove(destPath, rmEc);
            SetError(error, "cancelled");
            return false;
        }
        const uint64_t chunk = std::min<uint64_t>(STREAM_COPY_CHUNK, entry.size - offset);
        if (!disc.ReadRange(entry, offset, chunk, buffer->data(), error)) {
            std::fclose(out);
            std::error_code rmEc;
            fs::remove(destPath, rmEc);
            return false;
        }
        if (!WriteExact(out, buffer->data(), chunk)) {
            std::fclose(out);
            std::error_code rmEc;
            fs::remove(destPath, rmEc);
            SetError(error, "failed writing output file " + destUtf8);
            return false;
        }
        offset += chunk;
    }
    if (std::fclose(out) != 0) {
        std::error_code rmEc;
        fs::remove(destPath, rmEc);
        SetError(error, "failed closing output file " + destUtf8);
        return false;
    }
    return true;
}

// Thread-safe ISO reader enabling lock-free concurrent audio reads across worker threads.
class ParallelIsoDiscReader final : public Ps2Audio::DiscReader {
public:
    explicit ParallelIsoDiscReader(const DiscImage &disc) : disc_(disc) {}

    ~ParallelIsoDiscReader() override { Close(); }

    ParallelIsoDiscReader(const ParallelIsoDiscReader &) = delete;
    ParallelIsoDiscReader &operator=(const ParallelIsoDiscReader &) = delete;

    bool Open(std::string *error)
    {
        Close();
#ifndef _WIN32
        int openFlags = O_RDONLY;
#ifdef O_CLOEXEC
        openFlags |= O_CLOEXEC;
#endif
        errno = 0;
        fd_ = ::open(disc_.Path().c_str(), openFlags);
        if (fd_ < 0) {
            const int err = errno;
            SetError(error, "cannot open disc image " + disc_.Path() + ": " +
                                std::generic_category().message(err));
            return false;
        }
#else
        FILE *probe = OpenFileRead(disc_.Path());
        if (!probe) {
            SetError(error, "cannot open disc image " + disc_.Path());
            return false;
        }
        std::lock_guard<std::mutex> lock(poolMutex_);
        handlePool_.push_back(probe);
#endif
        opened_ = true;
        return true;
    }

    void Close()
    {
        opened_ = false;
#ifndef _WIN32
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
#else
        std::lock_guard<std::mutex> lock(poolMutex_);
        for (FILE *handle : handlePool_) {
            if (handle)
                std::fclose(handle);
        }
        handlePool_.clear();
#endif
    }

    bool HasFile(const std::string &path) const override { return disc_.HasFile(path); }

    bool FileSize(const std::string &path, uint64_t *size, std::string *error = nullptr) const override
    {
        FileEntry entry;
        if (!disc_.Span(path, &entry, error))
            return false;
        if (size)
            *size = entry.size;
        return true;
    }

    bool ReadFile(const std::string &path, std::vector<uint8_t> *out,
                  std::string *error = nullptr) const override
    {
        if (!out) {
            SetError(error, "output buffer is null");
            return false;
        }
        if (!opened_) {
            out->clear();
            SetError(error, "disc reader is not open");
            return false;
        }
        FileEntry entry;
        if (!disc_.Span(path, &entry, error)) {
            out->clear();
            return false;
        }
        if (entry.offset > disc_.FileSize() || entry.size > disc_.FileSize() - entry.offset) {
            out->clear();
            SetError(error, "image is truncated: " + entry.path + " (offset " +
                                std::to_string(entry.offset) + ", size " +
                                std::to_string(entry.size) + ") exceeds image size " +
                                std::to_string(disc_.FileSize()) + " bytes");
            return false;
        }
        if (entry.size > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
            out->clear();
            SetError(error, "file size exceeds addressable memory for " + entry.path);
            return false;
        }
        if (entry.size == 0) {
            out->clear();
            return true;
        }
        out->resize(static_cast<size_t>(entry.size));
        if (!ReadEntryRange(entry, 0, static_cast<size_t>(entry.size), out->data(), error)) {
            out->clear();
            return false;
        }
        return true;
    }

    bool ReadRange(const std::string &path, uint64_t offset, size_t length, uint8_t *dst,
                   std::string *error = nullptr) const override
    {
        FileEntry entry;
        if (!disc_.Span(path, &entry, error))
            return false;
        return ReadEntryRange(entry, offset, length, dst, error);
    }

    bool IsThreadSafe() const override { return true; }

private:
    bool ReadEntryRange(const FileEntry &entry, uint64_t offset, size_t length, uint8_t *dst,
                        std::string *error) const
    {
        if (!opened_) {
            SetError(error, "disc reader is not open");
            return false;
        }
        if (offset > entry.size || static_cast<uint64_t>(length) > entry.size - offset) {
            SetError(error, "read range out of bounds for " + entry.path);
            return false;
        }
        if (entry.offset > disc_.FileSize() || entry.size > disc_.FileSize() - entry.offset) {
            SetError(error, "image is truncated: " + entry.path + " (offset " +
                                std::to_string(entry.offset) + ", size " +
                                std::to_string(entry.size) + ") exceeds image size " +
                                std::to_string(disc_.FileSize()) + " bytes");
            return false;
        }
        if (length == 0)
            return true;
        if (!dst) {
            SetError(error, "output buffer is null");
            return false;
        }
        return ReadRaw(entry.offset + offset, length, dst, entry.path, error);
    }

    bool ReadRaw(uint64_t absOffset, size_t length, uint8_t *dst, const std::string &label,
                 std::string *error) const
    {
#ifndef _WIN32
        static_assert(sizeof(off_t) >= 8, "POSIX off_t must be at least 64 bits");
        size_t done = 0;
        while (done < length) {
            const size_t chunk = std::min<size_t>(length - done, 64u << 20);
            errno = 0;
            const ssize_t got =
                ::pread(fd_, dst + done, chunk, static_cast<off_t>(absOffset + done));
            if (got < 0) {
                if (errno == EINTR)
                    continue;
                const int err = errno;
                SetError(error, "failed reading " + label + ": " +
                                    std::generic_category().message(err));
                return false;
            }
            if (got == 0) {
                SetError(error, "image is truncated while reading " + label);
                return false;
            }
            done += static_cast<size_t>(got);
        }
        return true;
#else
        FILE *handle = AcquireHandle(error);
        if (!handle)
            return false;
        const bool ok = SeekFile64(handle, absOffset, SEEK_SET) && ReadExact(handle, dst, length);
        if (!ok) {
            std::clearerr(handle);
            std::fclose(handle);
            SetError(error, "image is truncated while reading " + label);
            return false;
        }
        ReleaseHandle(handle);
        return true;
#endif
    }

#ifdef _WIN32
    FILE *AcquireHandle(std::string *error) const
    {
        {
            std::lock_guard<std::mutex> lock(poolMutex_);
            if (!handlePool_.empty()) {
                FILE *handle = handlePool_.back();
                handlePool_.pop_back();
                return handle;
            }
        }
        FILE *handle = OpenFileRead(disc_.Path());
        if (!handle)
            SetError(error, "cannot open disc image " + disc_.Path());
        return handle;
    }

    void ReleaseHandle(FILE *handle) const
    {
        std::lock_guard<std::mutex> lock(poolMutex_);
        handlePool_.push_back(handle);
    }
#endif

    const DiscImage &disc_;
    bool opened_ = false;
#ifndef _WIN32
    int fd_ = -1;
#else
    mutable std::mutex poolMutex_;
    mutable std::vector<FILE *> handlePool_;
#endif
};

}  // namespace

const char *PipelineStageName(PipelineStage stage)
{
    switch (stage) {
    case PipelineStage::Validating:
        return "Validating PS2 disc image";
    case PipelineStage::CopyingFiles:
        return "Copying disc data files";
    case PipelineStage::ConvertingArchives:
        return "Converting IMG archives";
    case PipelineStage::ConvertingLooseTextures:
        return "Converting loose texture dictionaries";
    case PipelineStage::ConvertingTexts:
        return "Converting GXT game texts";
    case PipelineStage::ConvertingAudio:
        return "Converting PS2 audio packs";
    case PipelineStage::Auditing:
        return "Auditing converted game files";
    case PipelineStage::GeneratingTexCache:
        return "Generating ETC1 texture cache";
    }
    return "Converting PS2 disc image";
}

bool IsIsoInputPath(const std::string &path)
{
    if (path.empty())
        return false;
    std::error_code ec;
    const fs::file_status st = fs::status(PathUtil::PathFromUtf8(path), ec);
    if (ec || !fs::exists(st) || !fs::is_regular_file(st))
        return false;
    if (HasIsoExtension(path))
        return true;
    return HasIso9660Header(path);
}

bool ConvertIsoToFolder(const PipelineOptions &opts, PipelineSummary *summary, std::string *error)
{
    const auto tStart = std::chrono::steady_clock::now();
    PipelineSummary localSummary;

    auto elapsedSec = [&tStart]() -> double {
        return std::chrono::duration<double>(std::chrono::steady_clock::now() - tStart).count();
    };

    auto finishWith = [&](bool ok) -> bool {
        localSummary.seconds = elapsedSec();
        if (summary)
            *summary = std::move(localSummary);
        return ok;
    };

    auto emitProgress = [&](PipelineStage stage, uint32_t completed, uint32_t total,
                            uint64_t bytesWritten, const std::string &label) {
        if (!opts.onProgress)
            return;
        PipelineProgress p;
        p.stage = stage;
        p.completed = completed;
        p.total = total;
        p.bytesWritten = bytesWritten;
        p.elapsedSeconds = elapsedSec();
        p.currentLabel = label;
        opts.onProgress(p);
    };

    if (opts.isoPath.empty()) {
        SetError(error, "source ISO path must not be empty");
        return finishWith(false);
    }
    if (opts.outputDirectory.empty()) {
        SetError(error, "output directory must not be empty");
        return finishWith(false);
    }
    if (IsCancelled(opts.cancel)) {
        localSummary.cancelled = true;
        SetError(error, "cancelled");
        return finishWith(false);
    }

    // 1. Open and validate the PlayStation 2 ISO image before touching the output folder.
    emitProgress(PipelineStage::Validating, 0, 1, 0, opts.isoPath);
    DiscImage disc;
    if (!disc.Open(opts.isoPath, error))
        return finishWith(false);

    DiscInfo discInfo;
    if (!ValidateDisc(disc, &discInfo, error))
        return finishWith(false);
    localSummary.disc = discInfo;

    if (!discInfo.warning.empty()) {
        if (opts.onWarning) {
            opts.onWarning(discInfo.warning);
        } else if (opts.log) {
            std::fprintf(opts.log, "warning: %s\n", discInfo.warning.c_str());
            std::fflush(opts.log);
        }
    }
    emitProgress(PipelineStage::Validating, 1, 1, 0, discInfo.serial);

    if (IsCancelled(opts.cancel)) {
        localSummary.cancelled = true;
        SetError(error, "cancelled");
        return finishWith(false);
    }

    // 2. Refuse existing non-empty or non-directory output targets to avoid overwriting data.
    const fs::path outRoot = PathUtil::PathFromUtf8(opts.outputDirectory);
    std::error_code outEc;
    const fs::file_status outStatus = fs::status(outRoot, outEc);
    if (!outEc && fs::exists(outStatus)) {
        if (!fs::is_directory(outStatus)) {
            SetError(error, "output path already exists and is not a directory: " + opts.outputDirectory);
            return finishWith(false);
        }
        std::error_code iterEc;
        fs::directory_iterator it(outRoot, iterEc);
        if (iterEc) {
            SetError(error, "cannot inspect output directory " + opts.outputDirectory + ": " +
                                iterEc.message());
            return finishWith(false);
        }
        if (it != fs::directory_iterator()) {
            SetError(error, "output directory already exists and is not empty: " + opts.outputDirectory);
            return finishWith(false);
        }
    } else {
        std::error_code mkEc;
        fs::create_directories(outRoot, mkEc);
        if (mkEc) {
            SetError(error, "cannot create output directory " + opts.outputDirectory + ": " +
                                mkEc.message());
            return finishWith(false);
        }
    }

    std::vector<std::string> discPaths;
    discPaths.reserve(disc.Files().size());
    for (const auto &kv : disc.Files())
        discPaths.push_back(kv.first);

    uint64_t totalBytesWritten = 0;

    // 3. Direct-copy required verbatim disc files using streaming I/O.
    const std::vector<DirectCopyEntry> directFiles = PlanDirectCopyFiles(discPaths);
    emitProgress(PipelineStage::CopyingFiles, 0, static_cast<uint32_t>(directFiles.size()),
                 totalBytesWritten, "");
    std::vector<uint8_t> copyBuffer;
    for (size_t i = 0; i < directFiles.size(); ++i) {
        if (IsCancelled(opts.cancel)) {
            localSummary.cancelled = true;
            SetError(error, "cancelled");
            return finishWith(false);
        }
        const DirectCopyEntry &item = directFiles[i];
        FileEntry entry;
        if (!disc.Span(item.discPath, &entry, error))
            return finishWith(false);
        const fs::path destPath = outRoot / PathUtil::PathFromUtf8(item.outputPath);
        if (!StreamCopyDiscFile(disc, entry, destPath, opts.cancel, &copyBuffer, error)) {
            if (IsCancelled(opts.cancel))
                localSummary.cancelled = true;
            return finishWith(false);
        }
        localSummary.directFilesCopied++;
        localSummary.directBytesCopied += entry.size;
        totalBytesWritten += entry.size;
        emitProgress(PipelineStage::CopyingFiles, static_cast<uint32_t>(i + 1),
                     static_cast<uint32_t>(directFiles.size()), totalBytesWritten,
                     item.outputPath);
    }
    copyBuffer.clear();
    copyBuffer.shrink_to_fit();

    // 4. Convert all four IMG archives across worker threads in deterministic entry order.
    struct ArchiveSpec {
        const char *relPath;
        bool clothes;
    };
    static const ArchiveSpec kArchives[4] = {
        {"models/gta3.img", false},
        {"models/gta_int.img", false},
        {"models/cutscene.img", false},
        {"models/player.img", true},
    };

    if (!EnsureParentDirectory(outRoot / "models" / "gta3.img", error))
        return finishWith(false);

    localSummary.archives.reserve(4);
    for (const ArchiveSpec &spec : kArchives) {
        if (IsCancelled(opts.cancel)) {
            localSummary.cancelled = true;
            SetError(error, "cancelled");
            return finishWith(false);
        }
        FileEntry archiveSpan;
        if (!disc.Span(spec.relPath, &archiveSpan, error))
            return finishWith(false);

        const fs::path targetPath = outRoot / PathUtil::PathFromUtf8(spec.relPath);
        ArchiveConversionOptions archiveOpts;
        archiveOpts.clothes = spec.clothes;
        archiveOpts.jobs = opts.jobs;
        archiveOpts.cancel = opts.cancel;
        if (opts.onProgress) {
            const std::string archiveName = spec.relPath;
            archiveOpts.onProgress = [&, archiveName](uint32_t done, uint32_t total,
                                                      const std::string &entryName) {
                emitProgress(PipelineStage::ConvertingArchives, done, total, totalBytesWritten,
                             archiveName + ":" + entryName);
            };
        }

        ArchiveConversionResult archiveRes;
        if (!ConvertArchive(opts.isoPath, archiveSpan.offset, PathUtil::SafePathString(targetPath),
                            archiveOpts, &archiveRes, error)) {
            if (archiveRes.cancelled || IsCancelled(opts.cancel)) {
                localSummary.cancelled = true;
                SetError(error, "cancelled");
            }
            return finishWith(false);
        }

        std::error_code szEc;
        const uint64_t outSize = fs::file_size(targetPath, szEc);
        if (szEc) {
            fs::remove(targetPath, szEc);
            SetError(error, std::string("failed to inspect converted archive ") + spec.relPath);
            return finishWith(false);
        }
        if (outSize > FAT32_MAX_FILE_BYTES) {
            std::error_code rmEc;
            fs::remove(targetPath, rmEc);
            SetError(error, std::string(spec.relPath) + " exceeds the 4 GiB FAT32 file limit");
            return finishWith(false);
        }
        totalBytesWritten += outSize;

        ArchiveStageSummary stageSummary;
        stageSummary.path = spec.relPath;
        stageSummary.entriesWritten = archiveRes.entriesWritten;
        stageSummary.report = std::move(archiveRes.report);
        stageSummary.failures = std::move(archiveRes.failures);
        for (const auto &kv : stageSummary.failures)
            localSummary.failures[std::string(spec.relPath) + "/" + kv.first] = kv.second;
        localSummary.archives.push_back(std::move(stageSummary));
    }

    if (!localSummary.failures.empty()) {
        SetError(error, std::to_string(localSummary.failures.size()) +
                            " archive entry conversion failure(s)");
        return finishWith(false);
    }

    // 5. Convert all loose TXDs, sliced grass textures, and procedural frontend sprites.
    std::vector<LooseManifestEntry> loosePlan;
    if (!PlanLooseDictionaries(discPaths, &loosePlan, error))
        return finishWith(false);
    const uint32_t looseTotal = static_cast<uint32_t>(loosePlan.size());
    emitProgress(PipelineStage::ConvertingLooseTextures, 0, looseTotal, totalBytesWritten, "");

    FileEntry gta3Span;
    if (!disc.Span("MODELS/GTA3.IMG", &gta3Span, error))
        return finishWith(false);
    Archive gta3Archive;
    if (!gta3Archive.Open(opts.isoPath, gta3Span.offset, gta3Span.size, error))
        return finishWith(false);
    std::unordered_map<std::string, ArchiveEntry> gta3Index;
    gta3Index.reserve(gta3Archive.Entries().size());
    for (const ArchiveEntry &e : gta3Archive.Entries())
        gta3Index.emplace(ToLowerAscii(e.name), e);

    uint32_t looseDone = 0;
    auto readDiscLoose = [&](const std::string &discPath, std::vector<uint8_t> *out,
                             std::string *err) -> bool {
        if (IsCancelled(opts.cancel)) {
            SetError(err, "cancelled");
            return false;
        }
        return disc.ReadFile(discPath, out, err);
    };
    auto readGta3Entry = [&](const std::string &entryLower, std::vector<uint8_t> *out, bool *found,
                             std::string *err) -> bool {
        if (IsCancelled(opts.cancel)) {
            SetError(err, "cancelled");
            return false;
        }
        auto it = gta3Index.find(ToLowerAscii(entryLower));
        if (it == gta3Index.end()) {
            *found = false;
            return true;
        }
        *found = true;
        return gta3Archive.ReadEntry(it->second, out, err);
    };
    auto writeLooseOutput = [&](const std::string &relOut, const uint8_t *data, size_t size,
                                std::string *err) -> bool {
        if (IsCancelled(opts.cancel)) {
            SetError(err, "cancelled");
            return false;
        }
        if (!WriteWholeOutputFile(outRoot / PathUtil::PathFromUtf8(relOut), data, size, err))
            return false;
        totalBytesWritten += size;
        looseDone++;
        emitProgress(PipelineStage::ConvertingLooseTextures, looseDone, looseTotal,
                     totalBytesWritten, relOut);
        return true;
    };
    ConvertTxdFn convertTxd = [](const uint8_t *data, size_t size, bool plain32,
                                 std::vector<uint8_t> *out, std::string *err) -> bool {
        return ConvertDictionary(data, size, out, nullptr, plain32, err);
    };

    LooseRunResult looseResult;
    const bool looseOk = ExecuteLoosePlan(discPaths, readDiscLoose, readGta3Entry, writeLooseOutput,
                                          &looseResult, convertTxd, error);
    gta3Archive.Close();

    if (IsCancelled(opts.cancel)) {
        localSummary.cancelled = true;
        SetError(error, "cancelled");
        return finishWith(false);
    }
    for (const LooseRunFailure &f : looseResult.failures)
        localSummary.failures["loose_textures/" + f.outputPath] = f.reason;
    if (!looseOk || !looseResult.failures.empty()) {
        if (error && error->empty()) {
            *error = std::to_string(looseResult.failures.size()) +
                     " loose texture conversion failure(s)";
        }
        return finishWith(false);
    }
    localSummary.looseDictionaries = static_cast<uint32_t>(looseResult.rows.size());
    for (const LooseRunRow &row : looseResult.rows)
        localSummary.looseTextures += static_cast<uint32_t>(row.report.textures);

    // 6. Convert all disc GXT language files into text/*.gxt.
    const std::vector<std::string> discLanguages = DetectDiscLanguages(discPaths);
    const uint32_t textTotal = static_cast<uint32_t>(discLanguages.size());
    emitProgress(PipelineStage::ConvertingTexts, 0, textTotal, totalBytesWritten, "");
    uint32_t textDone = 0;

    auto readTextFile = [&](const std::string &discPath, std::vector<uint8_t> *out,
                            std::string *err) -> bool {
        if (IsCancelled(opts.cancel)) {
            SetError(err, "cancelled");
            return false;
        }
        return disc.ReadFile(discPath, out, err);
    };
    auto writeTextFile = [&](const std::string &relOut, const uint8_t *data, size_t size,
                             std::string *err) -> bool {
        if (IsCancelled(opts.cancel)) {
            SetError(err, "cancelled");
            return false;
        }
        if (!WriteWholeOutputFile(outRoot / PathUtil::PathFromUtf8(relOut), data, size, err))
            return false;
        totalBytesWritten += size;
        textDone++;
        emitProgress(PipelineStage::ConvertingTexts, textDone, textTotal, totalBytesWritten,
                     relOut);
        return true;
    };

    std::vector<GxtConvertStats> textResults;
    if (!ConvertDiscTexts(discPaths, readTextFile, writeTextFile, &textResults, error)) {
        if (IsCancelled(opts.cancel)) {
            localSummary.cancelled = true;
            SetError(error, "cancelled");
        }
        return finishWith(false);
    }
    for (const GxtConvertStats &st : textResults) {
        if (!st.leftoverPs2Tokens.empty()) {
            const std::string relPath = "text/" + ToLowerAscii(st.language) + ".gxt";
            localSummary.failures[relPath] =
                std::to_string(st.leftoverPs2Tokens.size()) + " leftover PS2 button tokens";
        }
    }
    localSummary.texts = std::move(textResults);
    if (!localSummary.failures.empty()) {
        SetError(error, "text conversion left unmapped PlayStation 2 button tokens");
        return finishWith(false);
    }

    // 7. Convert audio configs, SFX packs, and compacted P2AD stream packs in parallel.
    if (IsCancelled(opts.cancel)) {
        localSummary.cancelled = true;
        SetError(error, "cancelled");
        return finishWith(false);
    }
    ParallelIsoDiscReader audioDisc(disc);
    if (!audioDisc.Open(error))
        return finishWith(false);

    Ps2Audio::Options audioOpts;
    audioOpts.outputDir = opts.outputDirectory;
    audioOpts.jobs = opts.jobs;
    audioOpts.cancel = opts.cancel;
    if (opts.onProgress) {
        const uint64_t bytesBeforeAudio = totalBytesWritten;
        audioOpts.onProgress = [&, bytesBeforeAudio](const Ps2Audio::Progress &ap) {
            emitProgress(PipelineStage::ConvertingAudio, ap.completedItems, ap.totalItems,
                         bytesBeforeAudio + ap.bytesWritten, ap.currentLabel);
        };
    }

    emitProgress(PipelineStage::ConvertingAudio, 0, 1, totalBytesWritten, "audio");
    const bool audioOk = Ps2Audio::ConvertAudio(audioDisc, audioOpts, &localSummary.audio, error);
    audioDisc.Close();
    if (!audioOk) {
        if (localSummary.audio.cancelled || IsCancelled(opts.cancel)) {
            localSummary.cancelled = true;
            SetError(error, "cancelled");
        }
        return finishWith(false);
    }
    for (const auto &kv : localSummary.audio.configSizes)
        totalBytesWritten += kv.second;
    for (const auto &kv : localSummary.audio.sfxSizes)
        totalBytesWritten += kv.second;
    for (const auto &kv : localSummary.audio.streamSizes)
        totalBytesWritten += kv.second;

    // 8. Audit required game files against both the disc inventory and the output tree.
    emitProgress(PipelineStage::Auditing, 0, 1, totalBytesWritten, "required files");
    const std::vector<std::string> &requiredFiles = RequiredGameFiles();
    localSummary.auditRows = AuditRequiredFiles(discPaths, requiredFiles);
    localSummary.auditRequiredTotal = static_cast<uint32_t>(requiredFiles.size());
    for (const RequiredFileAuditRow &row : localSummary.auditRows) {
        std::error_code fileEc;
        const bool present =
            fs::is_regular_file(outRoot / PathUtil::PathFromUtf8(row.path), fileEc) && !fileEc;
        if (present) {
            localSummary.auditPresent++;
        } else if (row.status == "absent_language") {
            localSummary.auditMissingLanguages++;
        } else {
            localSummary.auditMissingRequired.push_back(row.path);
        }
    }
    emitProgress(PipelineStage::Auditing, 1, 1, totalBytesWritten, "required files");

    // 9. Generate <outputDirectory>/texcache/textures.cache unless skipped.
    if (!opts.skipTexCache) {
        if (IsCancelled(opts.cancel)) {
            localSummary.cancelled = true;
            SetError(error, "cancelled");
            return finishWith(false);
        }
        emitProgress(PipelineStage::GeneratingTexCache, 0, 1, totalBytesWritten,
                     "texcache/textures.cache");

        TexCacheHost::Options tcOpts;
        tcOpts.gameDirectory = opts.outputDirectory;
        tcOpts.outputDirectory = PathUtil::SafePathString(outRoot / "texcache");
        tcOpts.jobs = opts.jobs;
        tcOpts.encoder = opts.encoder;
        tcOpts.rebuild = true;
        tcOpts.allowOutputInsideGame = true;
        tcOpts.log = opts.log;
        tcOpts.verbose = opts.verbose;
        tcOpts.cancel = opts.cancel;
        if (opts.onTexCacheProgress) {
            tcOpts.onProgress = opts.onTexCacheProgress;
        } else if (opts.onProgress) {
            const uint64_t bytesBeforeCache = totalBytesWritten;
            tcOpts.onProgress = [&, bytesBeforeCache](const TexCacheHost::Progress &tp) {
                emitProgress(PipelineStage::GeneratingTexCache, tp.completed, tp.total,
                             bytesBeforeCache + tp.cacheBytes, tp.currentLabel);
            };
        }

        const int tcRc = TexCacheHost::Convert(tcOpts, &localSummary.texCache);
        if (localSummary.texCache.cancelled || tcRc == 130 || IsCancelled(opts.cancel)) {
            localSummary.cancelled = true;
            SetError(error, "cancelled");
            return finishWith(false);
        }
        if (tcRc != 0) {
            SetError(error, "texture cache generation failed for converted PS2 folder");
            return finishWith(false);
        }
        localSummary.texCacheBuilt = true;
    }

    return finishWith(true);
}

}  // namespace Ps2
