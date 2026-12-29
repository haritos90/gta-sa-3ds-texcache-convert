#ifndef GTASA_3DS_PC_DOWNGRADE_ZIP_READER_H
#define GTASA_3DS_PC_DOWNGRADE_ZIP_READER_H

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <vector>

namespace ZipReader {

constexpr uint16_t METHOD_STORE = 0u;
constexpr uint16_t METHOD_DEFLATE = 8u;

struct Entry {
    std::string name;
    uint16_t method = 0;
    uint16_t flags = 0;
    uint32_t crc32 = 0;
    uint64_t compressedSize = 0;
    uint64_t uncompressedSize = 0;
    uint64_t localHeaderOffset = 0;
    bool isDirectory = false;
};

class EntryStream {
public:
    virtual ~EntryStream() = default;

    // Reads decompressed bytes into dst, returning zero bytes at verified EOF.
    virtual bool Read(uint8_t *dst, size_t maxBytes, size_t *bytesRead, std::string *error) = 0;
};

class Archive {
public:
    Archive();
    ~Archive();
    Archive(const Archive &) = delete;
    Archive &operator=(const Archive &) = delete;
    Archive(Archive &&) noexcept;
    Archive &operator=(Archive &&) noexcept;

    bool OpenFile(const std::string &path, std::string *error);
    bool OpenMemory(const uint8_t *data, size_t size, std::string *error);
    bool OpenMemory(std::vector<uint8_t> &&data, std::string *error);
    void Close();

    bool IsOpen() const;
    const std::string &SourcePath() const;
    const std::vector<Entry> &Entries() const;

    // Opens an independent thread-safe stream for the given entry index.
    std::unique_ptr<EntryStream> OpenEntry(size_t index, std::string *error) const;

    // Decompresses the full entry into out while verifying size and CRC-32.
    bool ReadEntry(size_t index, std::vector<uint8_t> *out, std::string *error,
                   size_t maxOutputBytes = std::numeric_limits<size_t>::max(),
                   const std::atomic<bool> *cancel = nullptr) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Updates an IEEE CRC-32 checksum incrementally; pass 0 for the initial value.
uint32_t UpdateCrc32(uint32_t crc, const uint8_t *data, size_t size);

// Computes the IEEE CRC-32 checksum of a memory buffer.
uint32_t ComputeCrc32(const uint8_t *data, size_t size);

// Inflates a raw RFC 1951 DEFLATE stream from memory into dst.
bool InflateRaw(const uint8_t *src, size_t srcSize, std::vector<uint8_t> *dst, std::string *error,
                size_t maxOutputBytes = std::numeric_limits<size_t>::max(),
                const std::atomic<bool> *cancel = nullptr);

}  // namespace ZipReader

#endif
