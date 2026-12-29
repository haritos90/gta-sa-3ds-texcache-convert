#ifndef _WIN32
#ifndef _FILE_OFFSET_BITS
#define _FILE_OFFSET_BITS 64
#endif
#endif

#include "jojodiff.h"
#include "utf8_path.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <limits>
#include <system_error>
#include <utility>

#ifndef _WIN32
#include <sys/stat.h>
#include <sys/types.h>
#endif

namespace JojoDiff {

namespace {

constexpr size_t IO_BUFFER_SIZE = 128u * 1024u;

enum class StreamMode : uint8_t {
    None = 0,
    MOD,
    INS,
    DEL,
    EQL,
    BKT,
};

void SetError(std::string *error, const std::string &message)
{
    if (error)
        *error = message;
}

bool SeekFile64(FILE *file, int64_t offset, int origin)
{
#ifdef _WIN32
    return _fseeki64(file, offset, origin) == 0;
#else
    return fseeko(file, static_cast<off_t>(offset), origin) == 0;
#endif
}

int64_t TellFile64(FILE *file)
{
#ifdef _WIN32
    return static_cast<int64_t>(_ftelli64(file));
#else
    return static_cast<int64_t>(ftello(file));
#endif
}

class BufferedPatchReader {
public:
    explicit BufferedPatchReader(SequentialReader *reader)
        : reader_(reader), buffer_(IO_BUFFER_SIZE)
    {
    }

    // Returns 1 if a byte was read, 0 on EOF, or -1 on error.
    int ReadByte(uint8_t *out, std::string *error)
    {
        if (pos_ == len_) {
            size_t got = 0;
            if (!reader_->Read(buffer_.data(), buffer_.size(), &got, error))
                return -1;
            pos_ = 0;
            len_ = got;
            if (len_ == 0)
                return 0;
        }
        *out = buffer_[pos_++];
        return 1;
    }

    bool ReadExact(uint8_t *dst, size_t count, const char *label, std::string *error)
    {
        size_t done = 0;
        while (done < count) {
            if (pos_ == len_) {
                size_t got = 0;
                if (!reader_->Read(buffer_.data(), buffer_.size(), &got, error)) {
                    if (error && error->empty())
                        *error = std::string("jojodiff: read ") + label + " length failed";
                    return false;
                }
                pos_ = 0;
                len_ = got;
                if (len_ == 0) {
                    SetError(error, std::string("jojodiff: truncated ") + label + " length");
                    return false;
                }
            }
            size_t avail = len_ - pos_;
            size_t take = std::min(avail, count - done);
            std::memcpy(dst + done, buffer_.data() + pos_, take);
            pos_ += take;
            done += take;
        }
        return true;
    }

private:
    SequentialReader *reader_ = nullptr;
    std::vector<uint8_t> buffer_;
    size_t pos_ = 0;
    size_t len_ = 0;
};

class BufferedOutputWriter {
public:
    explicit BufferedOutputWriter(StreamWriter *writer)
        : writer_(writer), buffer_(IO_BUFFER_SIZE)
    {
    }

    bool WriteByte(uint8_t byte, std::string *error)
    {
        if (used_ == buffer_.size() && !FlushBuffer(error))
            return false;
        buffer_[used_++] = byte;
        return true;
    }

    bool Write(const uint8_t *data, size_t count, std::string *error)
    {
        size_t offset = 0;
        while (offset < count) {
            if (used_ == 0 && count - offset >= buffer_.size()) {
                if (!writer_->Write(data + offset, count - offset, error))
                    return false;
                return true;
            }
            size_t space = buffer_.size() - used_;
            size_t take = std::min(space, count - offset);
            std::memcpy(buffer_.data() + used_, data + offset, take);
            used_ += take;
            offset += take;
            if (used_ == buffer_.size() && !FlushBuffer(error))
                return false;
        }
        return true;
    }

    bool Flush(std::string *error)
    {
        if (!FlushBuffer(error))
            return false;
        if (!writer_->Flush(error)) {
            if (error && error->empty())
                *error = "jojodiff: flush destination stream failed";
            return false;
        }
        return true;
    }

private:
    bool FlushBuffer(std::string *error)
    {
        if (used_ == 0)
            return true;
        if (!writer_->Write(buffer_.data(), used_, error))
            return false;
        used_ = 0;
        return true;
    }

    StreamWriter *writer_ = nullptr;
    std::vector<uint8_t> buffer_;
    size_t used_ = 0;
};

bool ReadLengthBuffered(BufferedPatchReader *reader, int64_t *length, std::string *error)
{
    uint8_t prefix = 0;
    int status = reader->ReadByte(&prefix, error);
    if (status < 0)
        return false;
    if (status == 0) {
        SetError(error, "jojodiff: truncated length prefix");
        return false;
    }

    if (prefix < 252u) {
        *length = static_cast<int64_t>(prefix) + 1;
        return true;
    }

    if (prefix == 252u) {
        uint8_t x = 0;
        status = reader->ReadByte(&x, error);
        if (status < 0)
            return false;
        if (status == 0) {
            SetError(error, "jojodiff: truncated 1-byte length");
            return false;
        }
        *length = 253 + static_cast<int64_t>(x);
        return true;
    }

    if (prefix == 253u) {
        uint8_t buf[2];
        if (!reader->ReadExact(buf, sizeof(buf), "2-byte", error))
            return false;
        uint16_t value = static_cast<uint16_t>((static_cast<uint16_t>(buf[0]) << 8) | buf[1]);
        *length = static_cast<int64_t>(value);
        return true;
    }

    if (prefix == 254u) {
        uint8_t buf[4];
        if (!reader->ReadExact(buf, sizeof(buf), "4-byte", error))
            return false;
        uint32_t value = (static_cast<uint32_t>(buf[0]) << 24) |
                         (static_cast<uint32_t>(buf[1]) << 16) |
                         (static_cast<uint32_t>(buf[2]) << 8) |
                         static_cast<uint32_t>(buf[3]);
        *length = static_cast<int64_t>(value);
        return true;
    }

    uint8_t buf[8];
    if (!reader->ReadExact(buf, sizeof(buf), "8-byte", error))
        return false;
    uint64_t value = 0;
    for (int i = 0; i < 8; i++)
        value = (value << 8) | buf[i];
    if (value > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
        SetError(error, "jojodiff: 8-byte length overflows int64");
        return false;
    }
    *length = static_cast<int64_t>(value);
    return true;
}

bool SeekRelative(RandomReader *src, int64_t delta, std::string *error)
{
    if (delta == 0)
        return true;
    int64_t pos = 0;
    if (!src->Seek(delta, SeekOrigin::Current, &pos, error)) {
        if (error && error->empty())
            *error = "jojodiff: seek source by " + std::to_string(delta) + " failed";
        return false;
    }
    if (pos < 0) {
        SetError(error, "jojodiff: seek produced negative source offset " + std::to_string(pos));
        return false;
    }
    return true;
}

bool CopyExactFromSource(RandomReader *src, BufferedOutputWriter *dst, int64_t count,
                         std::vector<uint8_t> *scratch, std::string *error)
{
    int64_t copied = 0;
    while (copied < count) {
        int64_t remaining = count - copied;
        size_t chunk = static_cast<size_t>(
            std::min<int64_t>(remaining, static_cast<int64_t>(scratch->size())));
        size_t got = 0;
        if (!src->Read(scratch->data(), chunk, &got, error))
            return false;
        if (got == 0) {
            SetError(error, "jojodiff: source truncated during EQL (" + std::to_string(copied) +
                                " of " + std::to_string(count) + " bytes)");
            return false;
        }
        if (!dst->Write(scratch->data(), got, error))
            return false;
        copied += static_cast<int64_t>(got);
    }
    return true;
}

}  // namespace

MemoryReader::MemoryReader(const uint8_t *data, size_t size) : data_(data), size_(size) {}

MemoryReader::MemoryReader(std::vector<uint8_t> owned)
    : owned_(std::move(owned)), data_(owned_.data()), size_(owned_.size())
{
}

bool MemoryReader::Read(uint8_t *dst, size_t maxBytes, size_t *bytesRead, std::string *error)
{
    (void)error;
    if (pos_ >= size_ || maxBytes == 0) {
        *bytesRead = 0;
        return true;
    }
    size_t take = std::min(maxBytes, size_ - pos_);
    std::memcpy(dst, data_ + pos_, take);
    pos_ += take;
    *bytesRead = take;
    return true;
}

MemoryRandomReader::MemoryRandomReader(const uint8_t *data, size_t size)
    : data_(data),
      size_(size > static_cast<size_t>(std::numeric_limits<int64_t>::max())
                ? std::numeric_limits<int64_t>::max()
                : static_cast<int64_t>(size))
{
}

bool MemoryRandomReader::Read(uint8_t *dst, size_t maxBytes, size_t *bytesRead, std::string *error)
{
    (void)error;
    if (pos_ >= size_ || maxBytes == 0) {
        *bytesRead = 0;
        return true;
    }
    int64_t avail = size_ - pos_;
    size_t take = static_cast<size_t>(
        std::min<uint64_t>(static_cast<uint64_t>(maxBytes), static_cast<uint64_t>(avail)));
    std::memcpy(dst, data_ + pos_, take);
    pos_ += static_cast<int64_t>(take);
    *bytesRead = take;
    return true;
}

bool MemoryRandomReader::Seek(int64_t offset, SeekOrigin origin, int64_t *newPos, std::string *error)
{
    int64_t base = 0;
    switch (origin) {
    case SeekOrigin::Start:
        base = 0;
        break;
    case SeekOrigin::Current:
        base = pos_;
        break;
    case SeekOrigin::End:
        base = size_;
        break;
    }
    if (offset > 0 && base > std::numeric_limits<int64_t>::max() - offset) {
        SetError(error, "jojodiff: source seek offset overflows int64");
        return false;
    }
    if (offset < 0 && offset < -base) {
        SetError(error, "jojodiff: seek produced negative source offset");
        return false;
    }
    pos_ = base + offset;
    if (newPos)
        *newPos = pos_;
    return true;
}

VectorWriter::VectorWriter(std::vector<uint8_t> *out) : out_(out) {}

bool VectorWriter::Write(const uint8_t *src, size_t bytes, std::string *error)
{
    if (!out_) {
        SetError(error, "jojodiff: null vector writer target");
        return false;
    }
    if (bytes > 0)
        out_->insert(out_->end(), src, src + bytes);
    return true;
}

FileReader::~FileReader()
{
    Close();
}

bool FileReader::Open(const std::string &path, std::string *error)
{
    Close();
    file_ = PathUtil::OpenFileUtf8(path, "rb");
    if (!file_) {
        const int err = errno;
        SetError(error, "jojodiff: open " + path + ": " + std::generic_category().message(err));
        return false;
    }
#ifndef _WIN32
    struct stat st {};
    if (fstat(fileno(file_), &st) != 0) {
        const int err = errno;
        Close();
        SetError(error, "jojodiff: stat " + path + ": " + std::generic_category().message(err));
        return false;
    }
    if (S_ISDIR(st.st_mode)) {
        Close();
        SetError(error, "jojodiff: open " + path + ": " + std::generic_category().message(EISDIR));
        return false;
    }
#endif
    path_ = path;
    return true;
}

void FileReader::Close()
{
    if (file_) {
        std::fclose(file_);
        file_ = nullptr;
    }
    path_.clear();
}

bool FileReader::Read(uint8_t *dst, size_t maxBytes, size_t *bytesRead, std::string *error)
{
    if (!file_) {
        SetError(error, "jojodiff: read from closed file");
        return false;
    }
    if (maxBytes == 0) {
        *bytesRead = 0;
        return true;
    }
    errno = 0;
    size_t got = std::fread(dst, 1, maxBytes, file_);
    if (got < maxBytes && std::ferror(file_)) {
        const int err = errno;
        SetError(error, "jojodiff: read " + path_ + ": " + std::generic_category().message(err));
        return false;
    }
    *bytesRead = got;
    return true;
}

FileRandomReader::~FileRandomReader()
{
    Close();
}

bool FileRandomReader::Open(const std::string &path, std::string *error)
{
    Close();
    file_ = PathUtil::OpenFileUtf8(path, "rb");
    if (!file_) {
        const int err = errno;
        SetError(error, "jojodiff: open " + path + ": " + std::generic_category().message(err));
        return false;
    }
#ifndef _WIN32
    struct stat st {};
    if (fstat(fileno(file_), &st) != 0) {
        const int err = errno;
        Close();
        SetError(error, "jojodiff: stat " + path + ": " + std::generic_category().message(err));
        return false;
    }
    if (S_ISDIR(st.st_mode)) {
        Close();
        SetError(error, "jojodiff: open " + path + ": " + std::generic_category().message(EISDIR));
        return false;
    }
#endif
    errno = 0;
    if (!SeekFile64(file_, 0, SEEK_END)) {
        const int err = errno;
        SetError(error, "jojodiff: seek end of " + path + ": " + std::generic_category().message(err));
        Close();
        return false;
    }
    errno = 0;
    int64_t endPos = TellFile64(file_);
    if (endPos < 0) {
        const int err = errno;
        SetError(error, "jojodiff: tell size of " + path + ": " + std::generic_category().message(err));
        Close();
        return false;
    }
    errno = 0;
    if (!SeekFile64(file_, 0, SEEK_SET)) {
        const int err = errno;
        SetError(error, "jojodiff: rewind " + path + ": " + std::generic_category().message(err));
        Close();
        return false;
    }
    path_ = path;
    size_ = endPos;
    pos_ = 0;
    return true;
}

void FileRandomReader::Close()
{
    if (file_) {
        std::fclose(file_);
        file_ = nullptr;
    }
    path_.clear();
    size_ = 0;
    pos_ = 0;
}

bool FileRandomReader::Read(uint8_t *dst, size_t maxBytes, size_t *bytesRead, std::string *error)
{
    if (!file_) {
        SetError(error, "jojodiff: read from closed source file");
        return false;
    }
    if (maxBytes == 0 || pos_ >= size_) {
        *bytesRead = 0;
        return true;
    }
    errno = 0;
    size_t got = std::fread(dst, 1, maxBytes, file_);
    if (got < maxBytes && std::ferror(file_)) {
        const int err = errno;
        SetError(error, "jojodiff: read " + path_ + ": " + std::generic_category().message(err));
        return false;
    }
    pos_ += static_cast<int64_t>(got);
    *bytesRead = got;
    return true;
}

bool FileRandomReader::Seek(int64_t offset, SeekOrigin origin, int64_t *newPos, std::string *error)
{
    if (!file_) {
        SetError(error, "jojodiff: seek on closed source file");
        return false;
    }
    int64_t base = 0;
    switch (origin) {
    case SeekOrigin::Start:
        base = 0;
        break;
    case SeekOrigin::Current:
        base = pos_;
        break;
    case SeekOrigin::End:
        base = size_;
        break;
    }
    if (offset > 0 && base > std::numeric_limits<int64_t>::max() - offset) {
        SetError(error, "jojodiff: source seek offset overflows int64");
        return false;
    }
    if (offset < 0 && offset < -base) {
        SetError(error, "jojodiff: seek produced negative source offset");
        return false;
    }
    int64_t target = base + offset;
    std::clearerr(file_);
    errno = 0;
    if (!SeekFile64(file_, target, SEEK_SET)) {
        const int err = errno;
        SetError(error, "jojodiff: seek " + path_ + ": " + std::generic_category().message(err));
        return false;
    }
    pos_ = target;
    if (newPos)
        *newPos = pos_;
    return true;
}

FileWriter::~FileWriter()
{
    if (file_) {
        std::fclose(file_);
        file_ = nullptr;
    }
}

bool FileWriter::Open(const std::string &path, std::string *error)
{
    if (file_) {
        std::fclose(file_);
        file_ = nullptr;
    }
    file_ = PathUtil::OpenFileUtf8(path, "wb");
    if (!file_) {
        const int err = errno;
        SetError(error, "jojodiff: create " + path + ": " + std::generic_category().message(err));
        return false;
    }
    path_ = path;
    return true;
}

bool FileWriter::Close(std::string *error)
{
    if (!file_)
        return true;
    errno = 0;
    int rc = std::fclose(file_);
    file_ = nullptr;
    if (rc != 0) {
        const int err = errno;
        SetError(error, "jojodiff: close " + path_ + ": " + std::generic_category().message(err));
        return false;
    }
    return true;
}

bool FileWriter::Write(const uint8_t *src, size_t bytes, std::string *error)
{
    if (!file_) {
        SetError(error, "jojodiff: write to closed file");
        return false;
    }
    if (bytes == 0)
        return true;
    errno = 0;
    size_t written = std::fwrite(src, 1, bytes, file_);
    if (written != bytes) {
        const int err = errno;
        SetError(error, "jojodiff: write " + path_ + ": " + std::generic_category().message(err));
        return false;
    }
    return true;
}

bool FileWriter::Flush(std::string *error)
{
    if (!file_)
        return true;
    errno = 0;
    if (std::fflush(file_) != 0) {
        const int err = errno;
        SetError(error, "jojodiff: flush " + path_ + ": " + std::generic_category().message(err));
        return false;
    }
    return true;
}

bool ReadLength(SequentialReader *reader, int64_t *length, std::string *error)
{
    if (!reader || !length) {
        SetError(error, "jojodiff: reader and length pointer must be non-null");
        return false;
    }
    // Avoid over-reading past the length encoding by reading directly without prefetching.
    auto readOne = [&](uint8_t *out, const char *eofMsg) -> bool {
        size_t got = 0;
        if (!reader->Read(out, 1, &got, error))
            return false;
        if (got == 0) {
            SetError(error, eofMsg);
            return false;
        }
        return true;
    };
    auto readExact = [&](uint8_t *dst, size_t count, const char *label) -> bool {
        size_t done = 0;
        while (done < count) {
            size_t got = 0;
            if (!reader->Read(dst + done, count - done, &got, error))
                return false;
            if (got == 0) {
                SetError(error, std::string("jojodiff: truncated ") + label + " length");
                return false;
            }
            done += got;
        }
        return true;
    };

    uint8_t prefix = 0;
    if (!readOne(&prefix, "jojodiff: truncated length prefix"))
        return false;
    if (prefix < 252u) {
        *length = static_cast<int64_t>(prefix) + 1;
        return true;
    }
    if (prefix == 252u) {
        uint8_t x = 0;
        if (!readOne(&x, "jojodiff: truncated 1-byte length"))
            return false;
        *length = 253 + static_cast<int64_t>(x);
        return true;
    }
    if (prefix == 253u) {
        uint8_t buf[2];
        if (!readExact(buf, sizeof(buf), "2-byte"))
            return false;
        *length = static_cast<int64_t>((static_cast<uint16_t>(buf[0]) << 8) | buf[1]);
        return true;
    }
    if (prefix == 254u) {
        uint8_t buf[4];
        if (!readExact(buf, sizeof(buf), "4-byte"))
            return false;
        uint32_t value = (static_cast<uint32_t>(buf[0]) << 24) |
                         (static_cast<uint32_t>(buf[1]) << 16) |
                         (static_cast<uint32_t>(buf[2]) << 8) |
                         static_cast<uint32_t>(buf[3]);
        *length = static_cast<int64_t>(value);
        return true;
    }
    uint8_t buf[8];
    if (!readExact(buf, sizeof(buf), "8-byte"))
        return false;
    uint64_t value = 0;
    for (int i = 0; i < 8; i++)
        value = (value << 8) | buf[i];
    if (value > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
        SetError(error, "jojodiff: 8-byte length overflows int64");
        return false;
    }
    *length = static_cast<int64_t>(value);
    return true;
}

bool Apply(RandomReader *src, SequentialReader *patch, StreamWriter *dst, std::string *error)
{
    if (!src || !patch || !dst) {
        SetError(error, "jojodiff: source, patch, and destination streams must be non-null");
        return false;
    }

    int64_t startPos = 0;
    if (!src->Seek(0, SeekOrigin::Start, &startPos, error)) {
        if (error && error->empty())
            *error = "jojodiff: seek source start failed";
        return false;
    }

    BufferedPatchReader br(patch);
    BufferedOutputWriter bw(dst);
    std::vector<uint8_t> copyScratch(IO_BUFFER_SIZE);

    StreamMode mode = StreamMode::None;
    int64_t modSkip = 0;

    auto emit = [&](uint8_t b) -> bool {
        if (mode == StreamMode::MOD) {
            if (!bw.WriteByte(b, error))
                return false;
            if (modSkip == std::numeric_limits<int64_t>::max()) {
                SetError(error, "jojodiff: MOD skip counter overflows int64");
                return false;
            }
            modSkip++;
        } else if (mode == StreamMode::INS) {
            if (!bw.WriteByte(b, error))
                return false;
        }
        return true;
    };

    for (;;) {
        uint8_t b = 0;
        int status = br.ReadByte(&b, error);
        if (status < 0)
            return false;
        if (status == 0)
            break;

        if (b != OP_ESC) {
            if (!emit(b))
                return false;
            continue;
        }

        uint8_t op = 0;
        status = br.ReadByte(&op, error);
        if (status < 0)
            return false;
        if (status == 0)
            break;

        switch (op) {
        case OP_MOD:
            mode = StreamMode::MOD;
            break;

        case OP_INS:
            mode = StreamMode::INS;
            break;

        case OP_DEL: {
            int64_t n = 0;
            if (!ReadLengthBuffered(&br, &n, error))
                return false;
            if (modSkip > std::numeric_limits<int64_t>::max() - n) {
                SetError(error, "jojodiff: DEL seek offset overflows int64");
                return false;
            }
            if (!SeekRelative(src, modSkip + n, error))
                return false;
            modSkip = 0;
            mode = StreamMode::DEL;
            break;
        }

        case OP_EQL: {
            int64_t n = 0;
            if (!ReadLengthBuffered(&br, &n, error))
                return false;
            if (modSkip > 0) {
                if (!SeekRelative(src, modSkip, error))
                    return false;
                modSkip = 0;
            }
            if (n > 0) {
                if (!CopyExactFromSource(src, &bw, n, &copyScratch, error))
                    return false;
            }
            mode = StreamMode::EQL;
            break;
        }

        case OP_BKT: {
            int64_t n = 0;
            if (!ReadLengthBuffered(&br, &n, error))
                return false;
            // Apply deferred MOD skips before rewinding by the backtrack distance.
            if (!SeekRelative(src, modSkip - n, error))
                return false;
            modSkip = 0;
            mode = StreamMode::BKT;
            break;
        }

        case OP_ESC:
            if (!emit(OP_ESC))
                return false;
            break;

        default:
            if (!emit(OP_ESC) || !emit(op))
                return false;
            break;
        }
    }

    return bw.Flush(error);
}

bool ApplyMemory(const uint8_t *src, size_t srcSize, const uint8_t *patch, size_t patchSize,
                 std::vector<uint8_t> *dst, std::string *error)
{
    if (!dst) {
        SetError(error, "jojodiff: destination buffer must be non-null");
        return false;
    }
    if (srcSize > static_cast<size_t>(std::numeric_limits<int64_t>::max())) {
        SetError(error, "jojodiff: source buffer size exceeds int64");
        return false;
    }
    dst->clear();
    MemoryRandomReader srcReader(src, srcSize);
    MemoryReader patchReader(patch, patchSize);
    VectorWriter writer(dst);
    return Apply(&srcReader, &patchReader, &writer, error);
}

}  // namespace JojoDiff
