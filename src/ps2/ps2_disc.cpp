#ifndef _WIN32
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef _FILE_OFFSET_BITS
#define _FILE_OFFSET_BITS 64
#endif
#endif

#include "ps2_disc.h"
#include "utf8_path.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <iterator>
#include <limits>
#include <utility>

#ifndef _WIN32
#include <sys/types.h>
#endif

namespace Ps2 {

namespace {

constexpr unsigned MAX_DIRECTORY_DEPTH = 64;
constexpr uint8_t MULTI_EXTENT_FLAG = 0x80u;
constexpr uint32_t MIN_DATA_SECTOR = 17u;
constexpr uint64_t MAX_SINGLE_DIR_BYTES = 16u * 1024u * 1024u;
constexpr uint64_t MAX_TOTAL_DIR_BYTES = 64u * 1024u * 1024u;
constexpr uint32_t MAX_ARCHIVE_ENTRIES = 1000000u;
constexpr size_t IO_CHUNK_BYTES = 1u << 20;
constexpr char IMG_MAGIC[4] = {'V', 'E', 'R', '2'};

void SetError(std::string *error, const std::string &message)
{
    if (error)
        *error = message;
}

uint16_t ReadU16LE(const uint8_t *p)
{
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t ReadU32LE(const uint8_t *p)
{
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

void WriteU16LE(uint8_t *p, uint16_t v)
{
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
}

void WriteU32LE(uint8_t *p, uint32_t v)
{
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

char ToUpperAsciiChar(unsigned char c)
{
    if (c >= 'a' && c <= 'z')
        return static_cast<char>(c - ('a' - 'A'));
    return static_cast<char>(c);
}

std::string ToUpperAscii(const std::string &input)
{
    std::string out;
    out.reserve(input.size());
    for (unsigned char c : input)
        out.push_back(ToUpperAsciiChar(c));
    return out;
}

bool IsAsciiSpace(unsigned char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f';
}

std::string TrimAscii(const std::string &input)
{
    size_t start = 0;
    while (start < input.size() && IsAsciiSpace(static_cast<unsigned char>(input[start])))
        ++start;
    size_t end = input.size();
    while (end > start && IsAsciiSpace(static_cast<unsigned char>(input[end - 1])))
        --end;
    return input.substr(start, end - start);
}

bool EndsWith(const std::string &value, const char *suffix)
{
    const size_t suffixLen = std::strlen(suffix);
    return value.size() >= suffixLen &&
           value.compare(value.size() - suffixLen, suffixLen, suffix) == 0;
}

std::string JoinStrings(const std::vector<std::string> &items, const char *sep)
{
    std::string out;
    for (size_t i = 0; i < items.size(); ++i) {
        if (i > 0)
            out += sep;
        out += items[i];
    }
    return out;
}

bool IsSafePackNameChar(unsigned char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
           c == '_' || c == '-';
}

bool ParseAudioPackNames(const std::vector<uint8_t> &rawBytes, size_t recordSize,
                         const std::string &label, std::vector<std::string> *names,
                         std::string *error)
{
    names->clear();
    if (rawBytes.empty() || rawBytes.size() % recordSize != 0) {
        SetError(error, "incomplete disc image: " + label + " has invalid size " +
                            std::to_string(rawBytes.size()));
        return false;
    }
    std::set<std::string> seen;
    for (size_t offset = 0; offset < rawBytes.size(); offset += recordSize) {
        const size_t limit = std::min<size_t>(9, rawBytes.size() - offset);
        size_t len = 0;
        while (len < limit && rawBytes[offset + len] != 0)
            ++len;
        std::string rawName = ToUpperAscii(TrimAscii(
            std::string(reinterpret_cast<const char *>(rawBytes.data() + offset), len)));
        if (EndsWith(rawName, "01.PAK"))
            rawName.resize(rawName.size() - 6);
        else if (EndsWith(rawName, ".PAK"))
            rawName.resize(rawName.size() - 4);
        if (rawName.empty() || rawName.size() > 8) {
            SetError(error, "incomplete disc image: invalid pack entry in " + label);
            return false;
        }
        for (unsigned char c : rawName) {
            if (!IsSafePackNameChar(c)) {
                SetError(error, "incomplete disc image: invalid pack name '" + rawName + "' in " +
                                    label);
                return false;
            }
        }
        if (!seen.insert(rawName).second) {
            SetError(error, "incomplete disc image: duplicate pack name '" + rawName + "' in " +
                                label);
            return false;
        }
        names->push_back(std::move(rawName));
    }
    return true;
}

}  // namespace

FILE *OpenFileRead(const std::string &path)
{
    return PathUtil::OpenFileUtf8(path, "rb");
}

FILE *OpenFileWrite(const std::string &path)
{
    return PathUtil::OpenFileUtf8(path, "wb");
}

bool SeekFile64(FILE *file, uint64_t offset, int origin)
{
    if (!file)
        return false;
#ifdef _WIN32
    if (offset > static_cast<uint64_t>(std::numeric_limits<int64_t>::max()))
        return false;
    return _fseeki64(file, static_cast<int64_t>(offset), origin) == 0;
#else
    static_assert(sizeof(off_t) >= 8, "POSIX off_t must be at least 64 bits");
    if (offset > static_cast<uint64_t>(std::numeric_limits<off_t>::max()))
        return false;
    return fseeko(file, static_cast<off_t>(offset), origin) == 0;
#endif
}

bool TellFile64(FILE *file, uint64_t *offset)
{
    if (!file || !offset)
        return false;
#ifdef _WIN32
    const int64_t pos = _ftelli64(file);
    if (pos < 0)
        return false;
    *offset = static_cast<uint64_t>(pos);
    return true;
#else
    const off_t pos = ftello(file);
    if (pos < 0)
        return false;
    *offset = static_cast<uint64_t>(pos);
    return true;
#endif
}

bool ReadExact(FILE *file, uint8_t *dst, uint64_t size)
{
    uint64_t done = 0;
    while (done < size) {
        const size_t chunk = static_cast<size_t>(
            std::min<uint64_t>(size - done, static_cast<uint64_t>(64u) << 20));
        const size_t got = std::fread(dst + done, 1, chunk, file);
        if (got != chunk)
            return false;
        done += got;
    }
    return true;
}

bool WriteExact(FILE *file, const uint8_t *src, uint64_t size)
{
    uint64_t done = 0;
    while (done < size) {
        const size_t chunk = static_cast<size_t>(
            std::min<uint64_t>(size - done, static_cast<uint64_t>(64u) << 20));
        const size_t put = std::fwrite(src + done, 1, chunk, file);
        if (put != chunk)
            return false;
        done += put;
    }
    return true;
}

std::string NormalizeSerial(const std::string &bootFile)
{
    const size_t slash = bootFile.rfind('/');
    const std::string basename = ToUpperAscii(
        slash == std::string::npos ? bootFile : bootFile.substr(slash + 1));

    // Match PlayStation 2 disc serial pattern XXXX[_-]NNN[.]NN cleanly without regex overhead.
    size_t pos = 0;
    if (basename.size() < 9 || basename.size() > 11)
        return basename;
    for (int i = 0; i < 4; ++i) {
        const char c = basename[pos++];
        if (c < 'A' || c > 'Z')
            return basename;
    }
    const std::string letters = basename.substr(0, 4);
    if (pos < basename.size() && (basename[pos] == '_' || basename[pos] == '-'))
        ++pos;
    if (pos + 3 > basename.size())
        return basename;
    const size_t d3Start = pos;
    for (int i = 0; i < 3; ++i) {
        const char c = basename[pos++];
        if (c < '0' || c > '9')
            return basename;
    }
    if (pos < basename.size() && basename[pos] == '.')
        ++pos;
    if (pos + 2 != basename.size())
        return basename;
    const size_t d2Start = pos;
    for (int i = 0; i < 2; ++i) {
        const char c = basename[pos++];
        if (c < '0' || c > '9')
            return basename;
    }
    return letters + "-" + basename.substr(d3Start, 3) + basename.substr(d2Start, 2);
}

bool IsAcceptedSerial(const std::string &serial, std::string *region)
{
    static const std::pair<const char *, const char *> kAccepted[] = {
        {"SLUS-20946", "NTSC-U"},
        {"SLES-52541", "PAL"},
        {"SLES-52927", "PAL (Germany)"},
        {"SLPM-65984", "NTSC-J"},
        {"SLPM-66788", "NTSC-J"},
        {"SLPM-55092", "NTSC-J"},
        {"SLPM-55292", "NTSC-J"},
    };
    for (const auto &entry : kAccepted) {
        if (serial == entry.first) {
            if (region)
                *region = entry.second;
            return true;
        }
    }
    if (region)
        region->clear();
    return false;
}

bool IsVerifiedRelease(const std::string &serial, const std::string &version)
{
    return (serial == "SLUS-20946" && version == "3.00") ||
           (serial == "SLES-52541" && version == "2.01");
}

bool ParseSystemCnf(const uint8_t *data, size_t size, std::string *bootFile, std::string *serial,
                    std::string *version, std::string *vmode, std::string *error)
{
    std::map<std::string, std::string> entries;
    size_t i = 0;
    while (i < size) {
        const size_t lineStart = i;
        while (i < size && data[i] != '\n' && data[i] != '\r')
            ++i;
        const std::string line(reinterpret_cast<const char *>(data + lineStart), i - lineStart);
        if (i < size) {
            if (data[i] == '\r' && i + 1 < size && data[i + 1] == '\n')
                i += 2;
            else
                ++i;
        }
        const size_t eq = line.find('=');
        if (eq == std::string::npos)
            continue;
        const std::string key = ToUpperAscii(TrimAscii(line.substr(0, eq)));
        const std::string value = TrimAscii(line.substr(eq + 1));
        entries[key] = value;
    }

    auto bootIt = entries.find("BOOT2");
    if (bootIt == entries.end() || bootIt->second.empty()) {
        SetError(error, "not a PlayStation 2 disc image: SYSTEM.CNF has no BOOT2 entry");
        return false;
    }

    std::string bootPart = bootIt->second;
    const size_t semi = bootPart.find(';');
    if (semi != std::string::npos)
        bootPart.resize(semi);
    bootPart = TrimAscii(bootPart);

    const size_t colon = bootPart.find(':');
    if (colon != std::string::npos)
        bootPart = bootPart.substr(colon + 1);

    size_t lead = 0;
    while (lead < bootPart.size() && (bootPart[lead] == '\\' || bootPart[lead] == '/'))
        ++lead;
    bootPart = bootPart.substr(lead);
    for (char &c : bootPart) {
        if (c == '\\')
            c = '/';
    }
    const std::string normalizedBoot = ToUpperAscii(bootPart);
    if (normalizedBoot.empty()) {
        SetError(error, "not a PlayStation 2 disc image: SYSTEM.CNF has an empty BOOT2 entry");
        return false;
    }

    if (bootFile)
        *bootFile = normalizedBoot;
    if (serial)
        *serial = NormalizeSerial(normalizedBoot);
    if (version) {
        auto verIt = entries.find("VER");
        *version = (verIt != entries.end()) ? TrimAscii(verIt->second) : std::string();
    }
    if (vmode) {
        auto vmIt = entries.find("VMODE");
        *vmode = (vmIt != entries.end()) ? ToUpperAscii(TrimAscii(vmIt->second)) : std::string();
    }
    return true;
}

const std::vector<std::string> &RequiredDiscFiles()
{
    static const std::vector<std::string> kFiles = {
        "STREAM.INI",
        "ANIM/CUTS.IMG",
        "ANIM/PED.IFP",
        "AUDIO/CONFIG/BANKLKUP.DAT",
        "AUDIO/CONFIG/BANKSLOT.DAT",
        "AUDIO/CONFIG/EVENTVOL.DAT",
        "AUDIO/CONFIG/PAKFILES.DAT",
        "AUDIO/CONFIG/STRMPAKS.DAT",
        "AUDIO/CONFIG/TRAKLKUP.DAT",
        "DATA/DEFAULT.DAT",
        "DATA/DEFAULT.IDE",
        "DATA/GTA.DAT",
        "DATA/HANDLING.CFG",
        "DATA/PEDS.IDE",
        "DATA/VEHICLES.IDE",
        "DATA/PATHS/CARREC.IMG",
        "DATA/SCRIPT/MAIN.SCM",
        "DATA/SCRIPT/SCRIPT.IMG",
        "MODELS/COLL/PEDS.COL",
        "MODELS/COLL/WEAPONS.COL",
        "MODELS/CUTSCENE.IMG",
        "MODELS/EFFECTS.FXP",
        "MODELS/EFFECTS.TXD",
        "MODELS/FONTS.TXD",
        "MODELS/FRONTEN1.TXD",
        "MODELS/FRONTEN2.TXD",
        "MODELS/GENERIC/VEHICLE.TXD",
        "MODELS/GRASS/GRASS0_1.DFF",
        "MODELS/GRASS/GRASS0_2.DFF",
        "MODELS/GRASS/GRASS0_3.DFF",
        "MODELS/GRASS/GRASS0_4.DFF",
        "MODELS/GRASS/GRASS1_1.DFF",
        "MODELS/GRASS/GRASS1_2.DFF",
        "MODELS/GRASS/GRASS1_3.DFF",
        "MODELS/GRASS/GRASS1_4.DFF",
        "MODELS/GTA3.IMG",
        "MODELS/GTA_INT.IMG",
        "MODELS/HUD.TXD",
        "MODELS/PARTICLE.TXD",
        "MODELS/PLAYER.IMG",
        "MODELS/PS2BTNS.TXD",
        "TEXT/AMERICAN.GXT",
    };
    return kFiles;
}

const std::vector<std::vector<std::string>> &RequiredDiscAlternatives()
{
    static const std::vector<std::vector<std::string>> kAlternatives = {
        {"CUTSCENE.NM", "CUTSCENE.PM"},
        {"MODELS/TXD/LOADSCS.TXD", "MODELS/TXD/LOADSUK.TXD"},
    };
    return kAlternatives;
}

DiscImage::~DiscImage()
{
    Close();
}

DiscImage::DiscImage(DiscImage &&other) noexcept
    : path_(std::move(other.path_)),
      size_(other.size_),
      volumeSize_(other.volumeSize_),
      file_(other.file_),
      files_(std::move(other.files_))
{
    other.size_ = 0;
    other.volumeSize_ = 0;
    other.file_ = nullptr;
}

DiscImage &DiscImage::operator=(DiscImage &&other) noexcept
{
    if (this != &other) {
        Close();
        path_ = std::move(other.path_);
        size_ = other.size_;
        volumeSize_ = other.volumeSize_;
        file_ = other.file_;
        files_ = std::move(other.files_);
        other.size_ = 0;
        other.volumeSize_ = 0;
        other.file_ = nullptr;
    }
    return *this;
}

void DiscImage::Close()
{
    if (file_) {
        std::fclose(file_);
        file_ = nullptr;
    }
    path_.clear();
    size_ = 0;
    volumeSize_ = 0;
    files_.clear();
}

bool DiscImage::Open(const std::string &path, std::string *error)
{
    Close();
    path_ = path;
    file_ = OpenFileRead(path);
    if (!file_) {
        SetError(error, "cannot open disc image " + path);
        return false;
    }
    if (!SeekFile64(file_, 0, SEEK_END) || !TellFile64(file_, &size_)) {
        Close();
        SetError(error, "cannot determine size of " + path);
        return false;
    }

    uint8_t volume[DISC_SECTOR];
    const uint64_t pvdOffset = static_cast<uint64_t>(16) * DISC_SECTOR;
    if (size_ < pvdOffset + DISC_SECTOR || !SeekFile64(file_, pvdOffset, SEEK_SET) ||
        !ReadExact(file_, volume, DISC_SECTOR) || volume[0] != 1 ||
        std::memcmp(volume + 1, "CD001", 5) != 0) {
        Close();
        SetError(error, path + " is not an ISO 9660 image");
        return false;
    }

    const uint32_t volumeSectors = ReadU32LE(volume + 80);
    volumeSize_ = static_cast<uint64_t>(volumeSectors) * DISC_SECTOR;
    const uint8_t rootLen = volume[156];
    const uint8_t rootFlags = volume[156 + 25];
    const uint32_t rootSector = ReadU32LE(volume + 156 + 2);
    const uint32_t rootSize = ReadU32LE(volume + 156 + 10);
    if (rootLen < 34 || static_cast<size_t>(156) + rootLen > DISC_SECTOR) {
        Close();
        SetError(error, "corrupt primary volume descriptor: invalid root record length");
        return false;
    }
    if ((rootFlags & DIRECTORY_FLAG) == 0) {
        Close();
        SetError(error, "corrupt primary volume descriptor: root entry is not a directory");
        return false;
    }
    if ((rootFlags & MULTI_EXTENT_FLAG) != 0) {
        Close();
        SetError(error, "unsupported multi-extent root directory");
        return false;
    }
    if (rootSector < MIN_DATA_SECTOR) {
        Close();
        SetError(error, "corrupt primary volume descriptor: root directory sector < 17");
        return false;
    }

    std::map<uint64_t, uint64_t> visitedExtents;
    std::set<std::string> seenPaths;
    uint64_t cumulativeBytes = 0;
    if (!WalkDirectory(rootSector, rootSize, "", 0, &visitedExtents, &seenPaths, &cumulativeBytes,
                       error)) {
        Close();
        return false;
    }
    return true;
}

bool DiscImage::WalkDirectory(uint32_t sector, uint32_t size, const std::string &prefix,
                              unsigned depth, std::map<uint64_t, uint64_t> *visitedExtents,
                              std::set<std::string> *seenPaths, uint64_t *cumulativeBytes,
                              std::string *error)
{
    const std::string label = prefix.empty() ? "/" : prefix.substr(0, prefix.size() - 1);
    if (depth > MAX_DIRECTORY_DEPTH) {
        SetError(error, "directory nesting too deep at " + label);
        return false;
    }
    if (sector < MIN_DATA_SECTOR) {
        SetError(error, "corrupt directory tree: directory " + label + " at invalid sector " +
                            std::to_string(sector));
        return false;
    }
    if (size > MAX_SINGLE_DIR_BYTES) {
        SetError(error, "directory extent exceeds maximum size at " + label);
        return false;
    }
    if (size > MAX_TOTAL_DIR_BYTES || *cumulativeBytes > MAX_TOTAL_DIR_BYTES - size) {
        SetError(error, "cumulative directory extents exceed maximum size at " + label);
        return false;
    }
    {
        const uint64_t firstSector = sector;
        const uint64_t sectorCount =
            size > 0 ? ((static_cast<uint64_t>(size) + DISC_SECTOR - 1u) / DISC_SECTOR) : 1u;
        const uint64_t endSector = firstSector + sectorCount;
        auto next = visitedExtents->lower_bound(firstSector);
        if (next != visitedExtents->end() && next->first < endSector) {
            SetError(error, "directory cycle or overlapping extent at " + label);
            return false;
        }
        if (next != visitedExtents->begin()) {
            auto prev = std::prev(next);
            if (prev->second > firstSector) {
                SetError(error, "directory cycle or overlapping extent at " + label);
                return false;
            }
        }
        (*visitedExtents)[firstSector] = endSector;
        *cumulativeBytes += size;
    }
    const uint64_t startOffset = static_cast<uint64_t>(sector) * DISC_SECTOR;
    if (startOffset > size_ || size > size_ - startOffset) {
        SetError(error, "image is truncated: directory " + label + " (offset " +
                            std::to_string(startOffset) + ", size " + std::to_string(size) +
                            ") exceeds image size " + std::to_string(size_) + " bytes");
        return false;
    }
    std::vector<uint8_t> data(size);
    if (size > 0 && (!SeekFile64(file_, startOffset, SEEK_SET) || !ReadExact(file_, data.data(), size))) {
        SetError(error, "image is truncated while reading directory " + label);
        return false;
    }

    size_t offset = 0;
    while (offset < data.size()) {
        const uint8_t length = data[offset];
        if (length == 0) {
            // Directory records never cross sector boundaries, so jump to the next sector.
            offset = (offset / DISC_SECTOR + 1) * DISC_SECTOR;
            continue;
        }
        const size_t sectorRemaining = DISC_SECTOR - (offset % DISC_SECTOR);
        if (length < 34 || length > sectorRemaining || length > data.size() - offset) {
            SetError(error, "malformed directory record in " + label);
            return false;
        }
        const uint32_t start = ReadU32LE(data.data() + offset + 2);
        const uint32_t bytes = ReadU32LE(data.data() + offset + 10);
        const uint8_t flags = data[offset + 25];
        if ((flags & MULTI_EXTENT_FLAG) != 0) {
            SetError(error, "unsupported multi-extent record in " + label);
            return false;
        }
        const uint8_t nameLen = data[offset + 32];
        if (33u + nameLen > length) {
            SetError(error, "malformed directory name in " + label);
            return false;
        }
        const uint8_t *namePtr = data.data() + offset + 33;
        const bool isSpecial = (nameLen == 1 && (namePtr[0] == 0 || namePtr[0] == 1));
        if (!isSpecial) {
            for (size_t k = 0; k < nameLen; ++k) {
                if (namePtr[k] < 32) {
                    SetError(error, "invalid directory entry name in " + label);
                    return false;
                }
            }
            size_t cleanLen = 0;
            while (cleanLen < nameLen && namePtr[cleanLen] != ';')
                ++cleanLen;
            while (cleanLen > 0 && namePtr[cleanLen - 1] == '.')
                --cleanLen;
            if (cleanLen == 0) {
                SetError(error, "invalid directory entry name in " + label);
                return false;
            }
            std::string component;
            component.reserve(cleanLen);
            for (size_t k = 0; k < cleanLen; ++k) {
                const uint8_t ch = namePtr[k];
                if (ch == '/' || ch == '\\' || ch == ':' || ch < 32) {
                    SetError(error, "invalid directory entry name in " + label);
                    return false;
                }
                component.push_back(ToUpperAsciiChar(ch));
            }
            if (component == "." || component == "..") {
                SetError(error, "invalid directory entry name '" + component + "' in " + label);
                return false;
            }
            std::string entryPath = prefix + component;
            if (!seenPaths->insert(entryPath).second) {
                SetError(error, "corrupt directory " + label + ": duplicate path " + entryPath);
                return false;
            }

            if (flags & DIRECTORY_FLAG) {
                if (!WalkDirectory(start, bytes, entryPath + "/", depth + 1, visitedExtents,
                                   seenPaths, cumulativeBytes, error)) {
                    return false;
                }
            } else {
                FileEntry entry;
                entry.path = entryPath;
                entry.offset = static_cast<uint64_t>(start) * DISC_SECTOR;
                entry.size = static_cast<uint64_t>(bytes);
                files_[entryPath] = std::move(entry);
            }
        }
        offset += length;
    }
    return true;
}

bool DiscImage::HasFile(const std::string &path) const
{
    return files_.find(ToUpperAscii(path)) != files_.end();
}

bool DiscImage::Find(const std::string &path, FileEntry *out) const
{
    auto it = files_.find(ToUpperAscii(path));
    if (it == files_.end())
        return false;
    if (out)
        *out = it->second;
    return true;
}

bool DiscImage::Span(const std::string &path, FileEntry *out, std::string *error) const
{
    if (Find(path, out))
        return true;
    SetError(error, path + " is not on the disc");
    return false;
}

bool DiscImage::ReadRange(const FileEntry &entry, uint64_t offset, uint64_t size, uint8_t *dst,
                          std::string *error) const
{
    if (!file_) {
        SetError(error, "disc image is not open");
        return false;
    }
    if (offset > entry.size || size > entry.size - offset) {
        SetError(error, "read range out of bounds for " + entry.path);
        return false;
    }
    if (entry.offset > size_ || entry.size > size_ - entry.offset) {
        SetError(error, "image is truncated: " + entry.path + " (offset " +
                            std::to_string(entry.offset) + ", size " + std::to_string(entry.size) +
                            ") exceeds image size " + std::to_string(size_) + " bytes");
        return false;
    }
    if (size == 0)
        return true;
    if (!dst) {
        SetError(error, "output buffer is null");
        return false;
    }
    const uint64_t absOffset = entry.offset + offset;
    std::lock_guard<std::mutex> lock(ioMutex_);
    if (!SeekFile64(file_, absOffset, SEEK_SET) || !ReadExact(file_, dst, size)) {
        SetError(error, "image is truncated while reading " + entry.path);
        return false;
    }
    return true;
}

bool DiscImage::ReadRange(const FileEntry &entry, uint64_t offset, uint64_t size,
                          std::vector<uint8_t> *out, std::string *error) const
{
    if (!out) {
        SetError(error, "output buffer is null");
        return false;
    }
    if (!file_) {
        out->clear();
        SetError(error, "disc image is not open");
        return false;
    }
    if (offset > entry.size || size > entry.size - offset) {
        out->clear();
        SetError(error, "read range out of bounds for " + entry.path);
        return false;
    }
    if (entry.offset > size_ || entry.size > size_ - entry.offset) {
        out->clear();
        SetError(error, "image is truncated: " + entry.path + " (offset " +
                            std::to_string(entry.offset) + ", size " + std::to_string(entry.size) +
                            ") exceeds image size " + std::to_string(size_) + " bytes");
        return false;
    }
    if (size > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
        out->clear();
        SetError(error, "read size exceeds addressable memory for " + entry.path);
        return false;
    }
    if (size == 0) {
        out->clear();
        return true;
    }
    out->resize(static_cast<size_t>(size));
    if (!ReadRange(entry, offset, size, out->data(), error)) {
        out->clear();
        return false;
    }
    return true;
}

bool DiscImage::ReadFile(const FileEntry &entry, std::vector<uint8_t> *out,
                         std::string *error) const
{
    return ReadRange(entry, 0, entry.size, out, error);
}

bool DiscImage::ReadFile(const std::string &path, std::vector<uint8_t> *out,
                         std::string *error) const
{
    FileEntry entry;
    if (!Span(path, &entry, error))
        return false;
    return ReadRange(entry, 0, entry.size, out, error);
}

bool DiscImage::CopyFileTo(const FileEntry &entry, const std::string &destPath,
                           std::string *error) const
{
    if (!file_) {
        SetError(error, "disc image is not open");
        return false;
    }
    if (entry.offset > size_ || entry.size > size_ - entry.offset) {
        SetError(error, "image is truncated: " + entry.path + " (offset " +
                            std::to_string(entry.offset) + ", size " + std::to_string(entry.size) +
                            ") exceeds image size " + std::to_string(size_) + " bytes");
        return false;
    }
    std::vector<uint8_t> buffer(IO_CHUNK_BYTES);
    FILE *out = OpenFileWrite(destPath);
    if (!out) {
        SetError(error, "cannot open output file " + destPath);
        return false;
    }
    uint64_t offset = 0;
    while (offset < entry.size) {
        const uint64_t chunk = std::min<uint64_t>(IO_CHUNK_BYTES, entry.size - offset);
        if (!ReadRange(entry, offset, chunk, buffer.data(), error)) {
            std::fclose(out);
            PathUtil::RemoveFileUtf8(destPath);
            return false;
        }
        if (!WriteExact(out, buffer.data(), chunk)) {
            std::fclose(out);
            PathUtil::RemoveFileUtf8(destPath);
            SetError(error, "failed writing output file " + destPath);
            return false;
        }
        offset += chunk;
    }
    if (std::fclose(out) != 0) {
        PathUtil::RemoveFileUtf8(destPath);
        SetError(error, "failed closing output file " + destPath);
        return false;
    }
    return true;
}

bool DiscImage::CopyFileTo(const std::string &discPath, const std::string &destPath,
                           std::string *error) const
{
    FileEntry entry;
    if (!Span(discPath, &entry, error))
        return false;
    return CopyFileTo(entry, destPath, error);
}

bool IdentifyDisc(const DiscImage &disc, DiscInfo *info, std::string *error)
{
    if (!disc.HasFile("SYSTEM.CNF")) {
        SetError(error, "not a PlayStation 2 disc image: missing SYSTEM.CNF");
        return false;
    }
    std::vector<uint8_t> cnf;
    if (!disc.ReadFile("SYSTEM.CNF", &cnf, error))
        return false;

    DiscInfo parsed;
    if (!ParseSystemCnf(cnf.data(), cnf.size(), &parsed.bootFile, &parsed.serial, &parsed.version,
                        &parsed.vmode, error)) {
        return false;
    }
    const bool accepted = IsAcceptedSerial(parsed.serial, &parsed.region);
    parsed.verified = IsVerifiedRelease(parsed.serial, parsed.version);
    if (accepted && !parsed.verified) {
        const std::string verLabel =
            parsed.version.empty() ? "unknown version" : ("VER " + parsed.version);
        parsed.warning = "unverified GTA San Andreas release " + parsed.serial + " (" + verLabel +
                         "); conversion will proceed, but this release has not been verified on "
                         "this port";
    }
    if (info)
        *info = std::move(parsed);
    return true;
}

bool IdentifyDisc(const std::string &isoPath, DiscInfo *info, std::string *error)
{
    DiscImage disc;
    if (!disc.Open(isoPath, error))
        return false;
    return IdentifyDisc(disc, info, error);
}

bool ValidateDisc(const DiscImage &disc, DiscInfo *info,
                  const std::vector<std::string> *requiredFiles,
                  const std::vector<std::vector<std::string>> *requiredAlternatives,
                  std::string *error)
{
    DiscInfo parsed;
    if (!IdentifyDisc(disc, &parsed, error))
        return false;

    if (!IsAcceptedSerial(parsed.serial)) {
        SetError(error, "not a GTA San Andreas PS2 disc image: found " + parsed.serial + " (" +
                            parsed.bootFile + ")");
        return false;
    }

    // Reject images cut short before the declared volume size or any file extent.
    for (const auto &kv : disc.Files()) {
        const FileEntry &entry = kv.second;
        if (entry.offset > disc.FileSize() || entry.size > disc.FileSize() - entry.offset) {
            SetError(error, "image is truncated: " + entry.path + " (offset " +
                                std::to_string(entry.offset) + ", size " +
                                std::to_string(entry.size) + ") exceeds image size " +
                                std::to_string(disc.FileSize()) + " bytes");
            return false;
        }
    }
    if (disc.VolumeSize() != 0 && disc.VolumeSize() > disc.FileSize()) {
        SetError(error, "image is truncated: volume header declares " +
                            std::to_string(disc.VolumeSize()) + " bytes, but image size is " +
                            std::to_string(disc.FileSize()) + " bytes");
        return false;
    }

    const auto &expectedFiles = requiredFiles ? *requiredFiles : RequiredDiscFiles();
    const auto &expectedAlts =
        requiredAlternatives ? *requiredAlternatives : RequiredDiscAlternatives();

    std::vector<std::string> missing;
    if (!disc.HasFile(parsed.bootFile))
        missing.push_back(parsed.bootFile);
    for (const std::string &path : expectedFiles) {
        if (!disc.HasFile(path))
            missing.push_back(path);
    }
    for (const auto &group : expectedAlts) {
        bool found = false;
        for (const std::string &candidate : group) {
            if (disc.HasFile(candidate)) {
                found = true;
                break;
            }
        }
        if (!found)
            missing.push_back(JoinStrings(group, " or "));
    }

    if (requiredFiles == nullptr) {
        if (disc.HasFile("AUDIO/CONFIG/PAKFILES.DAT")) {
            std::vector<uint8_t> raw;
            if (!disc.ReadFile("AUDIO/CONFIG/PAKFILES.DAT", &raw, error))
                return false;
            std::vector<std::string> sfxNames;
            if (!ParseAudioPackNames(raw, PAK_FILE_RECORD_SIZE, "AUDIO/CONFIG/PAKFILES.DAT",
                                     &sfxNames, error)) {
                return false;
            }
            for (const std::string &name : sfxNames) {
                const std::string pakPath = "AUDIO/SFX/" + name + "01.PAK";
                if (!disc.HasFile(pakPath))
                    missing.push_back(pakPath);
            }
        }
        if (disc.HasFile("AUDIO/CONFIG/STRMPAKS.DAT")) {
            std::vector<uint8_t> raw;
            if (!disc.ReadFile("AUDIO/CONFIG/STRMPAKS.DAT", &raw, error))
                return false;
            std::vector<std::string> strmNames;
            if (!ParseAudioPackNames(raw, STRM_PAK_RECORD_SIZE, "AUDIO/CONFIG/STRMPAKS.DAT",
                                     &strmNames, error)) {
                return false;
            }
            for (const std::string &name : strmNames) {
                const std::string pakPath = "AUDIO/STREAMS/" + name + ".PAK";
                if (!disc.HasFile(pakPath))
                    missing.push_back(pakPath);
            }
        }
    }

    if (!missing.empty()) {
        SetError(error, "incomplete disc image: missing " + JoinStrings(missing, ", "));
        return false;
    }

    if (info)
        *info = std::move(parsed);
    return true;
}

bool ValidateDisc(const DiscImage &disc, DiscInfo *info, std::string *error)
{
    return ValidateDisc(disc, info, nullptr, nullptr, error);
}

bool ValidateDisc(const std::string &isoPath, DiscInfo *info, std::string *error)
{
    DiscImage disc;
    if (!disc.Open(isoPath, error))
        return false;
    return ValidateDisc(disc, info, nullptr, nullptr, error);
}

Archive::~Archive()
{
    Close();
}

Archive::Archive(Archive &&other) noexcept
    : path_(std::move(other.path_)),
      offset_(other.offset_),
      fileSize_(other.fileSize_),
      archiveEnd_(other.archiveEnd_),
      file_(other.file_),
      entries_(std::move(other.entries_))
{
    other.offset_ = 0;
    other.fileSize_ = 0;
    other.archiveEnd_ = 0;
    other.file_ = nullptr;
}

Archive &Archive::operator=(Archive &&other) noexcept
{
    if (this != &other) {
        Close();
        path_ = std::move(other.path_);
        offset_ = other.offset_;
        fileSize_ = other.fileSize_;
        archiveEnd_ = other.archiveEnd_;
        file_ = other.file_;
        entries_ = std::move(other.entries_);
        other.offset_ = 0;
        other.fileSize_ = 0;
        other.archiveEnd_ = 0;
        other.file_ = nullptr;
    }
    return *this;
}

void Archive::Close()
{
    if (file_) {
        std::fclose(file_);
        file_ = nullptr;
    }
    path_.clear();
    offset_ = 0;
    fileSize_ = 0;
    archiveEnd_ = 0;
    entries_.clear();
}

bool Archive::Open(const std::string &path, uint64_t offset, std::string *error)
{
    return OpenInternal(path, offset, false, 0, error);
}

bool Archive::Open(const std::string &path, uint64_t offset, uint64_t archiveSize,
                   std::string *error)
{
    return OpenInternal(path, offset, true, archiveSize, error);
}

bool Archive::OpenInternal(const std::string &path, uint64_t offset, bool hasArchiveSize,
                           uint64_t archiveSize, std::string *error)
{
    Close();
    path_ = path;
    offset_ = offset;
    file_ = OpenFileRead(path);
    if (!file_) {
        SetError(error, "cannot open archive " + path);
        return false;
    }
    if (!SeekFile64(file_, 0, SEEK_END) || !TellFile64(file_, &fileSize_)) {
        Close();
        SetError(error, "cannot determine size of archive " + path);
        return false;
    }
    if (offset > fileSize_) {
        Close();
        SetError(error, "no archive at " + std::to_string(offset) + " of " + path);
        return false;
    }
    if (hasArchiveSize) {
        if (archiveSize > fileSize_ - offset) {
            Close();
            SetError(error, "archive span exceeds file size of " + path);
            return false;
        }
        archiveEnd_ = offset + archiveSize;
    } else {
        archiveEnd_ = fileSize_;
    }
    if (8u > archiveEnd_ - offset) {
        Close();
        SetError(error, "no archive at " + std::to_string(offset) + " of " + path);
        return false;
    }
    uint8_t header[8];
    if (!SeekFile64(file_, offset, SEEK_SET) || !ReadExact(file_, header, 8) ||
        std::memcmp(header, IMG_MAGIC, 4) != 0) {
        Close();
        SetError(error, "no archive at " + std::to_string(offset) + " of " + path);
        return false;
    }
    const uint32_t count = ReadU32LE(header + 4);
    const uint64_t avail = archiveEnd_ - offset - 8u;
    if (static_cast<uint64_t>(count) > avail / IMG_ENTRY_SIZE) {
        Close();
        SetError(error, "truncated archive directory at " + std::to_string(offset) + " of " + path);
        return false;
    }
    if (count > MAX_ARCHIVE_ENTRIES) {
        Close();
        SetError(error, "archive entry count exceeds maximum supported limit");
        return false;
    }
    const uint64_t dirBytes = static_cast<uint64_t>(count) * IMG_ENTRY_SIZE;
    if (dirBytes > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
        Close();
        SetError(error, "truncated archive directory at " + std::to_string(offset) + " of " + path);
        return false;
    }
    std::vector<uint8_t> directory(static_cast<size_t>(dirBytes));
    if (dirBytes > 0 && !ReadExact(file_, directory.data(), dirBytes)) {
        Close();
        SetError(error, "truncated archive directory at " + std::to_string(offset) + " of " + path);
        return false;
    }
    const uint64_t headerEnd = 8u + dirBytes;
    entries_.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t *rec = directory.data() + static_cast<size_t>(i) * IMG_ENTRY_SIZE;
        ArchiveEntry entry;
        entry.sector = ReadU32LE(rec);
        const uint16_t streamingSize = ReadU16LE(rec + 4);
        const uint16_t realSize = ReadU16LE(rec + 6);
        entry.sectors = realSize != 0 ? realSize : streamingSize;
        size_t nameLen = 0;
        while (nameLen < 24 && rec[8 + nameLen] != 0)
            ++nameLen;
        entry.name.assign(reinterpret_cast<const char *>(rec + 8), nameLen);
        if (static_cast<uint64_t>(entry.sector) * IMG_SECTOR < headerEnd) {
            Close();
            SetError(error, "archive entry overlaps header/directory: " + entry.name);
            return false;
        }
        entries_.push_back(std::move(entry));
    }
    return true;
}

bool Archive::ReadEntry(const ArchiveEntry &entry, std::vector<uint8_t> *out,
                        std::string *error) const
{
    if (!out) {
        SetError(error, "output buffer is null");
        return false;
    }
    if (!file_) {
        out->clear();
        SetError(error, "archive is not open");
        return false;
    }
    const uint64_t relOffset = static_cast<uint64_t>(entry.sector) * IMG_SECTOR;
    const uint64_t byteSize = static_cast<uint64_t>(entry.sectors) * IMG_SECTOR;
    const uint64_t spanSize = archiveEnd_ - offset_;
    if (relOffset > spanSize || byteSize > spanSize - relOffset) {
        out->clear();
        SetError(error, "truncated archive entry " + entry.name);
        return false;
    }
    if (byteSize > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
        out->clear();
        SetError(error, "archive entry size exceeds addressable memory: " + entry.name);
        return false;
    }
    const uint64_t byteOffset = offset_ + relOffset;
    if (byteSize == 0) {
        out->clear();
        return true;
    }
    out->resize(static_cast<size_t>(byteSize));
    if (!SeekFile64(file_, byteOffset, SEEK_SET) || !ReadExact(file_, out->data(), byteSize)) {
        out->clear();
        SetError(error, "truncated archive entry " + entry.name);
        return false;
    }
    return true;
}

ArchiveWriter::~ArchiveWriter()
{
    Abort();
}

ArchiveWriter::ArchiveWriter(ArchiveWriter &&other) noexcept
    : path_(std::move(other.path_)),
      file_(other.file_),
      expectedCount_(other.expectedCount_),
      reservedHeaderBytes_(other.reservedHeaderBytes_),
      sector_(other.sector_),
      failed_(other.failed_),
      directory_(std::move(other.directory_))
{
    other.path_.clear();
    other.file_ = nullptr;
    other.expectedCount_ = 0;
    other.reservedHeaderBytes_ = 0;
    other.sector_ = 0;
    other.failed_ = false;
}

ArchiveWriter &ArchiveWriter::operator=(ArchiveWriter &&other) noexcept
{
    if (this != &other) {
        Abort();
        path_ = std::move(other.path_);
        file_ = other.file_;
        expectedCount_ = other.expectedCount_;
        reservedHeaderBytes_ = other.reservedHeaderBytes_;
        sector_ = other.sector_;
        failed_ = other.failed_;
        directory_ = std::move(other.directory_);
        other.path_.clear();
        other.file_ = nullptr;
        other.expectedCount_ = 0;
        other.reservedHeaderBytes_ = 0;
        other.sector_ = 0;
        other.failed_ = false;
    }
    return *this;
}

void ArchiveWriter::Abort()
{
    if (file_) {
        std::fclose(file_);
        file_ = nullptr;
    }
    std::string pathToRemove = std::move(path_);
    path_.clear();
    expectedCount_ = 0;
    reservedHeaderBytes_ = 0;
    sector_ = 0;
    failed_ = false;
    directory_.clear();
    if (!pathToRemove.empty())
        PathUtil::RemoveFileUtf8(pathToRemove);
}

bool ArchiveWriter::Open(const std::string &path, uint32_t expectedCount, std::string *error)
{
    Abort();
    if (expectedCount > MAX_ARCHIVE_ENTRIES) {
        SetError(error, "archive entry count exceeds maximum supported limit");
        return false;
    }
    const uint64_t headerBytes = 8u + static_cast<uint64_t>(expectedCount) * IMG_ENTRY_SIZE;
    const uint64_t reservedSectors = (headerBytes + IMG_SECTOR - 1u) / IMG_SECTOR;
    const uint64_t reservedBytes = reservedSectors * IMG_SECTOR;
    if (reservedBytes > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
        SetError(error, "archive header size exceeds addressable memory");
        return false;
    }
    file_ = OpenFileWrite(path);
    if (!file_) {
        SetError(error, "cannot open archive for writing: " + path);
        return false;
    }
    path_ = path;
    expectedCount_ = expectedCount;
    reservedHeaderBytes_ = reservedBytes;
    sector_ = reservedSectors;
    directory_.reserve(static_cast<size_t>(expectedCount) * IMG_ENTRY_SIZE);

    std::vector<uint8_t> zeros(static_cast<size_t>(reservedBytes), 0);
    if (!WriteExact(file_, zeros.data(), zeros.size())) {
        Abort();
        SetError(error, "failed reserving archive header in " + path);
        return false;
    }
    return true;
}

bool ArchiveWriter::SetExpectedCount(uint32_t count, std::string *error)
{
    if (!file_) {
        SetError(error, "archive writer is not open");
        return false;
    }
    if (count > MAX_ARCHIVE_ENTRIES ||
        8u + static_cast<uint64_t>(count) * IMG_ENTRY_SIZE > reservedHeaderBytes_) {
        SetError(error, "expected archive entry count exceeds reserved header capacity");
        return false;
    }
    expectedCount_ = count;
    return true;
}

bool ArchiveWriter::Add(const std::string &name, const uint8_t *data, size_t size,
                        std::string *error)
{
    if (!file_) {
        SetError(error, "archive writer is not open");
        return false;
    }
    if (failed_) {
        SetError(error, "archive writer is poisoned after an earlier write failure");
        return false;
    }
    if (size > 0 && !data) {
        SetError(error, "archive entry buffer is null for " + name);
        return false;
    }
    const uint64_t size64 = static_cast<uint64_t>(size);
    const uint64_t sectors64 = size64 / IMG_SECTOR + (size64 % IMG_SECTOR != 0u ? 1u : 0u);
    if (sectors64 > 0xFFFFu) {
        SetError(error, name + " is too large for an archive entry");
        return false;
    }
    if (name.empty()) {
        SetError(error, "archive entry name must not be empty");
        return false;
    }
    if (name.size() > 23) {
        SetError(error, name + " is too long for an archive entry");
        return false;
    }
    if (name.find('\0') != std::string::npos) {
        SetError(error, "archive entry name contains embedded NUL byte");
        return false;
    }
    if (8u + static_cast<uint64_t>(directory_.size()) + IMG_ENTRY_SIZE > reservedHeaderBytes_) {
        SetError(error, "archive entry count exceeds reserved header capacity");
        return false;
    }
    if (sector_ > std::numeric_limits<uint32_t>::max() ||
        sectors64 > static_cast<uint64_t>(std::numeric_limits<uint32_t>::max()) - sector_) {
        SetError(error, name + " exceeds 32-bit archive sector range");
        return false;
    }

    if (size > 0 && !WriteExact(file_, data, size)) {
        failed_ = true;
        SetError(error, "failed writing archive entry " + name);
        return false;
    }
    const size_t pad = static_cast<size_t>(sectors64 * IMG_SECTOR - size64);
    if (pad > 0) {
        static const uint8_t kZeroSector[IMG_SECTOR] = {0};
        if (!WriteExact(file_, kZeroSector, pad)) {
            failed_ = true;
            SetError(error, "failed writing archive padding for " + name);
            return false;
        }
    }

    uint8_t rec[IMG_ENTRY_SIZE];
    std::memset(rec, 0, sizeof(rec));
    WriteU32LE(rec, static_cast<uint32_t>(sector_));
    WriteU16LE(rec + 4, static_cast<uint16_t>(sectors64));
    WriteU16LE(rec + 6, 0);
    std::memcpy(rec + 8, name.data(), name.size());
    directory_.insert(directory_.end(), rec, rec + IMG_ENTRY_SIZE);
    sector_ += sectors64;
    return true;
}

bool ArchiveWriter::Add(const std::string &name, const std::vector<uint8_t> &data,
                        std::string *error)
{
    return Add(name, data.data(), data.size(), error);
}

bool ArchiveWriter::Close(std::string *error)
{
    if (!file_) {
        SetError(error, "archive writer is not open");
        return false;
    }
    if (failed_) {
        Abort();
        SetError(error, "archive writer is poisoned after an earlier write failure");
        return false;
    }
    const uint32_t written = WrittenCount();
    if (written != expectedCount_) {
        SetError(error, std::to_string(written) + " entries written, " +
                            std::to_string(expectedCount_) + " announced");
        return false;
    }
    if (8u + static_cast<uint64_t>(directory_.size()) > reservedHeaderBytes_) {
        Abort();
        SetError(error, "archive directory exceeds reserved header capacity");
        return false;
    }
    uint8_t header[8];
    std::memcpy(header, IMG_MAGIC, 4);
    WriteU32LE(header + 4, expectedCount_);
    if (!SeekFile64(file_, 0, SEEK_SET) || !WriteExact(file_, header, 8) ||
        (!directory_.empty() && !WriteExact(file_, directory_.data(), directory_.size()))) {
        Abort();
        SetError(error, "failed writing archive directory");
        return false;
    }
    FILE *handle = file_;
    std::string finalPath = std::move(path_);
    file_ = nullptr;
    path_.clear();
    expectedCount_ = 0;
    reservedHeaderBytes_ = 0;
    sector_ = 0;
    directory_.clear();
    if (std::fclose(handle) != 0) {
        if (!finalPath.empty())
            PathUtil::RemoveFileUtf8(finalPath);
        SetError(error, "failed closing archive file");
        return false;
    }
    return true;
}

}  // namespace Ps2
