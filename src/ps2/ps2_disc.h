#ifndef GTASA_3DS_PS2_DISC_H
#define GTASA_3DS_PS2_DISC_H

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace Ps2 {

constexpr uint32_t DISC_SECTOR = 2048;
constexpr uint32_t IMG_SECTOR = 2048;
constexpr size_t IMG_ENTRY_SIZE = 32;
constexpr uint8_t DIRECTORY_FLAG = 2;
constexpr size_t PAK_FILE_RECORD_SIZE = 52;
constexpr size_t STRM_PAK_RECORD_SIZE = 16;

struct FileEntry {
    std::string path;
    uint64_t offset = 0;
    uint64_t size = 0;
};

struct DiscInfo {
    std::string serial;
    std::string version;
    std::string bootFile;
    std::string vmode;
    std::string region;
    bool verified = false;
    std::string warning;
};

struct ArchiveEntry {
    std::string name;
    uint32_t sector = 0;
    uint16_t sectors = 0;
};

// Portable 64-bit file helpers support disc images larger than four gigabytes.
FILE *OpenFileRead(const std::string &path);
FILE *OpenFileWrite(const std::string &path);
bool SeekFile64(FILE *file, uint64_t offset, int origin);
bool TellFile64(FILE *file, uint64_t *offset);
bool ReadExact(FILE *file, uint8_t *dst, uint64_t size);
bool WriteExact(FILE *file, const uint8_t *src, uint64_t size);

std::string NormalizeSerial(const std::string &bootFile);
bool IsAcceptedSerial(const std::string &serial, std::string *region = nullptr);
bool IsVerifiedRelease(const std::string &serial, const std::string &version);
bool ParseSystemCnf(const uint8_t *data, size_t size, std::string *bootFile, std::string *serial,
                    std::string *version, std::string *vmode, std::string *error = nullptr);

const std::vector<std::string> &RequiredDiscFiles();
const std::vector<std::vector<std::string>> &RequiredDiscAlternatives();

class DiscImage {
public:
    DiscImage() = default;
    ~DiscImage();

    DiscImage(const DiscImage &) = delete;
    DiscImage &operator=(const DiscImage &) = delete;
    DiscImage(DiscImage &&other) noexcept;
    DiscImage &operator=(DiscImage &&other) noexcept;

    bool Open(const std::string &path, std::string *error = nullptr);
    void Close();
    bool IsOpen() const { return file_ != nullptr; }

    const std::string &Path() const { return path_; }
    uint64_t FileSize() const { return size_; }
    uint64_t VolumeSize() const { return volumeSize_; }
    const std::map<std::string, FileEntry> &Files() const { return files_; }

    bool HasFile(const std::string &path) const;
    bool Find(const std::string &path, FileEntry *out) const;
    bool Span(const std::string &path, FileEntry *out, std::string *error = nullptr) const;

    // Range readers allow streaming large archives without buffering entire disc files.
    bool ReadRange(const FileEntry &entry, uint64_t offset, uint64_t size, uint8_t *dst,
                   std::string *error = nullptr) const;
    bool ReadRange(const FileEntry &entry, uint64_t offset, uint64_t size, std::vector<uint8_t> *out,
                   std::string *error = nullptr) const;
    bool ReadFile(const FileEntry &entry, std::vector<uint8_t> *out, std::string *error = nullptr) const;
    bool ReadFile(const std::string &path, std::vector<uint8_t> *out, std::string *error = nullptr) const;
    bool CopyFileTo(const FileEntry &entry, const std::string &destPath, std::string *error = nullptr) const;
    bool CopyFileTo(const std::string &discPath, const std::string &destPath, std::string *error = nullptr) const;

private:
    bool WalkDirectory(uint32_t sector, uint32_t size, const std::string &prefix, unsigned depth,
                       std::map<uint64_t, uint64_t> *visitedExtents,
                       std::set<std::string> *seenPaths, uint64_t *cumulativeBytes,
                       std::string *error);

    std::string path_;
    uint64_t size_ = 0;
    uint64_t volumeSize_ = 0;
    FILE *file_ = nullptr;
    mutable std::mutex ioMutex_;
    std::map<std::string, FileEntry> files_;
};

bool IdentifyDisc(const DiscImage &disc, DiscInfo *info, std::string *error = nullptr);
bool IdentifyDisc(const std::string &isoPath, DiscInfo *info, std::string *error = nullptr);

bool ValidateDisc(const DiscImage &disc, DiscInfo *info, std::string *error = nullptr);
bool ValidateDisc(const std::string &isoPath, DiscInfo *info, std::string *error = nullptr);
bool ValidateDisc(const DiscImage &disc, DiscInfo *info,
                  const std::vector<std::string> *requiredFiles,
                  const std::vector<std::vector<std::string>> *requiredAlternatives,
                  std::string *error = nullptr);

class Archive {
public:
    Archive() = default;
    ~Archive();

    Archive(const Archive &) = delete;
    Archive &operator=(const Archive &) = delete;
    Archive(Archive &&other) noexcept;
    Archive &operator=(Archive &&other) noexcept;

    bool Open(const std::string &path, uint64_t offset = 0, std::string *error = nullptr);
    bool Open(const std::string &path, uint64_t offset, uint64_t archiveSize,
              std::string *error = nullptr);
    void Close();
    bool IsOpen() const { return file_ != nullptr; }

    uint64_t BaseOffset() const { return offset_; }
    const std::vector<ArchiveEntry> &Entries() const { return entries_; }

    bool ReadEntry(const ArchiveEntry &entry, std::vector<uint8_t> *out, std::string *error = nullptr) const;

private:
    bool OpenInternal(const std::string &path, uint64_t offset, bool hasArchiveSize,
                      uint64_t archiveSize, std::string *error);

    std::string path_;
    uint64_t offset_ = 0;
    uint64_t fileSize_ = 0;
    uint64_t archiveEnd_ = 0;
    FILE *file_ = nullptr;
    std::vector<ArchiveEntry> entries_;
};

class ArchiveWriter {
public:
    ArchiveWriter() = default;
    ~ArchiveWriter();

    ArchiveWriter(const ArchiveWriter &) = delete;
    ArchiveWriter &operator=(const ArchiveWriter &) = delete;
    ArchiveWriter(ArchiveWriter &&other) noexcept;
    ArchiveWriter &operator=(ArchiveWriter &&other) noexcept;

    bool Open(const std::string &path, uint32_t expectedCount, std::string *error = nullptr);
    bool Add(const std::string &name, const uint8_t *data, size_t size, std::string *error = nullptr);
    bool Add(const std::string &name, const std::vector<uint8_t> &data, std::string *error = nullptr);
    bool SetExpectedCount(uint32_t count, std::string *error = nullptr);
    uint32_t WrittenCount() const { return static_cast<uint32_t>(directory_.size() / IMG_ENTRY_SIZE); }
    bool Close(std::string *error = nullptr);
    void Abort();

private:
    std::string path_;
    FILE *file_ = nullptr;
    uint32_t expectedCount_ = 0;
    uint64_t reservedHeaderBytes_ = 0;
    uint64_t sector_ = 0;
    bool failed_ = false;
    std::vector<uint8_t> directory_;
};

}  // namespace Ps2

#endif
