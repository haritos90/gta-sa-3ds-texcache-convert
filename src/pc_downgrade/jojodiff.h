#ifndef GTASA_3DS_PC_DOWNGRADE_JOJODIFF_H
#define GTASA_3DS_PC_DOWNGRADE_JOJODIFF_H

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace JojoDiff {

constexpr uint8_t OP_ESC = 0xA7u;
constexpr uint8_t OP_MOD = 0xA6u;
constexpr uint8_t OP_INS = 0xA5u;
constexpr uint8_t OP_DEL = 0xA4u;
constexpr uint8_t OP_EQL = 0xA3u;
constexpr uint8_t OP_BKT = 0xA2u;

enum class SeekOrigin {
    Start,
    Current,
    End,
};

class SequentialReader {
public:
    virtual ~SequentialReader() = default;

    // Reads up to maxBytes into dst, setting *bytesRead to zero at EOF.
    virtual bool Read(uint8_t *dst, size_t maxBytes, size_t *bytesRead, std::string *error) = 0;
};

class RandomReader : public SequentialReader {
public:
    ~RandomReader() override = default;

    // Moves the read cursor and writes the resulting non-negative position to *newPos.
    virtual bool Seek(int64_t offset, SeekOrigin origin, int64_t *newPos, std::string *error) = 0;
};

class StreamWriter {
public:
    virtual ~StreamWriter() = default;

    virtual bool Write(const uint8_t *src, size_t bytes, std::string *error) = 0;
    virtual bool Flush(std::string *error)
    {
        (void)error;
        return true;
    }
};

class MemoryReader final : public SequentialReader {
public:
    MemoryReader(const uint8_t *data, size_t size);
    explicit MemoryReader(std::vector<uint8_t> owned);

    bool Read(uint8_t *dst, size_t maxBytes, size_t *bytesRead, std::string *error) override;

private:
    std::vector<uint8_t> owned_;
    const uint8_t *data_ = nullptr;
    size_t size_ = 0;
    size_t pos_ = 0;
};

class MemoryRandomReader final : public RandomReader {
public:
    MemoryRandomReader(const uint8_t *data, size_t size);

    bool Read(uint8_t *dst, size_t maxBytes, size_t *bytesRead, std::string *error) override;
    bool Seek(int64_t offset, SeekOrigin origin, int64_t *newPos, std::string *error) override;

private:
    const uint8_t *data_ = nullptr;
    int64_t size_ = 0;
    int64_t pos_ = 0;
};

class VectorWriter final : public StreamWriter {
public:
    explicit VectorWriter(std::vector<uint8_t> *out);

    bool Write(const uint8_t *src, size_t bytes, std::string *error) override;

private:
    std::vector<uint8_t> *out_ = nullptr;
};

class FileReader final : public SequentialReader {
public:
    FileReader() = default;
    ~FileReader() override;
    FileReader(const FileReader &) = delete;
    FileReader &operator=(const FileReader &) = delete;

    bool Open(const std::string &path, std::string *error);
    void Close();
    bool Read(uint8_t *dst, size_t maxBytes, size_t *bytesRead, std::string *error) override;

private:
    FILE *file_ = nullptr;
    std::string path_;
};

class FileRandomReader final : public RandomReader {
public:
    FileRandomReader() = default;
    ~FileRandomReader() override;
    FileRandomReader(const FileRandomReader &) = delete;
    FileRandomReader &operator=(const FileRandomReader &) = delete;

    bool Open(const std::string &path, std::string *error);
    void Close();
    bool Read(uint8_t *dst, size_t maxBytes, size_t *bytesRead, std::string *error) override;
    bool Seek(int64_t offset, SeekOrigin origin, int64_t *newPos, std::string *error) override;

private:
    FILE *file_ = nullptr;
    std::string path_;
    int64_t size_ = 0;
    int64_t pos_ = 0;
};

class FileWriter final : public StreamWriter {
public:
    FileWriter() = default;
    ~FileWriter() override;
    FileWriter(const FileWriter &) = delete;
    FileWriter &operator=(const FileWriter &) = delete;

    bool Open(const std::string &path, std::string *error);
    bool Close(std::string *error);
    bool Write(const uint8_t *src, size_t bytes, std::string *error) override;
    bool Flush(std::string *error) override;

private:
    FILE *file_ = nullptr;
    std::string path_;
};

// Reconstructs target bytes into dst by applying a JojoDiff patch against src.
bool Apply(RandomReader *src, SequentialReader *patch, StreamWriter *dst, std::string *error);

// Applies an in-memory JojoDiff patch against an in-memory source buffer.
bool ApplyMemory(const uint8_t *src, size_t srcSize, const uint8_t *patch, size_t patchSize,
                 std::vector<uint8_t> *dst, std::string *error);

// Decodes one JojoDiff variable-length integer from reader.
bool ReadLength(SequentialReader *reader, int64_t *length, std::string *error);

}  // namespace JojoDiff

#endif
