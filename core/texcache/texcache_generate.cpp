// Resumable console texture cache generation over read-only sources.

#include "texcache_generate.h"

#include <errno.h>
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
#include <io.h>
#else
#include <dirent.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>


namespace TexCache {

namespace {

const uint32_t MAX_SECTORS = 1u << 24;
const uint32_t CHUNK_HEAD_BYTES = 12;
// Folders below models/ that are searched
const int MAX_DEPTH = 8;

uint32_t Sectors(uint64_t bytes)
{
    return (uint32_t)((bytes + SECTOR_BYTES - 1) / SECTOR_BYTES);
}

char *Duplicate(const char *text)
{
    size_t length = strlen(text) + 1;
    char *copy = (char *)malloc(length);
    if (copy)
        memcpy(copy, text, length);
    return copy;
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

bool IsPathSeparator(char value)
{
#ifdef _WIN32
    return value == '/' || value == '\\';
#else
    return value == '/';
#endif
}

const char *LastSeparator(const char *path)
{
    const char *slash = strrchr(path, '/');
#ifdef _WIN32
    const char *backslash = strrchr(path, '\\');
    if (backslash && (!slash || backslash > slash))
        return backslash;
#endif
    return slash;
}

void JoinPath(char *output, size_t bytes, const char *left, const char *right)
{
    size_t leftLen = strlen(left);
    bool hasSep = leftLen > 0 && IsPathSeparator(left[leftLen - 1]);
    snprintf(output, bytes, (!leftLen || hasSep || !right[0]) ? "%s%s" : "%s/%s", left, right);
}

bool SeekTo(FILE *file, uint64_t offset)
{
#ifdef _WIN32
    return (int64_t)offset >= 0 && _fseeki64(file, (int64_t)offset, SEEK_SET) == 0;
#else
    return fseek(file, (long)offset, SEEK_SET) == 0;
#endif
}

bool SameName(const char *left, const char *right)
{
    char a[25], b[25];
    memcpy(a, left, 24);
    memcpy(b, right, 24);
    a[24] = b[24] = '\0';
    return CompareNoCase(a, b) == 0;
}

void SetName(PackSlot *slot, const char *name)
{
    memset(slot->name, 0, sizeof(slot->name));
    strncpy(slot->name, name, sizeof(slot->name));
}

bool ReadAt(FILE *file, uint64_t offset, void *data, size_t bytes)
{
    if (!SeekTo(file, offset))
        return false;
    return fread(data, 1, bytes, file) == bytes;
}

bool FileBytes(FILE *file, uint64_t *bytes)
{
#ifdef _WIN32
    if (_fseeki64(file, 0, SEEK_END) != 0)
        return false;
    int64_t end = _ftelli64(file);
    if (end < 0)
        return false;
    *bytes = (uint64_t)end;
    return true;
#else
    if (fseek(file, 0, SEEK_END) != 0)
        return false;
    long end = ftell(file);
    if (end < 0)
        return false;
    *bytes = (uint64_t)end;
    return true;
#endif
}

int WriteError(int savedErrno)
{
#ifdef _WIN32
    return savedErrno == ENOSPC ? ERR_NO_SPACE : ERR_TRUNCATED;
#else
    return (savedErrno == ENOSPC || savedErrno == EFBIG) ? ERR_NO_SPACE : ERR_TRUNCATED;
#endif
}

bool SyncFile(FILE *file)
{
#ifdef _WIN32
    return fflush(file) == 0 && _commit(_fileno(file)) == 0;
#else
    return fflush(file) == 0 && fsync(fileno(file)) == 0;
#endif
}

uint64_t RetrySourceTag(const GenerateSource &source)
{
    return source.kind == SECTION_LOOSE ? source.bytes : (source.directoryHash ^ source.bytes);
}

// Header and tables of a cache this build can use
// - same format major and conversion version
// - OK without tables: no such file, or one that holds nothing usable
// - a checksummed header with another format major keeps formatMajor and generator
// - not OK: a read or an allocation failed, so its content is unknown
int ReadCache(const char *path, PackHeader *header, uint64_t *fileBytes, uint8_t **tables, const char **reason)
{
    // Unreadable or invalid cache headers leave formatMajor and generator as zero.
    memset(header, 0, sizeof(*header));
    *tables = NULL;
    FILE *file = fopen(path, "rb");
    if (!file) {
        bool missing = errno == ENOENT;
        *reason = missing ? "missing" : "unreadable";
        return missing ? OK : ERR_TRUNCATED;
    }
    uint8_t head[HEADER_BYTES];
    int status = OK;
    *reason = "header";
    if (!FileBytes(file, fileBytes) || (*fileBytes >= sizeof(head) && !ReadAt(file, 0, head, sizeof(head)))) {
        status = ERR_TRUNCATED;
    } else if (*fileBytes < sizeof(head)) {
        memset(header, 0, sizeof(*header));
    } else {
        int headStatus = ReadHeader(head, sizeof(head), header);
        if (headStatus == ERR_VERSION) {
            *reason = "format version";
        } else if (headStatus != OK) {
            memset(header, 0, sizeof(*header));
        } else {
            *reason = "conversion version";
            if (header->conversionMajor == CONVERSION_MAJOR && header->conversionMinor == CONVERSION_MINOR &&
                header->conversionPatch == CONVERSION_PATCH) {
                *reason = "truncated tables";
                size_t bytes = (size_t)header->dataSector * SECTOR_BYTES;
                if ((uint64_t)bytes <= *fileBytes) {
                    *tables = (uint8_t *)malloc(bytes);
                    status = !*tables ? ERR_MEMORY : ReadAt(file, 0, *tables, bytes) ? OK : ERR_TRUNCATED;
                }
            }
        }
    }
    fclose(file);
    if (status != OK) {
        free(*tables);
        *tables = NULL;
        *reason = "unreadable";
    }
    return status;
}

// No file by this name, as opposed to one that cannot be reached
bool NoSuchFile(int error)
{
    return error == ENOENT || error == ENOTDIR || error == EINVAL || error == ENAMETOOLONG;
}

// The last chunk of an entry shows that its data was copied to the end
bool EntryWritten(FILE *file, const PackSlot &slot, bool *readFailed)
{
    uint8_t tail[CHUNK_HEAD_BYTES];
    if (slot.nativeBytes < sizeof(tail))
        return false;
    uint64_t end = (uint64_t)slot.nativeSector * SECTOR_BYTES + slot.nativeBytes;
    if (!ReadAt(file, end - sizeof(tail), tail, sizeof(tail))) {
        *readFailed = true;
        return false;
    }
    return Read32(tail) == RW_EXTENSION && !Read32(tail + 4);
}

// An entry that no conversion can give
// - earlier versions stored the range error for entries past a cut archive's end
// - no source is refused with that error, so such an entry is open
bool SlotRefused(const PackSlot &slot)
{
    return slot.state == SLOT_UNSUPPORTED && slot.status != ERR_RANGE;
}

bool SectorOrder(const PackSlot &left, const PackSlot &right)
{
    return left.nativeSector < right.nativeSector;
}

// The copy of a cache stopped before its last entry
// - a short file misses entries
// - a file sized beforehand holds blank or old data after the copied part
// - then fileBytes becomes the end of that part, found in a few reads
// - a failed read shows nothing, and the file counts as whole
bool FindCopyEnd(const char *path, const PackHeader &header, const uint8_t *tables, uint64_t *fileBytes)
{
    const uint8_t *records = tables + (size_t)header.slotTableSector * SECTOR_BYTES;
    PackSlot *entries = (PackSlot *)malloc((header.slotCount ? header.slotCount : 1) * sizeof(PackSlot));
    uint32_t high = 0;
    for (uint32_t i = 0; entries && i < header.slotCount; i++)
        if (ReadSlot(records + i * SLOT_BYTES, &entries[high]) == OK && SlotUsable(entries[high]))
            high++;
    FILE *file = high ? fopen(path, "rb") : NULL;
    bool stopped = false, readFailed = false;
    if (file) {
        std::sort(entries, entries + high, SectorOrder);
        stopped = !SlotInFile(entries[high - 1], *fileBytes) || !EntryWritten(file, entries[high - 1], &readFailed);
    }
    if (stopped) {
        uint32_t low = 0;
        while (low < high) {
            uint32_t middle = low + (high - low) / 2;
            if (SlotInFile(entries[middle], *fileBytes) && EntryWritten(file, entries[middle], &readFailed))
                low = middle + 1;
            else
                high = middle;
        }
        uint64_t end = low ? (uint64_t)entries[low - 1].nativeSector + entries[low - 1].nativeSectors
                           : (uint64_t)header.dataSector;
        stopped = !readFailed;
        if (stopped)
            *fileBytes = end * SECTOR_BYTES;
    }
    if (file)
        fclose(file);
    free(entries);
    return stopped;
}

// Removes path only if its header names maker
bool RemoveIfMadeBy(const char *path, uint16_t maker)
{
    FILE *file = fopen(path, "rb");
    if (!file)
        return false;
    uint8_t head[HEADER_BYTES];
    PackHeader header;
    bool own = ReadAt(file, 0, head, sizeof(head)) && ReadHeader(head, sizeof(head), &header) == OK &&
               header.generator == maker;
    fclose(file);
    return own && remove(path) == 0;
}

// Growable list of malloc'd strings
// - stores optional pre-listed byte sizes per entry
struct Names {
    char **items;
    uint64_t *bytes;
    size_t count;
    size_t capacity;
};

bool AddName(Names *names, const char *text, uint64_t bytes = UNLISTED_BYTES)
{
    if (names->count == names->capacity) {
        size_t capacity = names->capacity ? names->capacity * 2 : 64;
        char **grown = (char **)realloc(names->items, capacity * sizeof(char *));
        if (!grown)
            return false;
        names->items = grown;
        uint64_t *sizes = (uint64_t *)realloc(names->bytes, capacity * sizeof(uint64_t));
        if (!sizes)
            return false;
        names->bytes = sizes;
        names->capacity = capacity;
    }
    char *copy = Duplicate(text);
    if (!copy)
        return false;
    names->bytes[names->count] = bytes;
    names->items[names->count++] = copy;
    return true;
}

void FreeNames(Names *names)
{
    for (size_t i = 0; i < names->count; i++)
        free(names->items[i]);
    free(names->items);
    free(names->bytes);
    names->items = NULL;
    names->bytes = NULL;
    names->count = names->capacity = 0;
}

// Collect directory entries and pre-listed file sizes from lister.
struct Listing {
    Names *children;
    Names *kinds;
    bool ok;
};

bool AddListed(void *context, const char *name, bool directory, uint64_t bytes)
{
    Listing *listing = (Listing *)context;
    if (!strcmp(name, ".") || !strcmp(name, ".."))
        return true;
    listing->ok = listing->ok && AddName(listing->children, name, directory ? UNLISTED_BYTES : bytes) &&
                  AddName(listing->kinds, directory ? "d" : "f");
    return listing->ok;
}

#ifdef _WIN32
bool IsDirectory(const char *path)
{
    DWORD attrs = GetFileAttributesA(path);
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

bool IsFile(const char *path)
{
    DWORD attrs = GetFileAttributesA(path);
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

bool PathExists(const char *path)
{
    return GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES;
}
#else
bool IsDirectory(const char *path)
{
    struct stat info;
    return stat(path, &info) == 0 && S_ISDIR(info.st_mode);
}

bool IsFile(const char *path)
{
    struct stat info;
    return stat(path, &info) == 0 && S_ISREG(info.st_mode);
}

bool PathExists(const char *path)
{
    struct stat info;
    return stat(path, &info) == 0;
}
#endif

// Relative path with the stored spelling, or false
bool ResolveCase(const char *root, const char *relative, char *output, size_t bytes)
{
    char normalized[256];
    NormalizePath(relative, normalized, sizeof(normalized));
    char current[512];
    size_t used = 0;
    output[0] = '\0';
    // One stat where the names open as written
    // - the SD card's FAT ignores case
    JoinPath(current, sizeof(current), root, normalized);
    if (PathExists(current) && strlen(normalized) < bytes) {
        strcpy(output, normalized);
        return output[0] != '\0';
    }
    const char *part = normalized;
    while (*part) {
        const char *end = strchr(part, '/');
        size_t length = end ? (size_t)(end - part) : strlen(part);
        JoinPath(current, sizeof(current), root, output);
#ifdef _WIN32
        char pattern[520];
        size_t currentLen = strlen(current);
        bool hasSep = currentLen > 0 && IsPathSeparator(current[currentLen - 1]);
        int patternLen = snprintf(pattern, sizeof(pattern), hasSep ? "%s*" : "%s\\*", current);
        WIN32_FIND_DATAA entry;
        HANDLE handle =
            (patternLen > 0 && (size_t)patternLen < sizeof(pattern)) ? FindFirstFileA(pattern, &entry) : INVALID_HANDLE_VALUE;
        bool found = false;
        if (handle != INVALID_HANDLE_VALUE) {
            do {
                if (strlen(entry.cFileName) == length && CompareNoCaseN(entry.cFileName, part, length) == 0) {
                    int written = snprintf(output + used, bytes - used, "%s%s", used ? "/" : "", entry.cFileName);
                    found = written > 0 && (size_t)written < bytes - used;
                    used += found ? (size_t)written : 0;
                }
            } while (!found && FindNextFileA(handle, &entry));
            FindClose(handle);
        }
#else
        DIR *directory = opendir(current);
        bool found = false;
        while (directory && !found) {
            struct dirent *entry = readdir(directory);
            if (!entry)
                break;
            if (strlen(entry->d_name) == length && CompareNoCaseN(entry->d_name, part, length) == 0) {
                int written = snprintf(output + used, bytes - used, "%s%s", used ? "/" : "", entry->d_name);
                found = written > 0 && (size_t)written < bytes - used;
                used += found ? (size_t)written : 0;
            }
        }
        if (directory)
            closedir(directory);
#endif
        if (!found)
            return false;
        part = end ? end + 1 : part + length;
    }
    return used > 0;
}

// Dictionaries under a directory, relative paths
// - preserves pre-listed sizes
// - opened stays false when the top folder does not exist by this name
// - a folder that cannot be listed ends the walk with false
// - deeper folders are reported and left out
bool WalkTxd(const char *root, const char *relative, Names *files, int depth, ListDirectory lister,
             ReportSkipped skipped, bool *opened)
{
    char path[512];
    JoinPath(path, sizeof(path), root, relative);
    Names children = {NULL, NULL, 0, 0};
    // Listed type, or a stat where unknown
    Names kinds = {NULL, NULL, 0, 0};
    bool ok = true;
    Listing listing = {&children, &kinds, true};
    *opened = lister && lister(path, AddListed, &listing);
    if (*opened) {
        ok = listing.ok;
    } else {
        // A partial listing is dropped
        FreeNames(&kinds);
        FreeNames(&children);
#ifdef _WIN32
        if (!IsDirectory(path))
            return !depth;
        *opened = true;
        char pattern[520];
        size_t pathLen = strlen(path);
        bool hasSep = pathLen > 0 && IsPathSeparator(path[pathLen - 1]);
        int patternLen = snprintf(pattern, sizeof(pattern), hasSep ? "%s*" : "%s\\*", path);
        if (patternLen <= 0 || (size_t)patternLen >= sizeof(pattern))
            return false;
        WIN32_FIND_DATAA entry;
        HANDLE handle = FindFirstFileA(pattern, &entry);
        if (handle != INVALID_HANDLE_VALUE) {
            do {
                if (!strcmp(entry.cFileName, ".") || !strcmp(entry.cFileName, ".."))
                    continue;
                bool reparse = (entry.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
                bool isDir = (entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                uint64_t size =
                    (isDir || reparse) ? UNLISTED_BYTES : (((uint64_t)entry.nFileSizeHigh << 32) | entry.nFileSizeLow);
                const char *kind = reparse ? "?" : (isDir ? "d" : "f");
                ok = ok && AddName(&children, entry.cFileName, size) && AddName(&kinds, kind);
            } while (ok && FindNextFileA(handle, &entry));
            ok = ok && GetLastError() == ERROR_NO_MORE_FILES;
            FindClose(handle);
        } else {
            ok = GetLastError() == ERROR_FILE_NOT_FOUND;
        }
#else
        DIR *directory = opendir(path);
        if (!directory)
            return !depth && NoSuchFile(errno);
        *opened = true;
        for (;;) {
            errno = 0;
            struct dirent *entry = readdir(directory);
            if (!entry) {
                // The console ends a folder with ENOENT
                ok = ok && (!errno || errno == ENOENT);
                break;
            }
            if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
                continue;
            const char *kind = entry->d_type == DT_DIR ? "d" : entry->d_type == DT_REG ? "f" : "?";
            ok = ok && AddName(&children, entry->d_name) && AddName(&kinds, kind);
        }
        closedir(directory);
#endif
    }
    for (size_t i = 0; ok && i < children.count; i++) {
        const char *name = children.items[i];
        char child[512], full[512];
        JoinPath(child, sizeof(child), relative, name);
        JoinPath(full, sizeof(full), root, child);
        size_t length = strlen(name);
        bool txd = length > 4 && CompareNoCase(name + length - 4, ".txd") == 0;
        char kind = kinds.items[i][0];
        bool below = false;
        if (kind == 'd' || (kind == '?' && IsDirectory(full))) {
            if (depth < MAX_DEPTH)
                ok = WalkTxd(root, child, files, depth + 1, lister, skipped, &below);
            else if (skipped)
                skipped(child, "too many folders deep");
        } else if (txd && (kind == 'f' || (kind == '?' && IsFile(full)))) {
            ok = AddName(files, child, children.bytes[i]);
        }
    }
    FreeNames(&kinds);
    FreeNames(&children);
    return ok;
}

struct NormalizedOrder {
    bool operator()(const char *left, const char *right) const
    {
        char a[256], b[256];
        NormalizePath(left, a, sizeof(a));
        NormalizePath(right, b, sizeof(b));
        int order = strcmp(a, b);
        return order ? order < 0 : strcmp(left, right) < 0;
    }
};

// Sort index array so pre-listed file sizes follow their names.
struct NamesOrder {
    const Names *names;
    bool operator()(size_t left, size_t right) const
    {
        return NormalizedOrder()(names->items[left], names->items[right]);
    }
};

struct EntryOrder {
    const ImgEntry *entries;
    bool operator()(uint32_t left, uint32_t right) const
    {
        if (entries[left].sector != entries[right].sector)
            return entries[left].sector < entries[right].sector;
        int names = CompareNoCase(entries[left].name, entries[right].name);
        return names ? names < 0 : left < right;
    }
};

}  // namespace

CacheGenerator::CacheGenerator(int encoder, uint16_t generator)
    : encoder_(encoder), generator_(generator), sources_(NULL), sourceCount_(0), sourceCapacity_(0), items_(NULL),
      itemCount_(0), itemCapacity_(0), onlyCount_(0), badReason_(""), leftOut_(NULL), leftOutCount_(0),
      leftOutCapacity_(0), lister_(NULL), skipped_(NULL), proceed_(NULL), target_(TARGET_COMPLETE), reason_(""),
      cachePath_(NULL), temporaryPath_(NULL), file_(NULL), appendSector_(0), clearCanonical_(false),
      rewriteSections_(false), staleSlots_(false), publish_(false), keepAbsent_(false), pendingCopies_(0),
      prepared_(false), removeTemporary_(false), cacheUsable_(false), replaceCache_(false), copyStopped_(false),
      copiedBytes_(0), removedTemporary_(false), foreignPath_(NULL), pendingCount_(0), pendingBytes_(0), cursor_(0),
      pass_(GENERATE_COPY), copyFile_(NULL), copySections_(NULL), copySlots_(NULL), copySlotValid_(NULL),
      retryPath_(NULL), appVersion_(NULL), maxRetries_(MAX_LAUNCH_RETRIES), retries_(NULL), retryCount_(0),
      retryCapacity_(0), retriesDirty_(false), givenUpCount_(0), writable_(false), resumedTemporary_(false),
      promoteTemporary_(false)
{
    badSource_[0] = '\0';
    memset(&header_, 0, sizeof(header_));
    memset(&copyHeader_, 0, sizeof(copyHeader_));
}

CacheGenerator::~CacheGenerator()
{
    Finish();
    FreeRetries();
    free(retryPath_);
    free(appVersion_);
    for (uint32_t i = 0; i < sourceCount_; i++)
        free(sources_[i].fullPath);
    free(sources_);
    free(items_);
    free(leftOut_);
    free(cachePath_);
    free(temporaryPath_);
    for (uint32_t i = 0; i < onlyCount_; i++)
        free(only_[i]);
}

void CacheGenerator::SetRetryFile(const char *retryPath, const char *appVersion, uint32_t maxRetries)
{
    free(retryPath_);
    free(appVersion_);
    retryPath_ = retryPath && retryPath[0] ? Duplicate(retryPath) : NULL;
    appVersion_ = appVersion && appVersion[0] ? Duplicate(appVersion) : NULL;
    maxRetries_ = maxRetries ? maxRetries : MAX_LAUNCH_RETRIES;
}

void CacheGenerator::FreeRetries()
{
    free(retries_);
    retries_ = NULL;
    retryCount_ = 0;
    retryCapacity_ = 0;
}

bool CacheGenerator::LoadRetries()
{
    FreeRetries();
    if (!retryPath_ || !retryPath_[0])
        return false;
    FILE *file = fopen(retryPath_, "rb");
    if (!file)
        return false;
    char line[256];
    const char *expectedVersion = (appVersion_ && appVersion_[0]) ? appVersion_ : "0";
    if (!fgets(line, sizeof(line), file)) {
        fclose(file);
        retriesDirty_ = true;
        return false;
    }
    size_t len = strlen(line);
    while (len && (line[len - 1] == '\n' || line[len - 1] == '\r'))
        line[--len] = '\0';
    static const char PREFIX[] = "SA3DSTXR 1 ";
    if (strncmp(line, PREFIX, sizeof(PREFIX) - 1) != 0 || strcmp(line + sizeof(PREFIX) - 1, expectedVersion) != 0) {
        fclose(file);
        // Drop stale retry entries when the app version changes or header is invalid.
        retriesDirty_ = true;
        return false;
    }
    while (fgets(line, sizeof(line), file)) {
        len = strlen(line);
        while (len && (line[len - 1] == '\n' || line[len - 1] == '\r'))
            line[--len] = '\0';
        char *tab1 = strchr(line, '\t');
        if (!tab1)
            continue;
        *tab1 = '\0';
        char *path = tab1 + 1;
        char *tab2 = strchr(path, '\t');
        if (!tab2)
            continue;
        *tab2 = '\0';
        char *name = tab2 + 1;
        unsigned failures = 0, kind = 0, sector = 0, sectors = 0;
        unsigned long long tag = 0;
        if (sscanf(line, "%u %u %u %u %llx", &failures, &kind, &sector, &sectors, &tag) != 5)
            continue;
        if (!failures || !path[0] || !name[0] || strlen(path) >= sizeof(((GenerateSource *)0)->path))
            continue;
        if (retryCount_ == retryCapacity_) {
            uint32_t capacity = retryCapacity_ ? retryCapacity_ * 2 : 16;
            RetryRecord *grown = (RetryRecord *)realloc(retries_, capacity * sizeof(RetryRecord));
            if (!grown)
                break;
            retries_ = grown;
            retryCapacity_ = capacity;
        }
        RetryRecord &rec = retries_[retryCount_++];
        memset(&rec, 0, sizeof(rec));
        strcpy(rec.path, path);
        strncpy(rec.name, name, sizeof(rec.name));
        rec.kind = kind;
        rec.sourceSector = sector;
        rec.sourceSectors = sectors;
        rec.sourceTag = (uint64_t)tag;
        rec.failures = failures > 255 ? 255 : (uint8_t)failures;
    }
    fclose(file);
    return true;
}

uint8_t CacheGenerator::FindRetries(const GenerateItem &item) const
{
    if (!retryCount_)
        return 0;
    const GenerateSource &source = sources_[item.source];
    const uint64_t tag = RetrySourceTag(source);
    for (uint32_t i = 0; i < retryCount_; i++) {
        const RetryRecord &rec = retries_[i];
        if (rec.kind == source.kind && rec.sourceSector == item.slot.sourceSector &&
            rec.sourceSectors == item.slot.sourceSectors && rec.sourceTag == tag &&
            strcmp(rec.path, source.path) == 0 && SameName(rec.name, item.slot.name))
            return rec.failures;
    }
    return 0;
}

void CacheGenerator::ApplyRetries()
{
    if (!retryPath_)
        return;
    uint32_t matched = 0;
    for (uint32_t i = 0; i < itemCount_; i++) {
        GenerateItem &item = items_[i];
        if (item.action != GENERATE_CONVERT)
            continue;
        uint8_t count = FindRetries(item);
        item.failures = count;
        if (count)
            matched++;
        if (count >= maxRetries_) {
            item.action = GENERATE_KEEP;
            item.done = ITEM_DONE;
            item.givenUp = 1;
            givenUpCount_++;
        }
    }
    if (matched < retryCount_)
        retriesDirty_ = true;
}

bool CacheGenerator::SaveRetries()
{
    if (!retryPath_ || !retriesDirty_)
        return true;
    uint32_t count = 0;
    for (uint32_t i = 0; i < itemCount_; i++)
        if (items_[i].failures > 0 && items_[i].slot.state == SLOT_EMPTY)
            count++;
    if (!count) {
        remove(retryPath_);
        retriesDirty_ = false;
        return true;
    }
    size_t len = strlen(retryPath_);
    char *tmpPath = (char *)malloc(len + 5);
    if (!tmpPath)
        return false;
    memcpy(tmpPath, retryPath_, len);
    memcpy(tmpPath + len, ".tmp", 5);
    FILE *file = fopen(tmpPath, "wb");
    bool ok = file != NULL;
    const char *version = (appVersion_ && appVersion_[0]) ? appVersion_ : "0";
    if (ok && fprintf(file, "SA3DSTXR 1 %s\n", version) < 0)
        ok = false;
    for (uint32_t i = 0; ok && i < itemCount_; i++) {
        const GenerateItem &item = items_[i];
        if (!item.failures || item.slot.state != SLOT_EMPTY)
            continue;
        const GenerateSource &source = sources_[item.source];
        if (fprintf(file, "%u %u %u %u %016llx\t%s\t%.24s\n", (unsigned)item.failures, (unsigned)source.kind,
                    (unsigned)item.slot.sourceSector, (unsigned)item.slot.sourceSectors,
                    (unsigned long long)RetrySourceTag(source), source.path, item.slot.name) < 0)
            ok = false;
    }
    if (file) {
        ok = ok && !ferror(file) && SyncFile(file);
        if (fclose(file) != 0)
            ok = false;
    }
    if (!ok) {
        remove(tmpPath);
        free(tmpPath);
        return false;
    }
#ifdef _WIN32
    ok = MoveFileExA(tmpPath, retryPath_, MOVEFILE_REPLACE_EXISTING) != 0;
#else
    remove(retryPath_);
    ok = rename(tmpPath, retryPath_) == 0;
#endif
    if (!ok)
        remove(tmpPath);
    else
        retriesDirty_ = false;
    free(tmpPath);
    return ok;
}

uint32_t CacheGenerator::RecordFailure(uint32_t index)
{
    if (index >= itemCount_)
        return 0;
    GenerateItem &item = items_[index];
    if (item.failures < 255)
        item.failures++;
    if (retryPath_)
        retriesDirty_ = true;
    return item.failures;
}

bool CacheGenerator::IsResuming() const
{
    for (uint32_t i = 0; i < itemCount_; i++) {
        const GenerateItem &item = items_[i];
        if (item.action == GENERATE_COPY)
            return true;
        if (item.action == GENERATE_KEEP && item.slot.state != SLOT_EMPTY)
            return true;
        if (item.action == GENERATE_CONVERT && item.failures > 0)
            return true;
    }
    return false;
}

bool CacheGenerator::Only(const char *path)
{
    char normalized[256];
    if (onlyCount_ >= MAX_ONLY || strlen(path) >= sizeof(normalized))
        return false;
    NormalizePath(path, normalized, sizeof(normalized));
    only_[onlyCount_] = Duplicate(normalized);
    if (!only_[onlyCount_])
        return false;
    onlyCount_++;
    return true;
}

bool CacheGenerator::Selected(const char *normalizedPath) const
{
    if (IsExcludedSource(normalizedPath))
        return false;
    for (uint32_t i = 0; i < onlyCount_; i++)
        if (!strcmp(only_[i], normalizedPath))
            return true;
    return !onlyCount_;
}

bool CacheGenerator::AddSource(const GenerateSource &source)
{
    if (sourceCount_ == sourceCapacity_) {
        uint32_t capacity = sourceCapacity_ ? sourceCapacity_ * 2 : 64;
        GenerateSource *grown = (GenerateSource *)realloc(sources_, capacity * sizeof(GenerateSource));
        if (!grown)
            return false;
        sources_ = grown;
        sourceCapacity_ = capacity;
    }
    sources_[sourceCount_++] = source;
    return true;
}

bool CacheGenerator::AddItem(const GenerateItem &item)
{
    if (itemCount_ == itemCapacity_) {
        uint32_t capacity = itemCapacity_ ? itemCapacity_ * 2 : 1024;
        GenerateItem *grown = (GenerateItem *)realloc(items_, capacity * sizeof(GenerateItem));
        if (!grown)
            return false;
        items_ = grown;
        itemCapacity_ = capacity;
    }
    items_[itemCount_++] = item;
    return true;
}

// An archive that only the file knows joins the plan before the source at place
// - its items carry what identifies them, and no entry yet
bool CacheGenerator::AddAbsent(const PackSection &section, const uint8_t *records, uint32_t place)
{
    GenerateSource source;
    memset(&source, 0, sizeof(source));
    strcpy(source.path, section.path);
    source.kind = section.kind;
    source.bytes = section.sourceBytes;
    source.entries = section.sourceEntries;
    source.directoryHash = section.sourceDirectoryHash;
    source.itemCount = section.slotCount;
    source.absent = true;
    const uint32_t firstItem = place < sourceCount_ ? sources_[place].firstItem : itemCount_;
    const uint32_t planned = itemCount_;
    for (uint32_t i = 0; i < section.slotCount; i++) {
        GenerateItem item;
        memset(&item, 0, sizeof(item));
        PackSlot slot;
        if (ReadSlot(records + i * SLOT_BYTES, &slot) == OK) {
            memcpy(item.slot.name, slot.name, sizeof(item.slot.name));
            item.slot.sourceSector = slot.sourceSector;
            item.slot.sourceSectors = slot.sourceSectors;
        }
        if (!AddItem(item))
            return false;
    }
    if (!AddSource(source))
        return false;
    std::rotate(sources_ + place, sources_ + sourceCount_ - 1, sources_ + sourceCount_);
    std::rotate(items_ + firstItem, items_ + planned, items_ + itemCount_);
    uint32_t next = 0;
    for (uint32_t i = 0; i < sourceCount_; i++) {
        sources_[i].firstItem = next;
        for (uint32_t end = next + sources_[i].itemCount; next < end; next++)
            items_[next].source = i;
    }
    return true;
}

// Archives that are gone by name join the plan at their place in the file
// - so the file matches the plan, both now and when the archive is back
bool CacheGenerator::AdoptAbsent(const PackHeader &header, const uint8_t *tables)
{
    uint32_t place = 0;
    for (uint32_t s = 0; s < header.sectionCount; s++) {
        PackSection section;
        if (ReadSection(tables + (size_t)header.sectionTableSector * SECTOR_BYTES + s * SECTION_BYTES, &section) != OK)
            continue;
        // Both lists have the same order, so the next source is the usual match
        uint32_t found = place;
        if (found >= sourceCount_ || strcmp(sources_[found].path, section.path) != 0)
            for (found = 0; found < sourceCount_ && strcmp(sources_[found].path, section.path) != 0;)
                found++;
        if (found < sourceCount_) {
            place = found + 1;
            continue;
        }
        if (section.kind != SECTION_IMG || !Selected(section.path) ||
            (uint64_t)section.firstSlot + section.slotCount > header.slotCount)
            continue;
        if (!AddAbsent(section, tables + (size_t)header.slotTableSector * SECTOR_BYTES + section.firstSlot * SLOT_BYTES,
                       place))
            return false;
        place++;
    }
    return true;
}

// An item without an entry is converted
// - one of an absent archive waits, and the file counts as finished without it
void CacheGenerator::Reopen(GenerateItem *item) const
{
    bool absent = sources_[item->source].absent;
    item->action = absent ? GENERATE_KEEP : GENERATE_CONVERT;
    item->done = absent ? ITEM_DONE : ITEM_OPEN;
}

bool CacheGenerator::Plan(const char *gameDirectory)
{
    Names candidates = {NULL, NULL, 0, 0};
    bool ok = AddName(&candidates, "models/gta3.img") && AddName(&candidates, "models/gta_int.img");
    char dat[256], full[512];
    // Try exact path on FAT before case-insensitive fallback:
    // - else the stored spelling, as before
    JoinPath(full, sizeof(full), gameDirectory, "data/gta.dat");
    FILE *opened = ok ? fopen(full, "rb") : NULL;
    ok = ok && (opened || NoSuchFile(errno));
    if (opened || (ok && ResolveCase(gameDirectory, "data/gta.dat", dat, sizeof(dat)))) {
        JoinPath(full, sizeof(full), gameDirectory, opened ? "data/gta.dat" : dat);
        FILE *file = opened ? opened : fopen(full, "rb");
        char line[512];
        while (ok && file && fgets(line, sizeof(line), file)) {
            if (strncmp(line, "IMG", 3) != 0 || (line[3] != ' ' && line[3] != '\t'))
                continue;
            size_t length = strlen(line + 4);
            while (length && (line[4 + length - 1] == '\r' || line[4 + length - 1] == '\n' || line[4 + length - 1] == ' '))
                line[4 + --length] = '\0';
            if (length)
                ok = AddName(&candidates, line + 4);
        }
        // A list cut short would leave archives out
        ok = ok && file && !ferror(file);
        if (file)
            fclose(file);
    }
    ok = ok && AddName(&candidates, "models/player.img");
    for (size_t i = 0; ok && i < candidates.count; i++) {
        char normalized[256], relative[256];
        NormalizePath(candidates.items[i], normalized, sizeof(normalized));
        bool seen = false;
        for (size_t j = 0; j < i && !seen; j++) {
            char other[256];
            NormalizePath(candidates.items[j], other, sizeof(other));
            seen = strcmp(other, normalized) == 0;
        }
        // Skip unselected sources before opening files on the SD card.
        if (seen || !Selected(normalized))
            continue;
        // As written first, as for gta.dat
        JoinPath(full, sizeof(full), gameDirectory, normalized);
        FILE *file = fopen(full, "rb");
        if (!file) {
            // An archive left out here would lose its entries
            ok = NoSuchFile(errno);
            if (!ok || !ResolveCase(gameDirectory, candidates.items[i], relative, sizeof(relative)))
                continue;
            JoinPath(full, sizeof(full), gameDirectory, relative);
        }
        ok = AddImg(normalized, full, file);
    }
    FreeNames(&candidates);

    Names loose = {NULL, NULL, 0, 0};
    char models[256];
    // Try exact directory name first, then case-insensitive resolution.
    bool listed = false;
    if (ok)
        ok = WalkTxd(gameDirectory, "models", &loose, 0, lister_, skipped_, &listed);
    if (ok && !listed && ResolveCase(gameDirectory, "models", models, sizeof(models)))
        ok = WalkTxd(gameDirectory, models, &loose, 0, lister_, skipped_, &listed);
    // Sort by index so pre-listed sizes stay paired with names.
    size_t *order = (size_t *)malloc((loose.count ? loose.count : 1) * sizeof(size_t));
    ok = ok && order;
    for (size_t i = 0; ok && i < loose.count; i++)
        order[i] = i;
    if (ok) {
        NamesOrder compare = {&loose};
        std::sort(order, order + loose.count, compare);
    }
    for (size_t i = 0; ok && i < loose.count; i++) {
        char normalized[256], previous[256];
        NormalizePath(loose.items[order[i]], normalized, sizeof(normalized));
        if (i) {
            NormalizePath(loose.items[order[i - 1]], previous, sizeof(previous));
            if (!strcmp(previous, normalized))
                continue;
        }
        JoinPath(full, sizeof(full), gameDirectory, loose.items[order[i]]);
        ok = AddLoose(normalized, full, loose.bytes[order[i]]);
    }
    free(order);
    FreeNames(&loose);
    return ok;
}

// One odd file must not cost the others their cache
bool CacheGenerator::Skip(const char *path, const char *reason)
{
    if (skipped_)
        skipped_(path, reason);
    return true;
}

// Skips a source that is there, and remembers it for Open
bool CacheGenerator::LeaveOut(const char *path, const char *reason, const char *detail)
{
    if (leftOutCount_ == leftOutCapacity_) {
        uint32_t capacity = leftOutCapacity_ ? leftOutCapacity_ * 2 : 4;
        LeftOutSource *grown = (LeftOutSource *)realloc(leftOut_, capacity * sizeof(LeftOutSource));
        if (!grown)
            return false;
        leftOut_ = grown;
        leftOutCapacity_ = capacity;
    }
    strcpy(leftOut_[leftOutCount_].path, path);
    leftOut_[leftOutCount_++].reason = reason;
    return Skip(path, detail);
}

// Names a left out source of which this maker's file holds a converted entry
// - not OK: the file's content is unknown
int CacheGenerator::FindLeftOut(const char *path)
{
    PackHeader header;
    uint64_t bytes = 0;
    const char *reason = NULL;
    uint8_t *tables = NULL;
    int status = ReadCache(path, &header, &bytes, &tables, &reason);
    if (header.formatMajor && header.generator != generator_)
        status = OK;
    else if (tables)
        FindCopyEnd(path, header, tables, &bytes);
    for (uint32_t s = 0; tables && header.generator == generator_ && s < header.sectionCount && !badSource_[0]; s++) {
        PackSection section;
        if (ReadSection(tables + (size_t)header.sectionTableSector * SECTOR_BYTES + s * SECTION_BYTES, &section) != OK ||
            (uint64_t)section.firstSlot + section.slotCount > header.slotCount)
            continue;
        uint32_t left = 0;
        while (left < leftOutCount_ && strcmp(leftOut_[left].path, section.path) != 0)
            left++;
        for (uint32_t i = 0; left < leftOutCount_ && i < section.slotCount && !badSource_[0]; i++) {
            PackSlot slot;
            if (ReadSlot(tables + (size_t)header.slotTableSector * SECTOR_BYTES + (section.firstSlot + i) * SLOT_BYTES,
                         &slot) == OK &&
                SlotUsable(slot) && SlotInFile(slot, bytes)) {
                strcpy(badSource_, section.path);
                badReason_ = leftOut_[left].reason;
            }
        }
    }
    free(tables);
    return status;
}

bool CacheGenerator::AddImg(const char *normalizedPath, const char *fullPath, FILE *file)
{
    bool selected = Selected(normalizedPath);
    if (!selected || strlen(normalizedPath) >= sizeof(((GenerateSource *)0)->path)) {
        if (file)
            fclose(file);
        return !selected || Skip(normalizedPath, "path too long");
    }
    uint32_t firstItem = itemCount_;
    if (!file)
        file = fopen(fullPath, "rb");
    if (!file)
        return errno == ENOENT;
    GenerateSource source;
    memset(&source, 0, sizeof(source));
    strcpy(source.path, normalizedPath);
    source.kind = SECTION_IMG;
    source.file = file;
    uint8_t head[8];
    uint32_t count = 0;
    bool sized = FileBytes(file, &source.bytes);
    if (!sized || !ReadAt(file, 0, head, sizeof(head)) || ReadImgCount(head, sizeof(head), &count) != OK ||
        ImgDirectoryBytes(count) > source.bytes) {
        // A failed read tells nothing about the archive, its content does
        bool readFailed = !sized || ferror(file) != 0;
        fclose(file);
        return !readFailed && LeaveOut(normalizedPath, "incomplete", "no whole VER2 directory");
    }
    uint32_t directoryBytes = ImgDirectoryBytes(count);
    uint8_t *directory = (uint8_t *)malloc(directoryBytes);
    ImgEntry *entries = (ImgEntry *)malloc((count ? count : 1) * sizeof(ImgEntry));
    uint32_t *order = (uint32_t *)malloc((count ? count : 1) * sizeof(uint32_t));
    bool ok = directory && entries && order && ReadAt(file, 0, directory, directoryBytes) &&
              ParseImgDirectory(directory, directoryBytes, entries, count) == OK;
    uint32_t txds = 0;
    if (ok) {
        source.entries = count;
        source.directoryHash = Fnv1a64(FNV_OFFSET, directory, directoryBytes);
        for (uint32_t i = 0; i < count; i++) {
            // Whole sectors count: the game reads a last sector that is not full
            if (entries[i].sectors && (uint64_t)entries[i].sector + entries[i].sectors > Sectors(source.bytes) &&
                !badSource_[0]) {
                strcpy(badSource_, normalizedPath);
                badReason_ = "incomplete";
            }
            if (IsTxdName(entries[i].name))
                order[txds++] = i;
        }
        EntryOrder compare = {entries};
        std::sort(order, order + txds, compare);
        source.firstItem = itemCount_;
        source.itemCount = txds;
        for (uint32_t i = 0; i < txds && ok; i++) {
            const ImgEntry &entry = entries[order[i]];
            GenerateItem item;
            memset(&item, 0, sizeof(item));
            SetName(&item.slot, entry.name);
            item.slot.sourceSector = entry.sector;
            item.slot.sourceSectors = entry.sectors;
            item.source = sourceCount_;
            ok = AddItem(item);
        }
    }
    free(directory);
    free(entries);
    free(order);
    if (!ok || !txds) {
        itemCount_ = ok ? itemCount_ : firstItem;
        fclose(file);
        return ok;
    }
    source.fullPath = Duplicate(fullPath);
    if (!source.fullPath || !AddSource(source)) {
        free(source.fullPath);
        fclose(file);
        return false;
    }
    return true;
}

bool CacheGenerator::AddLoose(const char *normalizedPath, const char *fullPath, uint64_t bytes)
{
    if (!Selected(normalizedPath))
        return true;
    if (strlen(normalizedPath) >= sizeof(((GenerateSource *)0)->path))
        return Skip(normalizedPath, "path too long");
    // Use pre-listed file size when available to avoid stat:
    // - a stat opens and closes the file
    if (bytes == UNLISTED_BYTES) {
#ifdef _WIN32
        WIN32_FILE_ATTRIBUTE_DATA info;
        if (!GetFileAttributesExA(fullPath, GetFileExInfoStandard, &info) ||
            (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
            return LeaveOut(normalizedPath, "unreadable", "unreadable");
        if ((info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
            FILE *file = fopen(fullPath, "rb");
            bool sized = file && FileBytes(file, &bytes);
            if (file)
                fclose(file);
            if (!sized)
                return LeaveOut(normalizedPath, "unreadable", "unreadable");
        } else {
            bytes = ((uint64_t)info.nFileSizeHigh << 32) | info.nFileSizeLow;
        }
#else
        struct stat info;
        if (stat(fullPath, &info) != 0)
            return LeaveOut(normalizedPath, "unreadable", "unreadable");
        bytes = (uint64_t)info.st_size;
#endif
    }
    GenerateSource source;
    memset(&source, 0, sizeof(source));
    strcpy(source.path, normalizedPath);
    source.kind = SECTION_LOOSE;
    source.bytes = bytes;
    source.entries = 1;
    source.firstItem = itemCount_;
    source.itemCount = 1;
    GenerateItem item;
    memset(&item, 0, sizeof(item));
    const char *slash = strrchr(normalizedPath, '/');
    const char *name = LastSeparator(fullPath);
    SetName(&item.slot, name ? name + 1 : (slash ? slash + 1 : normalizedPath));
    item.slot.sourceSectors = Sectors(source.bytes);
    item.source = sourceCount_;
    source.fullPath = Duplicate(fullPath);
    if (!source.fullPath || !AddItem(item)) {
        free(source.fullPath);
        return false;
    }
    if (!AddSource(source)) {
        itemCount_--;
        free(source.fullPath);
        return false;
    }
    return true;
}

// Same sections and slot ranges as the plan
// - metadata changes only ask for a section rewrite
bool CacheGenerator::LayoutMatches(const PackHeader &header, const uint8_t *tables, bool *rewriteSections)
{
    *rewriteSections = false;
    if (header.sectionCount != sourceCount_ || header.slotCount != itemCount_)
        return false;
    for (uint32_t i = 0; i < sourceCount_; i++) {
        PackSection section;
        const GenerateSource &source = sources_[i];
        if (ReadSection(tables + (size_t)header.sectionTableSector * SECTOR_BYTES + i * SECTION_BYTES, &section) != OK)
            return false;
        if (strcmp(section.path, source.path) != 0 || section.kind != source.kind ||
            section.firstSlot != source.firstItem || section.slotCount != source.itemCount)
            return false;
        if (section.sourceEntries != source.entries || section.sourceBytes != source.bytes ||
            (source.kind == SECTION_IMG ? section.sourceDirectoryHash != source.directoryHash
                                        : !section.sourceDirectoryHash))
            *rewriteSections = true;
    }
    return true;
}

// Keeps finished entries of the same identity
// - refused entries stay unsupported
// - loose entries also need the same source size
void CacheGenerator::ClassifyAgainst(uint64_t fileBytes, const PackHeader &header, const uint8_t *tables)
{
    appendSector_ = header.dataSector;
    for (uint32_t i = 0; i < itemCount_; i++) {
        GenerateItem &item = items_[i];
        const GenerateSource &source = sources_[item.source];
        PackSlot slot;
        Reopen(&item);
        if (ReadSlot(tables + (size_t)header.slotTableSector * SECTOR_BYTES + i * SLOT_BYTES, &slot) != OK) {
            staleSlots_ = true;
            continue;
        }
        bool usable = SlotUsable(slot) && slot.nativeSector >= header.dataSector && SlotInFile(slot, fileBytes);
        staleSlots_ = staleSlots_ || (!usable && slot.state == SLOT_CONVERTED);
        // Referenced data is never overwritten
        if (usable && slot.nativeSector + slot.nativeSectors > appendSector_)
            appendSector_ = slot.nativeSector + slot.nativeSectors;
        bool same = SameName(slot.name, item.slot.name) && slot.sourceSector == item.slot.sourceSector &&
                    slot.sourceSectors == item.slot.sourceSectors;
        if (source.kind == SECTION_LOOSE) {
            PackSection section;
            ReadSection(tables + (size_t)header.sectionTableSector * SECTOR_BYTES + item.source * SECTION_BYTES,
                        &section);
            same = same && section.sourceBytes == source.bytes;
        }
        if (same && (usable || SlotRefused(slot))) {
            item.slot = slot;
            item.action = GENERATE_KEEP;
            item.done = ITEM_DONE;
        }
    }
}

void CacheGenerator::FreeCopySource()
{
    if (copyFile_)
        fclose(copyFile_);
    free(copySections_);
    free(copySlots_);
    free(copySlotValid_);
    copyFile_ = NULL;
    copySections_ = NULL;
    copySlots_ = NULL;
    copySlotValid_ = NULL;
}

int CacheGenerator::LoadCopySource(const char *path)
{
    uint64_t bytes = 0;
    const char *reason = NULL;
    uint8_t *tables = NULL;
    int status = ReadCache(path, &copyHeader_, &bytes, &tables, &reason);
    if (!tables)
        return status != OK ? status : ERR_TRUNCATED;
    copyStopped_ = FindCopyEnd(path, copyHeader_, tables, &bytes);
    copiedBytes_ = bytes;
    copySections_ = (PackSection *)malloc((copyHeader_.sectionCount ? copyHeader_.sectionCount : 1) * sizeof(PackSection));
    copySlots_ = (PackSlot *)malloc((copyHeader_.slotCount ? copyHeader_.slotCount : 1) * sizeof(PackSlot));
    copySlotValid_ = (uint8_t *)malloc(copyHeader_.slotCount ? copyHeader_.slotCount : 1);
    copyFile_ = fopen(path, "rb");
    if (!copySections_ || !copySlots_ || !copySlotValid_ || !copyFile_) {
        free(tables);
        FreeCopySource();
        return ERR_MEMORY;
    }
    for (uint32_t i = 0; i < copyHeader_.sectionCount; i++)
        if (ReadSection(tables + (size_t)copyHeader_.sectionTableSector * SECTOR_BYTES + i * SECTION_BYTES,
                        &copySections_[i]) != OK)
            copySections_[i].kind = 0;
    for (uint32_t i = 0; i < copyHeader_.slotCount; i++) {
        PackSlot &slot = copySlots_[i];
        bool valid = ReadSlot(tables + (size_t)copyHeader_.slotTableSector * SECTOR_BYTES + i * SLOT_BYTES, &slot) == OK;
        valid = valid && (SlotRefused(slot) ||
                          (SlotUsable(slot) && slot.nativeSector >= copyHeader_.dataSector && SlotInFile(slot, bytes)));
        copySlotValid_[i] = valid ? 1 : 0;
    }
    free(tables);
    return OK;
}

// An old entry of the same identity, or NULL
const PackSlot *CacheGenerator::FindCopy(const GenerateItem &item) const
{
    if (!copyFile_)
        return NULL;
    const GenerateSource &source = sources_[item.source];
    for (uint32_t s = 0; s < copyHeader_.sectionCount; s++) {
        const PackSection &section = copySections_[s];
        if (section.kind != source.kind || strcmp(section.path, source.path) != 0)
            continue;
        if ((uint64_t)section.firstSlot + section.slotCount > copyHeader_.slotCount)
            return NULL;
        if (source.kind == SECTION_LOOSE && section.sourceBytes != source.bytes)
            return NULL;
        for (uint32_t i = section.firstSlot; i < section.firstSlot + section.slotCount; i++) {
            const PackSlot &slot = copySlots_[i];
            if (copySlotValid_[i] && SameName(slot.name, item.slot.name) &&
                slot.sourceSector == item.slot.sourceSector && slot.sourceSectors == item.slot.sourceSectors)
                return &slot;
        }
        return NULL;
    }
    return NULL;
}

// Items that a file with other sources could give
int CacheGenerator::CountCopies(const char *path, uint32_t *count)
{
    *count = 0;
    int status = LoadCopySource(path);
    for (uint32_t i = 0; status == OK && i < itemCount_; i++)
        *count += FindCopy(items_[i]) != NULL;
    FreeCopySource();
    return status;
}

int CacheGenerator::CreateNew()
{
    PackHeader header;
    memset(&header, 0, sizeof(header));
    header.formatMajor = FORMAT_MAJOR;
    header.formatMinor = FORMAT_MINOR;
    header.formatPatch = FORMAT_PATCH;
    header.conversionMajor = CONVERSION_MAJOR;
    header.conversionMinor = CONVERSION_MINOR;
    header.conversionPatch = CONVERSION_PATCH;
    header.generator = generator_;
    header.flags = 0;
    header.encoders = 1u << encoder_;
    header.sectionCount = sourceCount_;
    header.sectionTableSector = 1;
    header.slotCount = itemCount_;
    header.slotTableSector = header.sectionTableSector + Sectors((uint64_t)sourceCount_ * SECTION_BYTES);
    header.dataSector = header.slotTableSector + Sectors((uint64_t)itemCount_ * SLOT_BYTES);
    size_t bytes = (size_t)header.dataSector * SECTOR_BYTES;
    uint8_t *tables = (uint8_t *)calloc(bytes, 1);
    if (!tables)
        return ERR_MEMORY;
    WriteHeader(header, tables);
    for (uint32_t i = 0; i < sourceCount_; i++) {
        const GenerateSource &source = sources_[i];
        PackSection section;
        memset(&section, 0, sizeof(section));
        strcpy(section.path, source.path);
        section.kind = source.kind;
        section.firstSlot = source.firstItem;
        section.slotCount = source.itemCount;
        section.sourceEntries = source.entries;
        section.sourceBytes = source.bytes;
        // Loose hashes follow at Finish
        section.sourceDirectoryHash = source.kind == SECTION_IMG ? source.directoryHash : 0;
        WriteSection(section, tables + (size_t)header.sectionTableSector * SECTOR_BYTES + i * SECTION_BYTES);
    }
    for (uint32_t i = 0; i < itemCount_; i++)
        WriteSlot(items_[i].slot, tables + (size_t)header.slotTableSector * SECTOR_BYTES + i * SLOT_BYTES);
    errno = 0;
    file_ = fopen(temporaryPath_, "w+b");
    bool ok = file_ && fwrite(tables, 1, bytes, file_) == bytes && Sync();
    int savedErrno = errno;
    free(tables);
    if (!ok) {
        if (file_) {
            fclose(file_);
            file_ = NULL;
            remove(temporaryPath_);
        }
        return WriteError(savedErrno);
    }
    header_ = header;
    appendSector_ = header.dataSector;
    return OK;
}

int CacheGenerator::BeginWrite()
{
    if (writable_)
        return OK;
    if (target_ == TARGET_FOREIGN)
        return OK;
    if (target_ == TARGET_COMPLETE) {
        writable_ = true;
        if (cacheUsable_)
            removeTemporary_ = true;
        return OK;
    }
    if (target_ == TARGET_IN_PLACE) {
        errno = 0;
        file_ = fopen(cachePath_, "r+b");
        if (!file_)
            return WriteError(errno);
        writable_ = true;
        return OK;
    }
    if (promoteTemporary_) {
        FreeCopySource();
        errno = 0;
        if (!Replace())
            return WriteError(errno);
        replaceCache_ = cacheUsable_ = true;
        promoteTemporary_ = false;
        int status = LoadCopySource(cachePath_);
        if (status != OK)
            return status;
    }
    if (resumedTemporary_) {
        errno = 0;
        file_ = fopen(temporaryPath_, "r+b");
        if (!file_)
            return WriteError(errno);
    } else {
        int status = CreateNew();
        if (status != OK)
            return status;
    }
    writable_ = true;
    return OK;
}

int CacheGenerator::Open(const char *cachePath, const char *temporaryPath, bool readOnly)
{
    free(cachePath_);
    free(temporaryPath_);
    cachePath_ = Duplicate(cachePath);
    temporaryPath_ = Duplicate(temporaryPath);
    if (!cachePath_ || !temporaryPath_)
        return ERR_MEMORY;
    pendingCount_ = 0;
    pendingBytes_ = 0;
    pendingCopies_ = 0;
    givenUpCount_ = 0;
    writable_ = false;
    resumedTemporary_ = false;
    promoteTemporary_ = false;
    retriesDirty_ = false;
    PackHeader header;
    uint64_t bytes = 0;
    const char *reason = NULL;
    uint8_t *tables = NULL;
    int status = ReadCache(cachePath, &header, &bytes, &tables, &reason);
    // Another maker's readable file needs no more than its header here
    if (status != OK && (!header.formatMajor || header.generator == generator_)) {
        reason_ = reason;
        return status;
    }
    bool cacheUsable = tables != NULL;
    cacheUsable_ = cacheUsable;
    // Preserve readable headers from another maker; replace unreadable or corrupt headers cleanly.
    bool cachePresent = cacheUsable || strcmp(reason, "missing") != 0;
    bool cacheReadableHeader = header.formatMajor != 0;
    bool cacheOwn = cacheReadableHeader && header.generator == generator_;
    bool cacheForeign = cacheReadableHeader && !cacheOwn;
    // A cache that came here as a copy
    if (tables)
        copyStopped_ = FindCopyEnd(cachePath, header, tables, &bytes);
    else if (cacheForeign)
        copyStopped_ = bytes < (uint64_t)header.dataSector * SECTOR_BYTES && !strcmp(reason, "truncated tables");
    copiedBytes_ = bytes;
    // Another layout would drop the entries of a source that is only left out today
    if (!badSource_[0] && leftOutCount_ &&
        ((status = FindLeftOut(cachePath)) != OK || (status = FindLeftOut(temporaryPath)) != OK)) {
        free(tables);
        return status;
    }
    // Nothing is converted from an archive that has to be copied again
    if (badSource_[0]) {
        free(tables);
        return ERR_INCOMPLETE;
    }
    if (keepAbsent_ && cacheOwn && tables && !AdoptAbsent(header, tables)) {
        free(tables);
        return ERR_MEMORY;
    }
    bool rewrite = false;
    if (tables && LayoutMatches(header, tables, &rewrite)) {
        ClassifyAgainst(bytes, header, tables);
        free(tables);
        if (cacheOwn) {
            LoadRetries();
            ApplyRetries();
        }
        pendingCount_ = 0;
        pendingBytes_ = 0;
        for (uint32_t i = 0; i < itemCount_; i++)
            if (items_[i].action != GENERATE_KEEP) {
                pendingCount_++;
                pendingBytes_ += (uint64_t)items_[i].slot.sourceSectors * SECTOR_BYTES;
            }
        if (!pendingCount_) {
            target_ = TARGET_COMPLETE;
            reason_ = givenUpCount_ ? "remaining entries skipped after repeated failures" : "every entry current";
            return readOnly ? OK : BeginWrite();
        }
        if (!cacheOwn) {
            // Its current entries still serve the reader
            target_ = TARGET_FOREIGN;
            foreignPath_ = cachePath_;
            reason_ = "missing or stale entries in a file made elsewhere";
            pendingCount_ = 0;
            pendingBytes_ = 0;
            return OK;
        }
        target_ = TARGET_IN_PLACE;
        reason_ = copyStopped_ ? "a copy that stopped early" : "missing or stale entries";
        header_ = header;
        clearCanonical_ = (header.flags & HEADER_CANONICAL) != 0;
        rewriteSections_ = rewrite;
        return readOnly ? OK : BeginWrite();
    }
    free(tables);
    reason_ = cacheUsable ? "different sources" : reason;
    if (cacheForeign) {
        target_ = TARGET_FOREIGN;
        foreignPath_ = cachePath_;
        reason_ = cacheUsable ? "different sources in a file made elsewhere" : reason;
        return OK;
    }
    replaceCache_ = cachePresent;

    // A new file: resume the temporary one if it fits
    status = ReadCache(temporaryPath, &header, &bytes, &tables, &reason);
    // A readable temporary file of another maker stays
    if (header.formatMajor != 0 && header.generator != generator_) {
        free(tables);
        target_ = TARGET_FOREIGN;
        foreignPath_ = temporaryPath_;
        reason_ = "temporary file made elsewhere";
        return OK;
    }
    if (status != OK) {
        reason_ = "temporary file unreadable";
        return status;
    }
    bool tempReadableHeader = header.formatMajor != 0;
    if (keepAbsent_ && tables && !AdoptAbsent(header, tables)) {
        free(tables);
        return ERR_MEMORY;
    }
    bool resumed = tables && LayoutMatches(header, tables, &rewrite);
    // Interrupted before the sources changed
    bool otherSources = publish_ && tables && !resumed;
    if (resumed) {
        FindCopyEnd(temporaryPath, header, tables, &bytes);
        ClassifyAgainst(bytes, header, tables);
        header_ = header;
        resumedTemporary_ = true;
    }
    free(tables);
    if (otherSources) {
        // Of two old files the one with more to give stays
        uint32_t kept = 0, found = 1;
        if (cacheUsable && ((status = CountCopies(cachePath, &kept)) != OK ||
                            (status = CountCopies(temporaryPath, &found)) != OK))
            return status;
        if (found > kept) {
            if (!readOnly) {
                errno = 0;
                if (!Replace())
                    return WriteError(errno);
                replaceCache_ = cacheUsable_ = true;
            } else {
                promoteTemporary_ = true;
            }
        }
    }
    // Before the new file: without the old one its entries would be converted again
    if (promoteTemporary_) {
        if ((status = LoadCopySource(temporaryPath)) != OK)
            return status;
    } else if (cacheUsable_ && (status = LoadCopySource(cachePath)) != OK) {
        return status;
    }
    for (uint32_t i = 0; !resumed && i < itemCount_; i++)
        Reopen(&items_[i]);
    if (cacheReadableHeader || tempReadableHeader)
        LoadRetries();
    else if (retryPath_ && PathExists(retryPath_))
        retriesDirty_ = true;
    pendingCount_ = 0;
    pendingBytes_ = 0;
    uint32_t matchedRetries = 0;
    bool hasStored = false;
    for (uint32_t i = 0; i < itemCount_; i++) {
        GenerateItem &item = items_[i];
        const bool absent = sources_[item.source].absent;
        if (item.action == GENERATE_KEEP && (!absent || item.slot.state != SLOT_EMPTY)) {
            hasStored = hasStored || item.slot.state != SLOT_EMPTY;
            continue;
        }
        const PackSlot *copy = FindCopy(item);
        if (!copy && absent)
            continue;
        if (copy) {
            item.copy = *copy;
            item.action = GENERATE_COPY;
            item.done = ITEM_OPEN;
            pendingCount_++;
            pendingCopies_++;
        } else {
            uint8_t count = retryPath_ ? FindRetries(item) : 0;
            item.failures = count;
            if (count)
                matchedRetries++;
            if (retryPath_ && count >= maxRetries_) {
                item.action = GENERATE_KEEP;
                item.done = ITEM_DONE;
                item.givenUp = 1;
                givenUpCount_++;
            } else {
                pendingCount_++;
                pendingBytes_ += (uint64_t)item.slot.sourceSectors * SECTOR_BYTES;
            }
        }
    }
    if (matchedRetries < retryCount_)
        retriesDirty_ = true;
    if (!pendingCount_ && !(resumed && hasStored)) {
        target_ = TARGET_COMPLETE;
        reason_ = givenUpCount_ ? "remaining entries skipped after repeated failures" : "every entry current";
        return readOnly ? OK : BeginWrite();
    }
    rewriteSections_ = true;
    // Last, since Finish renames only a file that was opened to the end
    target_ = TARGET_NEW;
    return readOnly ? OK : BeginWrite();
}

unsigned CacheGenerator::CountTextures(uint32_t index)
{
    const GenerateItem &item = items_[index];
    if (item.action == GENERATE_KEEP)
        return item.slot.state == SLOT_CONVERTED ? item.slot.textureCount : 0;
    if (item.action == GENERATE_COPY)
        return item.copy.state == SLOT_CONVERTED ? item.copy.textureCount : 0;
    const GenerateSource &source = sources_[item.source];
    uint8_t head[2 * CHUNK_HEAD_BYTES + 2];
    bool read = false;
    if (source.kind == SECTION_IMG) {
        read = ReadAt(source.file, (uint64_t)item.slot.sourceSector * SECTOR_BYTES, head, sizeof(head));
    } else {
        FILE *file = fopen(source.fullPath, "rb");
        read = file && fread(head, 1, sizeof(head), file) == sizeof(head);
        if (file)
            fclose(file);
    }
    if (!read || Read32(head) != RW_TEXDICTIONARY || Read32(head + CHUNK_HEAD_BYTES) != RW_STRUCT)
        return 0;
    return Read16(head + 2 * CHUNK_HEAD_BYTES);
}

bool CacheGenerator::Next(uint32_t *index)
{
    // Only iterate entries when modifying in place or writing new.
    if (!writable_ || (target_ != TARGET_IN_PLACE && target_ != TARGET_NEW))
        return false;
    for (;;) {
        while (cursor_ < itemCount_ &&
               (items_[cursor_].done != ITEM_OPEN || (publish_ && items_[cursor_].action != pass_)))
            cursor_++;
        if (cursor_ < itemCount_)
            break;
        if (!publish_ || pass_ == GENERATE_CONVERT)
            return false;
        pass_ = GENERATE_CONVERT;
        cursor_ = 0;
    }
    *index = cursor_;
    // Claimed: the next call moves on
    items_[cursor_].done = ITEM_CLAIMED;
    return true;
}

void CacheGenerator::Postpone(uint32_t index)
{
    items_[index].done = ITEM_POSTPONED;
}

bool CacheGenerator::RetryPostponed()
{
    bool any = false;
    for (uint32_t i = 0; i < itemCount_; i++)
        if (items_[i].done == ITEM_POSTPONED) {
            items_[i].done = ITEM_OPEN;
            any = true;
        }
    cursor_ = 0;
    pass_ = GENERATE_COPY;
    return any;
}

int CacheGenerator::Read(GenerateWork *work)
{
    const GenerateItem &item = items_[work->index];
    const GenerateSource &source = sources_[item.source];
    work->input.Clear();
    work->native.Clear();
    work->status = OK;
    work->textures = 0;
    work->sourceHash = 0;
    memset(&work->stats, 0, sizeof(work->stats));
    if (item.action == GENERATE_COPY) {
        if (item.copy.state != SLOT_CONVERTED)
            return OK;
        uint8_t *data = work->input.Grow(item.copy.nativeBytes);
        if (!data)
            return ERR_MEMORY;
        // An old entry that cannot be read is converted instead
        if (!ReadAt(copyFile_, (uint64_t)item.copy.nativeSector * SECTOR_BYTES, data, item.copy.nativeBytes))
            work->status = STATUS_RETRY;
        return OK;
    }
    if (source.kind == SECTION_IMG) {
        uint64_t end = ((uint64_t)item.slot.sourceSector + item.slot.sourceSectors) * SECTOR_BYTES;
        // Says nothing about the entry, only that its archive is cut short
        if (end > source.bytes)
            return ERR_TRUNCATED;
        size_t bytes = (size_t)item.slot.sourceSectors * SECTOR_BYTES;
        uint8_t *data = work->input.Grow(bytes);
        if (bytes && !data)
            return ERR_MEMORY;
        return !bytes || ReadAt(source.file, (uint64_t)item.slot.sourceSector * SECTOR_BYTES, data, bytes)
                   ? OK
                   : ERR_TRUNCATED;
    }
    FILE *file = fopen(source.fullPath, "rb");
    if (!file)
        return ERR_TRUNCATED;
    uint64_t bytes = 0;
    bool ok = FileBytes(file, &bytes);
    uint8_t *data = ok ? work->input.Grow((size_t)bytes) : NULL;
    bool noMemory = ok && bytes && !data;
    ok = ok && !noMemory && (!bytes || ReadAt(file, 0, data, (size_t)bytes));
    fclose(file);
    return noMemory ? ERR_MEMORY : ok ? OK : ERR_TRUNCATED;
}

void CacheGenerator::Convert(GenerateWork *work)
{
    if (work->status != OK)
        return;
    const GenerateItem &item = items_[work->index];
    if (item.action == GENERATE_COPY) {
        work->sourceHash = item.copy.sourceHash;
        if (item.copy.state != SLOT_CONVERTED) {
            work->status = item.copy.status;
            return;
        }
        // A damaged old entry is converted instead
        if (Crc32(0, work->input.Data(), work->input.Size()) != item.copy.nativeCrc)
            work->status = STATUS_RETRY;
        work->textures = item.copy.textureCount;
        return;
    }
    work->sourceHash = Fnv1a64(FNV_OFFSET, work->input.Data(), work->input.Size());
    work->status = ConvertDictionary(work->input.Data(), work->input.Size(), &work->native, &work->textures,
                                     &work->stats, encoder_, proceed_);
    if (work->status != OK)
        work->native.Release();
    work->input.Release();
}

bool CacheGenerator::WriteAt(uint64_t offset, const void *data, size_t bytes)
{
    if (!SeekTo(file_, offset))
        return false;
    return !bytes || fwrite(data, 1, bytes, file_) == bytes;
}

bool CacheGenerator::Sync()
{
    return SyncFile(file_);
}

// Before the first change: the canonical flag goes
// - the settings it may write join the header's
// - slots of lost data are cleared, or they would claim the data written next
int CacheGenerator::PrepareWrites()
{
    if (prepared_)
        return OK;
    if (staleSlots_) {
        size_t bytes = (size_t)itemCount_ * SLOT_BYTES;
        uint8_t *records = (uint8_t *)malloc(bytes);
        if (!records)
            return ERR_MEMORY;
        for (uint32_t i = 0; i < itemCount_; i++)
            WriteSlot(items_[i].slot, records + i * SLOT_BYTES);
        errno = 0;
        bool written = WriteAt((uint64_t)header_.slotTableSector * SECTOR_BYTES, records, bytes) && Sync();
        int savedErrno = errno;
        free(records);
        if (!written)
            return WriteError(savedErrno);
        staleSlots_ = false;
        if (target_ == TARGET_IN_PLACE)
            copyStopped_ = false;
    }
    prepared_ = true;
    uint32_t encoders = header_.formatMinor ? header_.encoders : 1u << ENCODER_MEDIUM;
    encoders |= 1u << encoder_;
    for (uint32_t i = 0; i < itemCount_; i++)
        if (items_[i].action == GENERATE_COPY && items_[i].copy.state == SLOT_CONVERTED &&
            items_[i].copy.status < ENCODER_COUNT)
            encoders |= 1u << items_[i].copy.status;
    bool changed = clearCanonical_ || encoders != header_.encoders || header_.formatMinor != FORMAT_MINOR;
    if (!changed)
        return OK;
    header_.flags &= ~(uint32_t)HEADER_CANONICAL;
    header_.encoders = encoders;
    header_.formatMinor = FORMAT_MINOR;
    header_.formatPatch = FORMAT_PATCH;
    uint8_t head[HEADER_BYTES];
    WriteHeader(header_, head);
    errno = 0;
    return WriteAt(0, head, sizeof(head)) && Sync() ? OK : WriteError(errno);
}

int CacheGenerator::Commit(GenerateWork *work)
{
    GenerateItem &item = items_[work->index];
    // Neither is a property of the source
    if (work->status == ERR_MEMORY || work->status == ERR_CANCELLED)
        return work->status;
    int status = PrepareWrites();
    if (status != OK)
        return status;
    if (work->status == STATUS_RETRY) {
        Reopen(&item);
        pendingCopies_--;
        if ((!publish_ || pass_ == GENERATE_CONVERT) && cursor_ > work->index)
            cursor_ = work->index;
        return OK;
    }
    PackSlot slot;
    memset(&slot, 0, sizeof(slot));
    memcpy(slot.name, item.slot.name, sizeof(slot.name));
    slot.sourceSector = item.slot.sourceSector;
    slot.sourceSectors = item.slot.sourceSectors;
    slot.sourceHash = work->sourceHash;
    if (work->status == OK) {
        bool copy = item.action == GENERATE_COPY;
        const Buffer &data = copy ? work->input : work->native;
        slot.state = SLOT_CONVERTED;
        slot.status = copy ? item.copy.status : (uint8_t)encoder_;
        slot.textureCount = (uint16_t)work->textures;
        slot.nativeBytes = (uint32_t)data.Size();
        slot.nativeSectors = Sectors(data.Size());
        slot.nativeCrc = copy ? item.copy.nativeCrc : Crc32(0, data.Data(), data.Size());
        slot.nativeSector = appendSector_;
        if ((uint64_t)appendSector_ + slot.nativeSectors >= MAX_SECTORS)
            return ERR_RANGE;
        static const uint8_t padding[SECTOR_BYTES] = {0};
        size_t pad = (size_t)slot.nativeSectors * SECTOR_BYTES - data.Size();
        errno = 0;
        if (!WriteAt((uint64_t)appendSector_ * SECTOR_BYTES, data.Data(), data.Size()) ||
            fwrite(padding, 1, pad, file_) != pad || !Sync())
            return WriteError(errno);
        appendSector_ += slot.nativeSectors;
    } else {
        slot.state = SLOT_UNSUPPORTED;
        slot.status = (uint8_t)work->status;
    }
    // The slot commits the entry
    uint8_t record[SLOT_BYTES];
    WriteSlot(slot, record);
    errno = 0;
    if (!WriteAt((uint64_t)header_.slotTableSector * SECTOR_BYTES + (uint64_t)work->index * SLOT_BYTES, record,
                 sizeof(record)) ||
        !Sync())
        return WriteError(errno);
    item.slot = slot;
    item.done = ITEM_DONE;
    if (item.failures) {
        item.failures = 0;
        retriesDirty_ = true;
    }
    if (item.action == GENERATE_COPY)
        pendingCopies_--;
    return publish_ && target_ == TARGET_NEW && !pendingCopies_ ? Publish() : OK;
}

// Section sizes and hashes of the sources
// - a loose dictionary without its entry gets no size, so that nothing matches it
int CacheGenerator::WriteSections()
{
    size_t bytes = (size_t)sourceCount_ * SECTION_BYTES;
    uint8_t *records = (uint8_t *)calloc(bytes ? bytes : 1, 1);
    if (!records)
        return ERR_MEMORY;
    for (uint32_t i = 0; i < sourceCount_; i++) {
        const GenerateSource &source = sources_[i];
        const GenerateItem &first = items_[source.firstItem];
        bool loose = source.kind == SECTION_LOOSE, stored = first.done == ITEM_DONE;
        PackSection section;
        memset(&section, 0, sizeof(section));
        strcpy(section.path, source.path);
        section.kind = source.kind;
        section.firstSlot = source.firstItem;
        section.slotCount = source.itemCount;
        section.sourceEntries = source.entries;
        section.sourceBytes = !loose || stored ? source.bytes : 0;
        section.sourceDirectoryHash = !loose ? source.directoryHash : stored ? first.slot.sourceHash : 0;
        WriteSection(section, records + i * SECTION_BYTES);
    }
    errno = 0;
    bool ok = WriteAt((uint64_t)header_.sectionTableSector * SECTOR_BYTES, records, bytes) && Sync();
    int savedErrno = errno;
    free(records);
    return ok ? OK : WriteError(savedErrno);
}

// The temporary file becomes the cache; both are closed
bool CacheGenerator::Replace()
{
#ifdef _WIN32
    return MoveFileExA(temporaryPath_, cachePath_, MOVEFILE_REPLACE_EXISTING) != 0;
#else
    // Only a file of this maker or one without a readable header, checked at Open
    if (replaceCache_)
        remove(cachePath_);
    return rename(temporaryPath_, cachePath_) == 0;
#endif
}

// The unfinished new file becomes the cache, and is filled in place from here on
int CacheGenerator::Publish()
{
    FreeCopySource();
    errno = 0;
    bool closed = fclose(file_) == 0;
    int closeErrno = errno;
    file_ = NULL;
    if (!closed)
        return WriteError(closeErrno);
    errno = 0;
    if (!Replace())
        return WriteError(errno);
    target_ = TARGET_IN_PLACE;
    copyStopped_ = false;
    errno = 0;
    file_ = fopen(cachePath_, "r+b");
    return file_ ? OK : WriteError(errno);
}

int CacheGenerator::Finish()
{
    int status = OK;
    if (writable_) {
        // Remove our temporary file when an already complete cache exists.
        if (removeTemporary_ && temporaryPath_) {
            removeTemporary_ = false;
            removedTemporary_ = RemoveIfMadeBy(temporaryPath_, generator_);
        }
        bool finished = true, started = false, anyGivenUp = false;
        for (uint32_t i = 0; i < itemCount_; i++) {
            finished = finished && items_[i].done == ITEM_DONE;
            started = started || (items_[i].done == ITEM_DONE && items_[i].slot.state != SLOT_EMPTY);
            anyGivenUp = anyGivenUp || items_[i].givenUp != 0;
        }
        if (file_) {
            if (rewriteSections_ && (finished || (publish_ && prepared_)) && target_ != TARGET_COMPLETE) {
                int writeStatus = WriteSections();
                if (writeStatus != OK)
                    status = writeStatus;
            }
            errno = 0;
            if (fclose(file_) != 0 && status == OK)
                status = WriteError(errno);
            file_ = NULL;
        }
        FreeCopySource();
        // A new file replaces the cache when finished, or when it lacks nothing that the old one has
        bool canPublish =
            started ? (finished || (publish_ && !pendingCopies_)) : (finished && !anyGivenUp && !itemCount_);
        if (target_ == TARGET_NEW && canPublish && status == OK && temporaryPath_) {
            errno = 0;
            if (Replace())
                copyStopped_ = false;
            else
                status = WriteError(errno);
            target_ = finished ? TARGET_COMPLETE : TARGET_IN_PLACE;
        }
        if (retriesDirty_)
            SaveRetries();
    } else {
        if (file_) {
            fclose(file_);
            file_ = NULL;
        }
        FreeCopySource();
    }
    for (uint32_t i = 0; i < sourceCount_; i++)
        if (sources_[i].file) {
            fclose(sources_[i].file);
            sources_[i].file = NULL;
        }
    return status;
}

uint64_t ProbeForeignCopyBytes(const char *cachePath, uint16_t ownGenerator)
{
    if (!cachePath || !cachePath[0])
        return 0;
    PackHeader header;
    uint64_t bytes = 0;
    const char *reason = NULL;
    uint8_t *tables = NULL;
    int status = ReadCache(cachePath, &header, &bytes, &tables, &reason);
    bool foreign = header.formatMajor != 0 && header.generator != ownGenerator;
    if (!foreign) {
        free(tables);
        return 0;
    }
    bool stopped = false;
    if (tables) {
        stopped = FindCopyEnd(cachePath, header, tables, &bytes);
        free(tables);
    } else if (status == OK) {
        stopped = bytes < (uint64_t)header.dataSector * SECTOR_BYTES && !strcmp(reason, "truncated tables");
    }
    return stopped ? bytes : 0;
}

}  // namespace TexCache
