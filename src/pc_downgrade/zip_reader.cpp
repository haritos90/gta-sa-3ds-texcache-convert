#ifndef _WIN32
#ifndef _FILE_OFFSET_BITS
#define _FILE_OFFSET_BITS 64
#endif
#endif

#include "zip_reader.h"
#include "utf8_path.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <limits>
#include <system_error>
#include <utility>

#ifndef _WIN32
#include <sys/stat.h>
#include <sys/types.h>
#endif

namespace ZipReader {

namespace {

constexpr uint32_t SIG_LFH = 0x04034B50u;
constexpr uint32_t SIG_CDH = 0x02014B50u;
constexpr uint32_t SIG_EOCD = 0x06054B50u;
constexpr uint32_t SIG_ZIP64_EOCD = 0x06064B50u;
constexpr uint32_t SIG_ZIP64_LOCATOR = 0x07064B50u;

constexpr size_t EOCD_MIN_SIZE = 22u;
constexpr size_t EOCD_MAX_COMMENT = 65535u;
constexpr size_t ZIP64_LOCATOR_SIZE = 20u;
constexpr size_t ZIP64_EOCD_MIN_SIZE = 56u;
constexpr size_t CDH_MIN_SIZE = 46u;
constexpr size_t LFH_MIN_SIZE = 30u;

constexpr size_t WINDOW_SIZE = 32768u;
constexpr size_t WINDOW_MASK = WINDOW_SIZE - 1u;
constexpr size_t INFLATE_IN_BUF_SIZE = 32768u;

constexpr int MAX_HUFF_BITS = 15;
constexpr int FAST_HUFF_BITS = 9;
constexpr size_t FAST_HUFF_SIZE = 1u << FAST_HUFF_BITS;

void SetError(std::string *error, const std::string &message)
{
    if (error)
        *error = message;
}

uint16_t ReadLe16(const uint8_t *p)
{
    return static_cast<uint16_t>(static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8));
}

uint32_t ReadLe32(const uint8_t *p)
{
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t ReadLe64(const uint8_t *p)
{
    return static_cast<uint64_t>(ReadLe32(p)) | (static_cast<uint64_t>(ReadLe32(p + 4)) << 32);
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

const std::array<uint32_t, 256> &Crc32Table()
{
    static const std::array<uint32_t, 256> table = []() {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256u; i++) {
            uint32_t c = i;
            for (int bit = 0; bit < 8; bit++)
                c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            t[i] = c;
        }
        return t;
    }();
    return table;
}

class BoundedSource {
public:
    virtual ~BoundedSource() = default;
    virtual bool Read(uint8_t *dst, size_t maxBytes, size_t *bytesRead, std::string *error) = 0;
};

class MemoryBoundedSource final : public BoundedSource {
public:
    MemoryBoundedSource(std::shared_ptr<const std::vector<uint8_t>> buffer, uint64_t offset, uint64_t length)
        : owned_(std::move(buffer)), raw_(owned_ ? owned_->data() : nullptr), offset_(offset), remaining_(length)
    {
    }

    MemoryBoundedSource(const uint8_t *data, uint64_t offset, uint64_t length)
        : raw_(data), offset_(offset), remaining_(length)
    {
    }

    bool Read(uint8_t *dst, size_t maxBytes, size_t *bytesRead, std::string *error) override
    {
        (void)error;
        if (remaining_ == 0 || maxBytes == 0) {
            *bytesRead = 0;
            return true;
        }
        size_t take = static_cast<size_t>(std::min<uint64_t>(remaining_, maxBytes));
        std::memcpy(dst, raw_ + offset_, take);
        offset_ += take;
        remaining_ -= take;
        *bytesRead = take;
        return true;
    }

private:
    std::shared_ptr<const std::vector<uint8_t>> owned_;
    const uint8_t *raw_ = nullptr;
    uint64_t offset_ = 0;
    uint64_t remaining_ = 0;
};

class FileBoundedSource final : public BoundedSource {
public:
    FileBoundedSource(FILE *file, std::string path, uint64_t length)
        : file_(file), path_(std::move(path)), remaining_(length)
    {
    }

    ~FileBoundedSource() override
    {
        if (file_) {
            std::fclose(file_);
            file_ = nullptr;
        }
    }

    bool Read(uint8_t *dst, size_t maxBytes, size_t *bytesRead, std::string *error) override
    {
        if (!file_) {
            SetError(error, "zip: read from closed archive stream");
            return false;
        }
        if (remaining_ == 0 || maxBytes == 0) {
            *bytesRead = 0;
            return true;
        }
        size_t want = static_cast<size_t>(std::min<uint64_t>(remaining_, maxBytes));
        errno = 0;
        size_t got = std::fread(dst, 1, want, file_);
        if (got < want && std::ferror(file_)) {
            const int err = errno;
            SetError(error, "zip: read " + path_ + ": " + std::generic_category().message(err));
            return false;
        }
        if (got == 0) {
            SetError(error, "zip: unexpected EOF reading entry from " + path_);
            return false;
        }
        remaining_ -= got;
        *bytesRead = got;
        return true;
    }

private:
    FILE *file_ = nullptr;
    std::string path_;
    uint64_t remaining_ = 0;
};

class StoreEntryStream final : public EntryStream {
public:
    StoreEntryStream(std::unique_ptr<BoundedSource> source, uint64_t expectedSize, uint32_t expectedCrc)
        : source_(std::move(source)), expectedSize_(expectedSize), expectedCrc_(expectedCrc)
    {
    }

    bool Read(uint8_t *dst, size_t maxBytes, size_t *bytesRead, std::string *error) override
    {
        if (failed_) {
            SetError(error, savedError_);
            return false;
        }
        if (done_) {
            *bytesRead = 0;
            return true;
        }
        if (maxBytes == 0) {
            *bytesRead = 0;
            return true;
        }

        size_t got = 0;
        if (!source_->Read(dst, maxBytes, &got, error)) {
            Fail(error ? *error : "zip: read stored entry failed");
            return false;
        }
        if (got > 0) {
            crc_ = UpdateCrc32(crc_, dst, got);
            totalOut_ += got;
            if (totalOut_ > expectedSize_) {
                Fail("zip: stored entry exceeds declared uncompressed size");
                SetError(error, savedError_);
                return false;
            }
            *bytesRead = got;
            return true;
        }

        if (totalOut_ != expectedSize_) {
            Fail("zip: stored entry truncated before expected size");
            SetError(error, savedError_);
            return false;
        }
        if (crc_ != expectedCrc_) {
            Fail("zip: CRC-32 mismatch on stored entry");
            SetError(error, savedError_);
            return false;
        }
        done_ = true;
        *bytesRead = 0;
        return true;
    }

private:
    void Fail(const std::string &msg)
    {
        failed_ = true;
        savedError_ = msg;
    }

    std::unique_ptr<BoundedSource> source_;
    uint64_t expectedSize_ = 0;
    uint32_t expectedCrc_ = 0;
    uint64_t totalOut_ = 0;
    uint32_t crc_ = 0;
    bool done_ = false;
    bool failed_ = false;
    std::string savedError_;
};

class BitReader {
public:
    explicit BitReader(std::unique_ptr<BoundedSource> source)
        : source_(std::move(source)), inBuf_(INFLATE_IN_BUF_SIZE)
    {
    }

    void RefillBits()
    {
        while (bitCount_ <= 56 && !eof_ && !hasError_) {
            if (inPos_ == inLen_) {
                size_t got = 0;
                if (!source_->Read(inBuf_.data(), inBuf_.size(), &got, &error_)) {
                    hasError_ = true;
                    if (error_.empty())
                        error_ = "zip: failed reading compressed deflate stream";
                    return;
                }
                inPos_ = 0;
                inLen_ = got;
                if (inLen_ == 0) {
                    eof_ = true;
                    return;
                }
            }
            bitBuf_ |= static_cast<uint64_t>(inBuf_[inPos_++]) << bitCount_;
            bitCount_ += 8;
        }
    }

    bool EnsureBits(int count, std::string *error)
    {
        if (bitCount_ < count)
            RefillBits();
        if (hasError_) {
            SetError(error, error_);
            return false;
        }
        if (bitCount_ < count) {
            SetError(error, "zip: truncated deflate bit stream");
            return false;
        }
        return true;
    }

    bool ReadBits(int count, uint32_t *out, std::string *error)
    {
        if (count == 0) {
            *out = 0;
            return true;
        }
        if (!EnsureBits(count, error))
            return false;
        *out = static_cast<uint32_t>(bitBuf_ & ((uint64_t(1) << count) - 1u));
        ConsumeBits(count);
        return true;
    }

    uint64_t PeekRaw() const { return bitBuf_; }
    int BitCount() const { return bitCount_; }
    bool HasError() const { return hasError_; }
    const std::string &Error() const { return error_; }

    void ConsumeBits(int count)
    {
        bitBuf_ >>= count;
        bitCount_ -= count;
    }

    void AlignToByte()
    {
        int discard = bitCount_ & 7;
        if (discard > 0)
            ConsumeBits(discard);
    }

    // Reads byte-aligned raw bytes, draining buffered bytes from bitBuf_ first.
    bool ReadAlignedBytes(uint8_t *dst, size_t count, std::string *error)
    {
        if (hasError_) {
            SetError(error, error_.empty() ? "zip: read deflate stored block failed" : error_);
            return false;
        }
        size_t done = 0;
        while (done < count && bitCount_ >= 8) {
            dst[done++] = static_cast<uint8_t>(bitBuf_ & 0xFFu);
            ConsumeBits(8);
        }
        while (done < count) {
            if (inPos_ == inLen_) {
                if (eof_) {
                    SetError(error, "zip: truncated deflate stored block");
                    return false;
                }
                size_t got = 0;
                if (!source_->Read(inBuf_.data(), inBuf_.size(), &got, &error_)) {
                    hasError_ = true;
                    SetError(error, error_.empty() ? "zip: read deflate stored block failed" : error_);
                    return false;
                }
                inPos_ = 0;
                inLen_ = got;
                if (inLen_ == 0) {
                    eof_ = true;
                    SetError(error, "zip: truncated deflate stored block");
                    return false;
                }
            }
            size_t take = std::min(inLen_ - inPos_, count - done);
            std::memcpy(dst + done, inBuf_.data() + inPos_, take);
            inPos_ += take;
            done += take;
        }
        return true;
    }

private:
    std::unique_ptr<BoundedSource> source_;
    std::vector<uint8_t> inBuf_;
    size_t inPos_ = 0;
    size_t inLen_ = 0;
    uint64_t bitBuf_ = 0;
    int bitCount_ = 0;
    bool eof_ = false;
    bool hasError_ = false;
    std::string error_;
};

uint32_t ReverseBits(uint32_t code, int bits)
{
    uint32_t out = 0;
    for (int i = 0; i < bits; i++) {
        out = (out << 1) | (code & 1u);
        code >>= 1;
    }
    return out;
}

class HuffmanTable {
public:
    bool Build(const uint8_t *lengths, int numSymbols, int maxAllowedBits, bool allowEmpty)
    {
        count_.fill(0);
        firstCode_.fill(0);
        firstSymbol_.fill(0);
        fast_.fill(0);
        maxLen_ = 0;
        empty_ = true;

        int total = 0;
        for (int sym = 0; sym < numSymbols; sym++) {
            uint8_t len = lengths[sym];
            if (len > maxAllowedBits)
                return false;
            if (len > 0) {
                count_[len]++;
                if (len > maxLen_)
                    maxLen_ = len;
                total++;
            }
        }

        if (total == 0)
            return allowEmpty;

        int left = 1;
        for (int len = 1; len <= maxAllowedBits; len++) {
            left = (left << 1) - static_cast<int>(count_[len]);
            if (left < 0)
                return false;
        }
        if (left > 0 && !(total == 1 && count_[1] == 1))
            return false;

        int code = 0;
        int symOff = 0;
        for (int len = 1; len <= MAX_HUFF_BITS; len++) {
            code = (code + static_cast<int>(count_[len - 1])) << 1;
            firstCode_[len] = code;
            firstSymbol_[len] = symOff;
            symOff += static_cast<int>(count_[len]);
        }

        std::array<int, MAX_HUFF_BITS + 1> nextOff = firstSymbol_;
        for (int sym = 0; sym < numSymbols; sym++) {
            uint8_t len = lengths[sym];
            if (len > 0)
                symbols_[static_cast<size_t>(nextOff[len]++)] = static_cast<uint16_t>(sym);
        }

        int fastMax = std::min(maxLen_, FAST_HUFF_BITS);
        for (int len = 1; len <= fastMax; len++) {
            int count = static_cast<int>(count_[len]);
            uint32_t step = 1u << len;
            for (int i = 0; i < count; i++) {
                uint32_t msbCode = static_cast<uint32_t>(firstCode_[len] + i);
                uint32_t rev = ReverseBits(msbCode, len);
                uint16_t sym = symbols_[static_cast<size_t>(firstSymbol_[len] + i)];
                uint16_t packed = static_cast<uint16_t>((static_cast<uint16_t>(len) << 10) | sym);
                for (uint32_t idx = rev; idx < FAST_HUFF_SIZE; idx += step)
                    fast_[idx] = packed;
            }
        }

        empty_ = false;
        return true;
    }

    bool Decode(BitReader *br, uint16_t *outSymbol, std::string *error) const
    {
        if (empty_) {
            SetError(error, "zip: deflate referenced an empty Huffman table");
            return false;
        }
        if (br->BitCount() < FAST_HUFF_BITS)
            br->RefillBits();
        if (br->HasError()) {
            SetError(error, br->Error());
            return false;
        }
        if (br->BitCount() > 0) {
            uint16_t entry = fast_[static_cast<size_t>(br->PeekRaw() & (FAST_HUFF_SIZE - 1u))];
            int len = entry >> 10;
            if (len > 0) {
                if (len <= br->BitCount()) {
                    br->ConsumeBits(len);
                    *outSymbol = static_cast<uint16_t>(entry & 0x3FFu);
                    return true;
                }
                SetError(error, "zip: truncated deflate Huffman code");
                return false;
            }
        }

        int code = 0;
        for (int len = 1; len <= maxLen_; len++) {
            uint32_t bit = 0;
            if (!br->ReadBits(1, &bit, error))
                return false;
            code = (code << 1) | static_cast<int>(bit);
            int idx = code - firstCode_[len];
            if (idx >= 0 && idx < static_cast<int>(count_[len])) {
                *outSymbol = symbols_[static_cast<size_t>(firstSymbol_[len] + idx)];
                return true;
            }
        }
        SetError(error, "zip: invalid deflate Huffman code");
        return false;
    }

private:
    std::array<uint16_t, MAX_HUFF_BITS + 1> count_{};
    std::array<int, MAX_HUFF_BITS + 1> firstCode_{};
    std::array<int, MAX_HUFF_BITS + 1> firstSymbol_{};
    std::array<uint16_t, 288> symbols_{};
    std::array<uint16_t, FAST_HUFF_SIZE> fast_{};
    int maxLen_ = 0;
    bool empty_ = true;
};

const HuffmanTable &FixedLitLenTable()
{
    static const HuffmanTable table = []() {
        uint8_t lengths[288];
        for (int i = 0; i <= 143; i++)
            lengths[i] = 8;
        for (int i = 144; i <= 255; i++)
            lengths[i] = 9;
        for (int i = 256; i <= 279; i++)
            lengths[i] = 7;
        for (int i = 280; i <= 287; i++)
            lengths[i] = 8;
        HuffmanTable t;
        t.Build(lengths, 288, MAX_HUFF_BITS, false);
        return t;
    }();
    return table;
}

const HuffmanTable &FixedDistTable()
{
    static const HuffmanTable table = []() {
        uint8_t lengths[32];
        for (int i = 0; i < 32; i++)
            lengths[i] = 5;
        HuffmanTable t;
        t.Build(lengths, 32, MAX_HUFF_BITS, false);
        return t;
    }();
    return table;
}

class DeflateEntryStream final : public EntryStream {
public:
    DeflateEntryStream(std::unique_ptr<BoundedSource> source, bool verifyMeta, uint64_t expectedSize,
                       uint32_t expectedCrc)
        : br_(std::move(source)),
          verifyMeta_(verifyMeta),
          expectedSize_(expectedSize),
          expectedCrc_(expectedCrc),
          window_(WINDOW_SIZE, 0)
    {
    }

    bool Read(uint8_t *dst, size_t maxBytes, size_t *bytesRead, std::string *error) override
    {
        if (state_ == State::Error) {
            SetError(error, savedError_);
            return false;
        }
        if (state_ == State::Done) {
            *bytesRead = 0;
            return true;
        }
        if (maxBytes == 0) {
            *bytesRead = 0;
            return true;
        }

        size_t outPos = 0;
        while (outPos < maxBytes && state_ != State::Done) {
            switch (state_) {
            case State::BlockHeader: {
                uint32_t header = 0;
                if (!br_.ReadBits(3, &header, error)) {
                    Fail(error ? *error : "zip: truncated deflate block header");
                    return false;
                }
                bfinal_ = (header & 1u) != 0;
                uint32_t btype = (header >> 1) & 3u;
                if (btype == 0u) {
                    br_.AlignToByte();
                    uint8_t lenBuf[4];
                    if (!br_.ReadAlignedBytes(lenBuf, sizeof(lenBuf), error)) {
                        Fail(error ? *error : "zip: truncated deflate stored block length");
                        return false;
                    }
                    uint16_t len = ReadLe16(lenBuf);
                    uint16_t nlen = ReadLe16(lenBuf + 2);
                    if (static_cast<uint16_t>(len ^ nlen) != 0xFFFFu) {
                        Fail("zip: corrupt deflate stored block length complement");
                        SetError(error, savedError_);
                        return false;
                    }
                    storedRemaining_ = len;
                    if (storedRemaining_ == 0) {
                        state_ = bfinal_ ? State::VerifyEof : State::BlockHeader;
                    } else {
                        state_ = State::StoredCopy;
                    }
                } else if (btype == 1u) {
                    activeLitLen_ = &FixedLitLenTable();
                    activeDist_ = &FixedDistTable();
                    state_ = State::HuffmanSymbol;
                } else if (btype == 2u) {
                    if (!ParseDynamicTables(error)) {
                        Fail(error ? *error : "zip: invalid deflate dynamic Huffman tables");
                        return false;
                    }
                    activeLitLen_ = &dynLitLen_;
                    activeDist_ = &dynDist_;
                    state_ = State::HuffmanSymbol;
                } else {
                    Fail("zip: invalid deflate block type 3");
                    SetError(error, savedError_);
                    return false;
                }
                break;
            }

            case State::StoredCopy: {
                size_t take = std::min(storedRemaining_, maxBytes - outPos);
                if (!br_.ReadAlignedBytes(dst + outPos, take, error)) {
                    Fail(error ? *error : "zip: truncated deflate stored block payload");
                    return false;
                }
                for (size_t i = 0; i < take; i++) {
                    window_[winPos_] = dst[outPos + i];
                    winPos_ = (winPos_ + 1u) & WINDOW_MASK;
                }
                outPos += take;
                totalOut_ += take;
                storedRemaining_ -= take;
                if (verifyMeta_ && totalOut_ > expectedSize_) {
                    Fail("zip: deflate output exceeds declared uncompressed size");
                    SetError(error, savedError_);
                    return false;
                }
                if (storedRemaining_ == 0)
                    state_ = bfinal_ ? State::VerifyEof : State::BlockHeader;
                break;
            }

            case State::HuffmanSymbol: {
                static const uint16_t LEN_BASE[29] = {
                    3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
                    31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258,
                };
                static const uint8_t LEN_EXTRA[29] = {
                    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                    2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0,
                };
                static const uint16_t DIST_BASE[30] = {
                    1,    2,    3,    4,    5,    7,    9,    13,    17,    25,
                    33,   49,   65,   97,   129,  193,  257,  385,   513,   769,
                    1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577,
                };
                static const uint8_t DIST_EXTRA[30] = {
                    0, 0, 0, 0, 1, 1, 2, 2,  3,  3,  4,  4,  5,  5,  6,
                    6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13,
                };

                uint16_t sym = 0;
                if (!activeLitLen_->Decode(&br_, &sym, error)) {
                    Fail(error ? *error : "zip: deflate literal/length decode failed");
                    return false;
                }
                if (sym < 256u) {
                    uint8_t byte = static_cast<uint8_t>(sym);
                    dst[outPos++] = byte;
                    window_[winPos_] = byte;
                    winPos_ = (winPos_ + 1u) & WINDOW_MASK;
                    totalOut_++;
                    if (verifyMeta_ && totalOut_ > expectedSize_) {
                        Fail("zip: deflate output exceeds declared uncompressed size");
                        SetError(error, savedError_);
                        return false;
                    }
                } else if (sym == 256u) {
                    state_ = bfinal_ ? State::VerifyEof : State::BlockHeader;
                } else if (sym <= 285u) {
                    size_t lenIdx = static_cast<size_t>(sym - 257u);
                    uint32_t extra = 0;
                    if (!br_.ReadBits(LEN_EXTRA[lenIdx], &extra, error)) {
                        Fail(error ? *error : "zip: truncated deflate length extra bits");
                        return false;
                    }
                    uint32_t matchLen = static_cast<uint32_t>(LEN_BASE[lenIdx]) + extra;

                    uint16_t distSym = 0;
                    if (!activeDist_->Decode(&br_, &distSym, error)) {
                        Fail(error ? *error : "zip: deflate distance decode failed");
                        return false;
                    }
                    if (distSym >= 30u) {
                        Fail("zip: invalid deflate distance code");
                        SetError(error, savedError_);
                        return false;
                    }
                    uint32_t distExtra = 0;
                    if (!br_.ReadBits(DIST_EXTRA[distSym], &distExtra, error)) {
                        Fail(error ? *error : "zip: truncated deflate distance extra bits");
                        return false;
                    }
                    size_t dist = static_cast<size_t>(DIST_BASE[distSym]) + static_cast<size_t>(distExtra);
                    if (dist == 0 || dist > WINDOW_SIZE || dist > totalOut_) {
                        Fail("zip: deflate back-reference exceeds output history");
                        SetError(error, savedError_);
                        return false;
                    }
                    matchDist_ = dist;
                    matchRemaining_ = matchLen;
                    state_ = State::MatchCopy;
                } else {
                    Fail("zip: invalid deflate literal/length symbol");
                    SetError(error, savedError_);
                    return false;
                }
                break;
            }

            case State::MatchCopy: {
                while (outPos < maxBytes && matchRemaining_ > 0) {
                    uint8_t byte = window_[(winPos_ - matchDist_) & WINDOW_MASK];
                    dst[outPos++] = byte;
                    window_[winPos_] = byte;
                    winPos_ = (winPos_ + 1u) & WINDOW_MASK;
                    totalOut_++;
                    matchRemaining_--;
                }
                if (verifyMeta_ && totalOut_ > expectedSize_) {
                    Fail("zip: deflate output exceeds declared uncompressed size");
                    SetError(error, savedError_);
                    return false;
                }
                if (matchRemaining_ == 0)
                    state_ = State::HuffmanSymbol;
                break;
            }

            case State::VerifyEof: {
                if (outPos > 0) {
                    crc_ = UpdateCrc32(crc_, dst, outPos);
                }
                if (verifyMeta_) {
                    if (totalOut_ != expectedSize_) {
                        Fail("zip: deflate uncompressed size mismatch");
                        SetError(error, savedError_);
                        return false;
                    }
                    if (crc_ != expectedCrc_) {
                        Fail("zip: deflate CRC-32 mismatch");
                        SetError(error, savedError_);
                        return false;
                    }
                }
                state_ = State::Done;
                *bytesRead = outPos;
                return true;
            }

            case State::Done:
            case State::Error:
                break;
            }
        }

        if (outPos > 0)
            crc_ = UpdateCrc32(crc_, dst, outPos);
        *bytesRead = outPos;
        return true;
    }

private:
    enum class State {
        BlockHeader,
        StoredCopy,
        HuffmanSymbol,
        MatchCopy,
        VerifyEof,
        Done,
        Error,
    };

    void Fail(const std::string &msg)
    {
        state_ = State::Error;
        savedError_ = msg;
    }

    bool ParseDynamicTables(std::string *error)
    {
        static const uint8_t CL_ORDER[19] = {
            16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15,
        };

        uint32_t hlitBits = 0;
        uint32_t hdistBits = 0;
        uint32_t hclenBits = 0;
        if (!br_.ReadBits(5, &hlitBits, error) || !br_.ReadBits(5, &hdistBits, error) ||
            !br_.ReadBits(4, &hclenBits, error)) {
            return false;
        }
        int hlit = static_cast<int>(hlitBits) + 257;
        int hdist = static_cast<int>(hdistBits) + 1;
        int hclen = static_cast<int>(hclenBits) + 4;
        if (hlit > 286 || hdist > 32) {
            SetError(error, "zip: dynamic Huffman header counts out of range");
            return false;
        }

        uint8_t clLengths[19] = {};
        for (int i = 0; i < hclen; i++) {
            uint32_t bits = 0;
            if (!br_.ReadBits(3, &bits, error))
                return false;
            clLengths[CL_ORDER[i]] = static_cast<uint8_t>(bits);
        }

        HuffmanTable clTable;
        if (!clTable.Build(clLengths, 19, 7, false)) {
            SetError(error, "zip: invalid deflate code-length Huffman table");
            return false;
        }

        uint8_t allLengths[286 + 32] = {};
        int totalCodes = hlit + hdist;
        int idx = 0;
        while (idx < totalCodes) {
            uint16_t sym = 0;
            if (!clTable.Decode(&br_, &sym, error))
                return false;
            if (sym < 16u) {
                allLengths[idx++] = static_cast<uint8_t>(sym);
            } else if (sym == 16u) {
                if (idx == 0) {
                    SetError(error, "zip: deflate repeat-previous code with no prior length");
                    return false;
                }
                uint32_t extra = 0;
                if (!br_.ReadBits(2, &extra, error))
                    return false;
                int repeat = 3 + static_cast<int>(extra);
                if (idx + repeat > totalCodes) {
                    SetError(error, "zip: deflate code-length repeat overflows table");
                    return false;
                }
                uint8_t prev = allLengths[idx - 1];
                for (int r = 0; r < repeat; r++)
                    allLengths[idx++] = prev;
            } else if (sym == 17u) {
                uint32_t extra = 0;
                if (!br_.ReadBits(3, &extra, error))
                    return false;
                int repeat = 3 + static_cast<int>(extra);
                if (idx + repeat > totalCodes) {
                    SetError(error, "zip: deflate zero-run repeat overflows table");
                    return false;
                }
                for (int r = 0; r < repeat; r++)
                    allLengths[idx++] = 0;
            } else if (sym == 18u) {
                uint32_t extra = 0;
                if (!br_.ReadBits(7, &extra, error))
                    return false;
                int repeat = 11 + static_cast<int>(extra);
                if (idx + repeat > totalCodes) {
                    SetError(error, "zip: deflate long zero-run repeat overflows table");
                    return false;
                }
                for (int r = 0; r < repeat; r++)
                    allLengths[idx++] = 0;
            } else {
                SetError(error, "zip: invalid deflate code-length symbol");
                return false;
            }
        }

        if (allLengths[256] == 0) {
            SetError(error, "zip: deflate dynamic table missing end-of-block symbol");
            return false;
        }
        if (!dynLitLen_.Build(allLengths, hlit, MAX_HUFF_BITS, false)) {
            SetError(error, "zip: invalid deflate literal/length Huffman table");
            return false;
        }
        if (!dynDist_.Build(allLengths + hlit, hdist, MAX_HUFF_BITS, true)) {
            SetError(error, "zip: invalid deflate distance Huffman table");
            return false;
        }
        return true;
    }

    BitReader br_;
    bool verifyMeta_ = false;
    uint64_t expectedSize_ = 0;
    uint32_t expectedCrc_ = 0;
    std::vector<uint8_t> window_;
    size_t winPos_ = 0;
    uint64_t totalOut_ = 0;
    uint32_t crc_ = 0;
    bool bfinal_ = false;
    size_t storedRemaining_ = 0;
    size_t matchDist_ = 0;
    size_t matchRemaining_ = 0;
    const HuffmanTable *activeLitLen_ = nullptr;
    const HuffmanTable *activeDist_ = nullptr;
    HuffmanTable dynLitLen_;
    HuffmanTable dynDist_;
    State state_ = State::BlockHeader;
    std::string savedError_;
};

class ArchiveReaderOps {
public:
    virtual ~ArchiveReaderOps() = default;
    virtual uint64_t Size() const = 0;
    virtual bool ReadAt(uint64_t offset, uint8_t *dst, size_t count, std::string *error) const = 0;
};

class FileArchiveReaderOps final : public ArchiveReaderOps {
public:
    FileArchiveReaderOps(FILE *file, std::string path, uint64_t size)
        : file_(file), path_(std::move(path)), size_(size)
    {
    }

    uint64_t Size() const override { return size_; }

    bool ReadAt(uint64_t offset, uint8_t *dst, size_t count, std::string *error) const override
    {
        if (offset > size_ || count > size_ - offset) {
            SetError(error, "zip: out-of-bounds read in " + path_);
            return false;
        }
        if (count == 0)
            return true;
        errno = 0;
        if (!SeekFile64(file_, static_cast<int64_t>(offset), SEEK_SET)) {
            const int err = errno;
            SetError(error, "zip: seek " + path_ + ": " + std::generic_category().message(err));
            return false;
        }
        errno = 0;
        size_t got = std::fread(dst, 1, count, file_);
        if (got != count) {
            SetError(error, "zip: short read from " + path_);
            return false;
        }
        return true;
    }

private:
    FILE *file_ = nullptr;
    std::string path_;
    uint64_t size_ = 0;
};

class MemoryArchiveReaderOps final : public ArchiveReaderOps {
public:
    MemoryArchiveReaderOps(const uint8_t *data, uint64_t size) : data_(data), size_(size) {}

    uint64_t Size() const override { return size_; }

    bool ReadAt(uint64_t offset, uint8_t *dst, size_t count, std::string *error) const override
    {
        if (offset > size_ || count > size_ - offset) {
            SetError(error, "zip: out-of-bounds read in memory archive");
            return false;
        }
        if (count > 0)
            std::memcpy(dst, data_ + offset, count);
        return true;
    }

private:
    const uint8_t *data_ = nullptr;
    uint64_t size_ = 0;
};

bool ParseZip64Extra(const uint8_t *extra, size_t extraLen, Entry *entry, uint32_t *diskStart)
{
    size_t pos = 0;
    while (pos + 4u <= extraLen) {
        uint16_t headerId = ReadLe16(extra + pos);
        uint16_t dataSize = ReadLe16(extra + pos + 2u);
        pos += 4u;
        if (dataSize > extraLen - pos)
            return false;
        if (headerId == 0x0001u) {
            size_t fieldPos = pos;
            size_t fieldEnd = pos + dataSize;
            if (entry->uncompressedSize == 0xFFFFFFFFu) {
                if (fieldEnd - fieldPos < 8u)
                    return false;
                entry->uncompressedSize = ReadLe64(extra + fieldPos);
                fieldPos += 8u;
            }
            if (entry->compressedSize == 0xFFFFFFFFu) {
                if (fieldEnd - fieldPos < 8u)
                    return false;
                entry->compressedSize = ReadLe64(extra + fieldPos);
                fieldPos += 8u;
            }
            if (entry->localHeaderOffset == 0xFFFFFFFFu) {
                if (fieldEnd - fieldPos < 8u)
                    return false;
                entry->localHeaderOffset = ReadLe64(extra + fieldPos);
                fieldPos += 8u;
            }
            if (*diskStart == 0xFFFFu) {
                if (fieldEnd - fieldPos < 4u)
                    return false;
                *diskStart = ReadLe32(extra + fieldPos);
            }
            return true;
        }
        pos += dataSize;
    }
    return false;
}

bool ParseCentralDirectory(const ArchiveReaderOps &ops, std::vector<Entry> *entries, std::string *error)
{
    entries->clear();
    uint64_t totalSize = ops.Size();
    if (totalSize < EOCD_MIN_SIZE) {
        SetError(error, "zip: archive is too small to contain EOCD record");
        return false;
    }

    size_t tailLen = static_cast<size_t>(std::min<uint64_t>(totalSize, EOCD_MIN_SIZE + EOCD_MAX_COMMENT));
    uint64_t tailStart = totalSize - tailLen;
    std::vector<uint8_t> tail(tailLen);
    if (!ops.ReadAt(tailStart, tail.data(), tailLen, error))
        return false;

    bool foundEocd = false;
    uint64_t eocdOffset = 0;
    size_t eocdRel = 0;
    for (size_t i = tailLen - EOCD_MIN_SIZE + 1u; i-- > 0;) {
        if (ReadLe32(tail.data() + i) != SIG_EOCD)
            continue;
        uint16_t commentLen = ReadLe16(tail.data() + i + 20u);
        if (i + EOCD_MIN_SIZE + commentLen == tailLen) {
            foundEocd = true;
            eocdRel = i;
            eocdOffset = tailStart + i;
            break;
        }
    }
    if (!foundEocd) {
        SetError(error, "zip: end of central directory record not found");
        return false;
    }

    const uint8_t *eocd = tail.data() + eocdRel;
    uint32_t diskNumber = ReadLe16(eocd + 4u);
    uint32_t cdStartDisk = ReadLe16(eocd + 6u);
    uint64_t entriesOnDisk = ReadLe16(eocd + 8u);
    uint64_t totalEntries = ReadLe16(eocd + 10u);
    uint64_t cdSize = ReadLe32(eocd + 12u);
    uint64_t cdOffset = ReadLe32(eocd + 16u);

    bool needZip64 = (diskNumber == 0xFFFFu || cdStartDisk == 0xFFFFu || entriesOnDisk == 0xFFFFu ||
                      totalEntries == 0xFFFFu || cdSize == 0xFFFFFFFFu || cdOffset == 0xFFFFFFFFu);

    if (eocdOffset >= ZIP64_LOCATOR_SIZE) {
        uint8_t locator[ZIP64_LOCATOR_SIZE];
        const uint64_t locatorOffset = eocdOffset - ZIP64_LOCATOR_SIZE;
        if (!ops.ReadAt(locatorOffset, locator, sizeof(locator), error))
            return false;
        if (ReadLe32(locator) == SIG_ZIP64_LOCATOR) {
            const uint32_t diskWithZ64 = ReadLe32(locator + 4u);
            const uint64_t z64Offset = ReadLe64(locator + 8u);
            const uint32_t totalDisks = ReadLe32(locator + 16u);
            if (diskWithZ64 != 0u || totalDisks != 1u) {
                if (needZip64) {
                    SetError(error, "zip: multi-disk ZIP64 archives are not supported");
                    return false;
                }
            } else if (z64Offset > locatorOffset || locatorOffset - z64Offset < ZIP64_EOCD_MIN_SIZE) {
                if (needZip64) {
                    SetError(error, "zip: ZIP64 EOCD offset out of bounds");
                    return false;
                }
            } else {
                uint8_t z64[ZIP64_EOCD_MIN_SIZE];
                if (!ops.ReadAt(z64Offset, z64, sizeof(z64), error))
                    return false;
                const uint64_t z64Size = ReadLe64(z64 + 4u);
                if (ReadLe32(z64) != SIG_ZIP64_EOCD) {
                    if (needZip64) {
                        SetError(error, "zip: invalid ZIP64 EOCD signature");
                        return false;
                    }
                } else if (z64Size < 44u || z64Size > locatorOffset - z64Offset - 12u) {
                    if (needZip64) {
                        SetError(error, "zip: invalid ZIP64 EOCD record size");
                        return false;
                    }
                } else {
                    diskNumber = ReadLe32(z64 + 16u);
                    cdStartDisk = ReadLe32(z64 + 20u);
                    entriesOnDisk = ReadLe64(z64 + 24u);
                    totalEntries = ReadLe64(z64 + 32u);
                    cdSize = ReadLe64(z64 + 40u);
                    cdOffset = ReadLe64(z64 + 48u);
                    needZip64 = false;
                }
            }
        }
    }

    if (needZip64) {
        SetError(error, "zip: ZIP64 EOCD locator missing for ZIP64 archive");
        return false;
    }
    if (diskNumber != 0 || cdStartDisk != 0 || entriesOnDisk != totalEntries) {
        SetError(error, "zip: multi-disk ZIP archives are not supported");
        return false;
    }
    if (cdOffset > totalSize || cdSize > totalSize - cdOffset) {
        SetError(error, "zip: central directory extends beyond end of archive");
        return false;
    }
    if (cdSize > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
        SetError(error, "zip: central directory size exceeds addressable memory");
        return false;
    }

    std::vector<uint8_t> cd(static_cast<size_t>(cdSize));
    if (cdSize > 0 && !ops.ReadAt(cdOffset, cd.data(), static_cast<size_t>(cdSize), error))
        return false;

    if (totalEntries > cdSize / CDH_MIN_SIZE) {
        SetError(error, "zip: central directory entry count exceeds directory size");
        return false;
    }

    entries->reserve(static_cast<size_t>(totalEntries));
    size_t pos = 0;
    for (uint64_t i = 0; i < totalEntries; i++) {
        if (cd.size() - pos < CDH_MIN_SIZE) {
            SetError(error, "zip: truncated central directory entry");
            return false;
        }
        const uint8_t *hdr = cd.data() + pos;
        if (ReadLe32(hdr) != SIG_CDH) {
            SetError(error, "zip: invalid central directory header signature");
            return false;
        }

        uint16_t versionMadeBy = ReadLe16(hdr + 4u);
        uint16_t flags = ReadLe16(hdr + 8u);
        uint16_t method = ReadLe16(hdr + 10u);
        uint32_t crc = ReadLe32(hdr + 16u);
        uint32_t comp32 = ReadLe32(hdr + 20u);
        uint32_t uncomp32 = ReadLe32(hdr + 24u);
        uint16_t nameLen = ReadLe16(hdr + 28u);
        uint16_t extraLen = ReadLe16(hdr + 30u);
        uint16_t commentLen = ReadLe16(hdr + 32u);
        uint32_t diskStart = ReadLe16(hdr + 34u);
        uint32_t externalAttrs = ReadLe32(hdr + 38u);
        uint32_t lfhOff32 = ReadLe32(hdr + 42u);

        size_t entryTotal = CDH_MIN_SIZE + nameLen + extraLen + commentLen;
        if (entryTotal > cd.size() - pos) {
            SetError(error, "zip: central directory entry extends past central directory");
            return false;
        }

        Entry entry;
        entry.name.assign(reinterpret_cast<const char *>(hdr + CDH_MIN_SIZE), nameLen);
        entry.flags = flags;
        entry.method = method;
        entry.crc32 = crc;
        entry.compressedSize = comp32;
        entry.uncompressedSize = uncomp32;
        entry.localHeaderOffset = lfhOff32;

        if (comp32 == 0xFFFFFFFFu || uncomp32 == 0xFFFFFFFFu || lfhOff32 == 0xFFFFFFFFu ||
            diskStart == 0xFFFFu) {
            if (!ParseZip64Extra(hdr + CDH_MIN_SIZE + nameLen, extraLen, &entry, &diskStart)) {
                SetError(error, "zip: missing or malformed ZIP64 extra field for " + entry.name);
                return false;
            }
        }
        if (diskStart != 0) {
            SetError(error, "zip: multi-disk entry is not supported");
            return false;
        }

        bool trailingSlash = !entry.name.empty() && (entry.name.back() == '/' || entry.name.back() == '\\');
        uint8_t creatorOs = static_cast<uint8_t>(versionMadeBy >> 8);
        bool unixDir = (creatorOs == 3u) && (((externalAttrs >> 16) & 0170000u) == 0040000u);
        bool dosDir = (creatorOs == 0u) && ((externalAttrs & 0x10u) != 0) &&
                      entry.uncompressedSize == 0 && entry.compressedSize == 0;
        entry.isDirectory = trailingSlash || unixDir || dosDir;

        if (entry.localHeaderOffset > totalSize) {
            SetError(error, "zip: entry local header offset out of bounds for " + entry.name);
            return false;
        }

        entries->push_back(std::move(entry));
        pos += entryTotal;
    }

    return true;
}

}  // namespace

struct Archive::Impl {
    bool isOpen = false;
    bool isFile = false;
    std::string sourcePath;
    uint64_t totalSize = 0;
    std::shared_ptr<const std::vector<uint8_t>> memBuffer;
    std::vector<Entry> entries;
};

Archive::Archive() : impl_(std::make_unique<Impl>()) {}
Archive::~Archive() = default;
Archive::Archive(Archive &&) noexcept = default;
Archive &Archive::operator=(Archive &&) noexcept = default;

bool Archive::OpenFile(const std::string &path, std::string *error)
{
    Close();
    FILE *file = PathUtil::OpenFileUtf8(path, "rb");
    if (!file) {
        const int err = errno;
        SetError(error, "zip: open " + path + ": " + std::generic_category().message(err));
        return false;
    }
#ifndef _WIN32
    struct stat st{};
    if (::fstat(::fileno(file), &st) == 0 && S_ISDIR(st.st_mode)) {
        std::fclose(file);
        SetError(error, "zip: path is a directory: " + path);
        return false;
    }
#endif
    errno = 0;
    if (!SeekFile64(file, 0, SEEK_END)) {
        const int err = errno;
        SetError(error, "zip: seek end of " + path + ": " + std::generic_category().message(err));
        std::fclose(file);
        return false;
    }
    errno = 0;
    int64_t endPos = TellFile64(file);
    if (endPos < 0) {
        const int err = errno;
        SetError(error, "zip: tell size of " + path + ": " + std::generic_category().message(err));
        std::fclose(file);
        return false;
    }

    FileArchiveReaderOps ops(file, path, static_cast<uint64_t>(endPos));
    std::vector<Entry> entries;
    bool ok = ParseCentralDirectory(ops, &entries, error);
    std::fclose(file);
    if (!ok)
        return false;

    impl_->isOpen = true;
    impl_->isFile = true;
    impl_->sourcePath = path;
    impl_->totalSize = static_cast<uint64_t>(endPos);
    impl_->entries = std::move(entries);
    return true;
}

bool Archive::OpenMemory(const uint8_t *data, size_t size, std::string *error)
{
    Close();
    if (!data && size > 0) {
        SetError(error, "zip: null memory buffer");
        return false;
    }
    std::vector<uint8_t> copy;
    if (size > 0)
        copy.assign(data, data + size);
    return OpenMemory(std::move(copy), error);
}

bool Archive::OpenMemory(std::vector<uint8_t> &&data, std::string *error)
{
    Close();
    auto buffer = std::make_shared<std::vector<uint8_t>>(std::move(data));
    MemoryArchiveReaderOps ops(buffer->data(), static_cast<uint64_t>(buffer->size()));
    std::vector<Entry> entries;
    if (!ParseCentralDirectory(ops, &entries, error))
        return false;

    impl_->isOpen = true;
    impl_->isFile = false;
    impl_->sourcePath = "<memory>";
    impl_->totalSize = static_cast<uint64_t>(buffer->size());
    impl_->memBuffer = std::move(buffer);
    impl_->entries = std::move(entries);
    return true;
}

void Archive::Close()
{
    if (!impl_)
        impl_ = std::make_unique<Impl>();
    impl_->isOpen = false;
    impl_->isFile = false;
    impl_->sourcePath.clear();
    impl_->totalSize = 0;
    impl_->memBuffer.reset();
    impl_->entries.clear();
}

bool Archive::IsOpen() const
{
    return impl_ && impl_->isOpen;
}

const std::string &Archive::SourcePath() const
{
    static const std::string empty;
    return impl_ ? impl_->sourcePath : empty;
}

const std::vector<Entry> &Archive::Entries() const
{
    static const std::vector<Entry> empty;
    return impl_ ? impl_->entries : empty;
}

std::unique_ptr<EntryStream> Archive::OpenEntry(size_t index, std::string *error) const
{
    if (!IsOpen()) {
        SetError(error, "zip: archive is not open");
        return nullptr;
    }
    if (index >= impl_->entries.size()) {
        SetError(error, "zip: entry index out of range");
        return nullptr;
    }

    const Entry &entry = impl_->entries[index];
    if ((entry.flags & 1u) != 0) {
        SetError(error, "zip: encrypted entry is not supported: " + entry.name);
        return nullptr;
    }
    if (entry.method != METHOD_STORE && entry.method != METHOD_DEFLATE) {
        SetError(error, "zip: unsupported compression method " + std::to_string(entry.method) +
                            " for " + entry.name);
        return nullptr;
    }
    if (entry.method == METHOD_STORE && entry.compressedSize != entry.uncompressedSize) {
        SetError(error, "zip: stored entry size mismatch for " + entry.name);
        return nullptr;
    }
    if (entry.localHeaderOffset > impl_->totalSize ||
        impl_->totalSize - entry.localHeaderOffset < LFH_MIN_SIZE) {
        SetError(error, "zip: local file header out of bounds for " + entry.name);
        return nullptr;
    }

    uint8_t lfh[LFH_MIN_SIZE];
    std::unique_ptr<BoundedSource> source;
    if (impl_->isFile) {
        FILE *file = PathUtil::OpenFileUtf8(impl_->sourcePath, "rb");
        if (!file) {
            const int err = errno;
            SetError(error, "zip: open " + impl_->sourcePath + ": " +
                                std::generic_category().message(err));
            return nullptr;
        }
        if (!SeekFile64(file, static_cast<int64_t>(entry.localHeaderOffset), SEEK_SET) ||
            std::fread(lfh, 1, sizeof(lfh), file) != sizeof(lfh)) {
            SetError(error, "zip: read local file header failed for " + entry.name);
            std::fclose(file);
            return nullptr;
        }
        if (ReadLe32(lfh) != SIG_LFH) {
            SetError(error, "zip: invalid local file header signature for " + entry.name);
            std::fclose(file);
            return nullptr;
        }
        uint64_t skip = static_cast<uint64_t>(ReadLe16(lfh + 26u)) + static_cast<uint64_t>(ReadLe16(lfh + 28u));
        uint64_t dataOffset = entry.localHeaderOffset + LFH_MIN_SIZE + skip;
        if (dataOffset > impl_->totalSize || entry.compressedSize > impl_->totalSize - dataOffset) {
            SetError(error, "zip: entry payload extends beyond end of archive for " + entry.name);
            std::fclose(file);
            return nullptr;
        }
        if (!SeekFile64(file, static_cast<int64_t>(dataOffset), SEEK_SET)) {
            SetError(error, "zip: seek to entry payload failed for " + entry.name);
            std::fclose(file);
            return nullptr;
        }
        source = std::make_unique<FileBoundedSource>(file, impl_->sourcePath, entry.compressedSize);
    } else {
        std::memcpy(lfh, impl_->memBuffer->data() + entry.localHeaderOffset, sizeof(lfh));
        if (ReadLe32(lfh) != SIG_LFH) {
            SetError(error, "zip: invalid local file header signature for " + entry.name);
            return nullptr;
        }
        uint64_t skip = static_cast<uint64_t>(ReadLe16(lfh + 26u)) + static_cast<uint64_t>(ReadLe16(lfh + 28u));
        uint64_t dataOffset = entry.localHeaderOffset + LFH_MIN_SIZE + skip;
        if (dataOffset > impl_->totalSize || entry.compressedSize > impl_->totalSize - dataOffset) {
            SetError(error, "zip: entry payload extends beyond end of memory archive for " + entry.name);
            return nullptr;
        }
        source = std::make_unique<MemoryBoundedSource>(impl_->memBuffer, dataOffset, entry.compressedSize);
    }

    if (entry.method == METHOD_STORE) {
        return std::make_unique<StoreEntryStream>(std::move(source), entry.uncompressedSize, entry.crc32);
    }
    return std::make_unique<DeflateEntryStream>(std::move(source), true, entry.uncompressedSize, entry.crc32);
}

bool Archive::ReadEntry(size_t index, std::vector<uint8_t> *out, std::string *error,
                        size_t maxOutputBytes, const std::atomic<bool> *cancel) const
{
    if (!out) {
        SetError(error, "zip: output buffer must be non-null");
        return false;
    }
    out->clear();
    if (cancel && cancel->load(std::memory_order_relaxed)) {
        SetError(error, "operation cancelled");
        return false;
    }
    std::unique_ptr<EntryStream> stream = OpenEntry(index, error);
    if (!stream)
        return false;

    const Entry &entry = impl_->entries[index];
    if (entry.uncompressedSize > static_cast<uint64_t>(maxOutputBytes)) {
        SetError(error, "zip: entry \"" + entry.name + "\" exceeds maximum allowed size (" +
                            std::to_string(maxOutputBytes) + " bytes)");
        return false;
    }
    if (entry.uncompressedSize <= 64u * 1024u * 1024u)
        out->reserve(static_cast<size_t>(entry.uncompressedSize));

    std::vector<uint8_t> chunk(64u * 1024u);
    for (;;) {
        if (cancel && cancel->load(std::memory_order_relaxed)) {
            out->clear();
            SetError(error, "operation cancelled");
            return false;
        }
        size_t got = 0;
        if (!stream->Read(chunk.data(), chunk.size(), &got, error)) {
            out->clear();
            return false;
        }
        if (got == 0)
            break;
        if (got > maxOutputBytes - out->size()) {
            out->clear();
            SetError(error, "zip: entry \"" + entry.name + "\" exceeds maximum allowed size (" +
                                std::to_string(maxOutputBytes) + " bytes)");
            return false;
        }
        out->insert(out->end(), chunk.data(), chunk.data() + got);
    }
    return true;
}

uint32_t UpdateCrc32(uint32_t crc, const uint8_t *data, size_t size)
{
    const auto &table = Crc32Table();
    uint32_t c = ~crc;
    for (size_t i = 0; i < size; i++)
        c = table[(c ^ data[i]) & 0xFFu] ^ (c >> 8);
    return ~c;
}

uint32_t ComputeCrc32(const uint8_t *data, size_t size)
{
    return UpdateCrc32(0u, data, size);
}

bool InflateRaw(const uint8_t *src, size_t srcSize, std::vector<uint8_t> *dst, std::string *error,
                size_t maxOutputBytes, const std::atomic<bool> *cancel)
{
    if (!dst) {
        SetError(error, "zip: destination buffer must be non-null");
        return false;
    }
    if (!src && srcSize > 0) {
        SetError(error, "zip: null deflate input buffer");
        return false;
    }
    dst->clear();

    auto source = std::make_unique<MemoryBoundedSource>(src, 0, srcSize);
    DeflateEntryStream stream(std::move(source), false, 0, 0);
    std::vector<uint8_t> chunk(32u * 1024u);
    for (;;) {
        if (cancel && cancel->load(std::memory_order_relaxed)) {
            dst->clear();
            SetError(error, "operation cancelled");
            return false;
        }
        size_t got = 0;
        if (!stream.Read(chunk.data(), chunk.size(), &got, error)) {
            dst->clear();
            return false;
        }
        if (got == 0)
            break;
        if (got > maxOutputBytes - dst->size()) {
            dst->clear();
            SetError(error, "zip: inflated output exceeds maximum allowed size (" +
                                std::to_string(maxOutputBytes) + " bytes)");
            return false;
        }
        dst->insert(dst->end(), chunk.data(), chunk.data() + got);
    }
    return true;
}

}  // namespace ZipReader
