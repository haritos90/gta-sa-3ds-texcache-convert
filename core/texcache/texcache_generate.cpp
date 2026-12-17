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

// Header and tables of a cache this build can use
// - same format major and conversion version
uint8_t *ReadCache(const char *path, PackHeader *header, uint64_t *fileBytes, const char **reason)
{
    // Unreadable or invalid cache headers leave generator as zero.
    memset(header, 0, sizeof(*header));
    FILE *file = fopen(path, "rb");
    if (!file) {
        *reason = errno == ENOENT ? "missing" : "unreadable";
        return NULL;
    }
    uint8_t head[HEADER_BYTES];
    uint8_t *tables = NULL;
    *reason = "header";
    if (!FileBytes(file, fileBytes) || !ReadAt(file, 0, head, sizeof(head)) ||
        ReadHeader(head, sizeof(head), header) != OK) {
        memset(header, 0, sizeof(*header));
    } else {
        *reason = "conversion version";
        if (header->conversionMajor == CONVERSION_MAJOR && header->conversionMinor == CONVERSION_MINOR &&
            header->conversionPatch == CONVERSION_PATCH) {
            *reason = "truncated tables";
            size_t bytes = (size_t)header->dataSector * SECTOR_BYTES;
            if ((uint64_t)bytes <= *fileBytes && (tables = (uint8_t *)malloc(bytes)) != NULL &&
                !ReadAt(file, 0, tables, bytes)) {
                free(tables);
                tables = NULL;
            }
        }
    }
    fclose(file);
    return tables;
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
// - preserves pre-listed sizes and sets opened false when unlistable
bool WalkTxd(const char *root, const char *relative, Names *files, int depth, ListDirectory lister, bool *opened)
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
            return true;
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
            FindClose(handle);
        }
#else
        DIR *directory = opendir(path);
        if (!directory)
            return true;
        *opened = true;
        for (;;) {
            struct dirent *entry = readdir(directory);
            if (!entry)
                break;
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
            ok = depth < 8 && WalkTxd(root, child, files, depth + 1, lister, &below);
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
      itemCount_(0), itemCapacity_(0), onlyCount_(0), lister_(NULL), target_(TARGET_COMPLETE), reason_(""),
      cachePath_(NULL), temporaryPath_(NULL), file_(NULL), appendSector_(0), clearCanonical_(false),
      rewriteSections_(false), prepared_(false), removeTemporary_(false), cacheUsable_(false), replaceCache_(false),
      removedTemporary_(false), foreignPath_(NULL), pendingCount_(0), pendingBytes_(0), cursor_(0), copyFile_(NULL),
      copySections_(NULL), copySlots_(NULL), copySlotValid_(NULL)
{
    memset(&header_, 0, sizeof(header_));
    memset(&copyHeader_, 0, sizeof(copyHeader_));
}

CacheGenerator::~CacheGenerator()
{
    Finish();
    for (uint32_t i = 0; i < sourceCount_; i++)
        free(sources_[i].fullPath);
    free(sources_);
    free(items_);
    free(cachePath_);
    free(temporaryPath_);
    for (uint32_t i = 0; i < onlyCount_; i++)
        free(only_[i]);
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

bool CacheGenerator::Plan(const char *gameDirectory)
{
    Names candidates = {NULL, NULL, 0, 0};
    bool ok = AddName(&candidates, "models/gta3.img") && AddName(&candidates, "models/gta_int.img");
    char dat[256], full[512];
    // Try exact path on FAT before case-insensitive fallback:
    // - else the stored spelling, as before
    JoinPath(full, sizeof(full), gameDirectory, "data/gta.dat");
    FILE *opened = ok ? fopen(full, "rb") : NULL;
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
            if (!ResolveCase(gameDirectory, candidates.items[i], relative, sizeof(relative)))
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
        ok = WalkTxd(gameDirectory, "models", &loose, 0, lister_, &listed);
    if (ok && !listed && ResolveCase(gameDirectory, "models", models, sizeof(models)))
        ok = WalkTxd(gameDirectory, models, &loose, 0, lister_, &listed);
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

bool CacheGenerator::AddImg(const char *normalizedPath, const char *fullPath, FILE *file)
{
    bool selected = Selected(normalizedPath);
    if (!selected || strlen(normalizedPath) >= sizeof(((GenerateSource *)0)->path)) {
        if (file)
            fclose(file);
        return !selected;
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
    if (!FileBytes(file, &source.bytes) || !ReadAt(file, 0, head, sizeof(head)) ||
        ReadImgCount(head, sizeof(head), &count) != OK) {
        fclose(file);
        return false;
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
        for (uint32_t i = 0; i < count; i++)
            if (IsTxdName(entries[i].name))
                order[txds++] = i;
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
        return false;
    // Use pre-listed file size when available to avoid stat:
    // - a stat opens and closes the file
    if (bytes == UNLISTED_BYTES) {
#ifdef _WIN32
        WIN32_FILE_ATTRIBUTE_DATA info;
        if (!GetFileAttributesExA(fullPath, GetFileExInfoStandard, &info) ||
            (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
            return false;
        if ((info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
            FILE *file = fopen(fullPath, "rb");
            if (!file)
                return false;
            bool sized = FileBytes(file, &bytes);
            fclose(file);
            if (!sized)
                return false;
        } else {
            bytes = ((uint64_t)info.nFileSizeHigh << 32) | info.nFileSizeLow;
        }
#else
        struct stat info;
        if (stat(fullPath, &info) != 0)
            return false;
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
            (source.kind == SECTION_IMG && section.sourceDirectoryHash != source.directoryHash))
            *rewriteSections = true;
    }
    return true;
}

// Keeps finished entries of the same identity
// - unsupported entries stay unsupported
// - loose entries also need the same source size
bool CacheGenerator::ClassifyAgainst(FILE *file, uint64_t fileBytes, const PackHeader &header, const uint8_t *tables)
{
    (void)file;
    appendSector_ = header.dataSector;
    for (uint32_t i = 0; i < itemCount_; i++) {
        GenerateItem &item = items_[i];
        const GenerateSource &source = sources_[item.source];
        PackSlot slot;
        item.action = GENERATE_CONVERT;
        item.done = 0;
        if (ReadSlot(tables + (size_t)header.slotTableSector * SECTOR_BYTES + i * SLOT_BYTES, &slot) != OK)
            continue;
        uint64_t end = ((uint64_t)slot.nativeSector + slot.nativeSectors) * SECTOR_BYTES;
        bool usable = SlotUsable(slot) && slot.nativeSector >= header.dataSector && end <= fileBytes;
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
        if (same && (usable || slot.state == SLOT_UNSUPPORTED)) {
            item.slot = slot;
            item.action = GENERATE_KEEP;
            item.done = 1;
        }
    }
    return true;
}

bool CacheGenerator::LoadCopySource(const char *path)
{
    uint64_t bytes = 0;
    const char *reason = NULL;
    uint8_t *tables = ReadCache(path, &copyHeader_, &bytes, &reason);
    if (!tables)
        return false;
    copySections_ = (PackSection *)malloc((copyHeader_.sectionCount ? copyHeader_.sectionCount : 1) * sizeof(PackSection));
    copySlots_ = (PackSlot *)malloc((copyHeader_.slotCount ? copyHeader_.slotCount : 1) * sizeof(PackSlot));
    copySlotValid_ = (uint8_t *)malloc(copyHeader_.slotCount ? copyHeader_.slotCount : 1);
    copyFile_ = fopen(path, "rb");
    if (!copySections_ || !copySlots_ || !copySlotValid_ || !copyFile_) {
        free(tables);
        return false;
    }
    for (uint32_t i = 0; i < copyHeader_.sectionCount; i++)
        if (ReadSection(tables + (size_t)copyHeader_.sectionTableSector * SECTOR_BYTES + i * SECTION_BYTES,
                        &copySections_[i]) != OK)
            copySections_[i].kind = 0;
    for (uint32_t i = 0; i < copyHeader_.slotCount; i++) {
        PackSlot &slot = copySlots_[i];
        bool valid = ReadSlot(tables + (size_t)copyHeader_.slotTableSector * SECTOR_BYTES + i * SLOT_BYTES, &slot) == OK;
        uint64_t end = ((uint64_t)slot.nativeSector + slot.nativeSectors) * SECTOR_BYTES;
        valid = valid && (slot.state == SLOT_UNSUPPORTED ||
                          (SlotUsable(slot) && slot.nativeSector >= copyHeader_.dataSector && end <= bytes));
        copySlotValid_[i] = valid ? 1 : 0;
    }
    free(tables);
    return true;
}

// An old entry of the same identity, if any
void CacheGenerator::FindCopy(GenerateItem *item)
{
    if (!copyFile_)
        return;
    const GenerateSource &source = sources_[item->source];
    for (uint32_t s = 0; s < copyHeader_.sectionCount; s++) {
        const PackSection &section = copySections_[s];
        if (section.kind != source.kind || strcmp(section.path, source.path) != 0)
            continue;
        if ((uint64_t)section.firstSlot + section.slotCount > copyHeader_.slotCount)
            return;
        if (source.kind == SECTION_LOOSE && section.sourceBytes != source.bytes)
            return;
        for (uint32_t i = section.firstSlot; i < section.firstSlot + section.slotCount; i++) {
            const PackSlot &slot = copySlots_[i];
            if (copySlotValid_[i] && SameName(slot.name, item->slot.name) &&
                slot.sourceSector == item->slot.sourceSector && slot.sourceSectors == item->slot.sourceSectors) {
                item->copy = slot;
                item->action = GENERATE_COPY;
                return;
            }
        }
        return;
    }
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
    for (uint32_t i = 0; i < itemCount_; i++) {
        items_[i].action = GENERATE_CONVERT;
        items_[i].done = 0;
        WriteSlot(items_[i].slot, tables + (size_t)header.slotTableSector * SECTOR_BYTES + i * SLOT_BYTES);
    }
    file_ = fopen(temporaryPath_, "w+b");
    bool ok = file_ && fwrite(tables, 1, bytes, file_) == bytes && Sync();
    free(tables);
    if (!ok)
        return ERR_TRUNCATED;
    header_ = header;
    appendSector_ = header.dataSector;
    return OK;
}

int CacheGenerator::Open(const char *cachePath, const char *temporaryPath, bool readOnly)
{
    cachePath_ = Duplicate(cachePath);
    temporaryPath_ = Duplicate(temporaryPath);
    if (!cachePath_ || !temporaryPath_)
        return ERR_MEMORY;
    PackHeader header;
    uint64_t bytes = 0;
    const char *reason = NULL;
    uint8_t *tables = ReadCache(cachePath, &header, &bytes, &reason);
    bool cacheUsable = tables != NULL;
    cacheUsable_ = cacheUsable;
    // Only modify or replace cache files created by this generator.
    bool cachePresent = cacheUsable || strcmp(reason, "missing") != 0;
    bool cacheOwn = header.generator == generator_;
    bool rewrite = false;
    if (tables && LayoutMatches(header, tables, &rewrite)) {
        ClassifyAgainst(NULL, bytes, header, tables);
        free(tables);
        pendingCount_ = 0;
        for (uint32_t i = 0; i < itemCount_; i++)
            if (items_[i].action != GENERATE_KEEP) {
                pendingCount_++;
                pendingBytes_ += (uint64_t)items_[i].slot.sourceSectors * SECTOR_BYTES;
            }
        if (!pendingCount_) {
            target_ = TARGET_COMPLETE;
            reason_ = "every entry current";
            // Our leftover temporary file goes at Finish
            removeTemporary_ = !readOnly;
            return OK;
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
        reason_ = "missing or stale entries";
        header_ = header;
        clearCanonical_ = (header.flags & HEADER_CANONICAL) != 0;
        rewriteSections_ = rewrite;
        if (readOnly)
            return OK;
        file_ = fopen(cachePath, "r+b");
        return file_ ? OK : ERR_TRUNCATED;
    }
    free(tables);
    reason_ = cacheUsable ? "different sources" : reason;
    if (cachePresent && !cacheOwn) {
        target_ = TARGET_FOREIGN;
        foreignPath_ = cachePath_;
        reason_ = cacheUsable ? "different sources in a file made elsewhere" : reason;
        return OK;
    }
    replaceCache_ = cachePresent;

    // A new file: resume the temporary one if it fits
    target_ = TARGET_NEW;
    rewriteSections_ = true;
    tables = ReadCache(temporaryPath, &header, &bytes, &reason);
    // A readable temporary file of another maker stays
    if (header.formatMajor != 0 && header.generator != generator_) {
        free(tables);
        target_ = TARGET_FOREIGN;
        foreignPath_ = temporaryPath_;
        reason_ = "temporary file made elsewhere";
        return OK;
    }
    if (tables && LayoutMatches(header, tables, &rewrite)) {
        ClassifyAgainst(NULL, bytes, header, tables);
        header_ = header;
        file_ = readOnly ? NULL : fopen(temporaryPath, "r+b");
        free(tables);
        if (!readOnly && !file_)
            return ERR_TRUNCATED;
    } else {
        free(tables);
        for (uint32_t i = 0; readOnly && i < itemCount_; i++) {
            items_[i].action = GENERATE_CONVERT;
            items_[i].done = 0;
        }
        int status = readOnly ? OK : CreateNew();
        if (status != OK)
            return status;
    }
    if (cacheUsable)
        LoadCopySource(cachePath);
    pendingCount_ = 0;
    for (uint32_t i = 0; i < itemCount_; i++) {
        GenerateItem &item = items_[i];
        if (item.action == GENERATE_KEEP)
            continue;
        FindCopy(&item);
        pendingCount_++;
        if (item.action == GENERATE_CONVERT)
            pendingBytes_ += (uint64_t)item.slot.sourceSectors * SECTOR_BYTES;
    }
    return OK;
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
    if (target_ != TARGET_IN_PLACE && target_ != TARGET_NEW)
        return false;
    while (cursor_ < itemCount_ && (items_[cursor_].action == GENERATE_KEEP || items_[cursor_].done))
        cursor_++;
    if (cursor_ >= itemCount_)
        return false;
    *index = cursor_;
    // Claimed: the next call moves on
    items_[cursor_].done = 2;
    return true;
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
        return ReadAt(copyFile_, (uint64_t)item.copy.nativeSector * SECTOR_BYTES, data, item.copy.nativeBytes)
                   ? OK
                   : ERR_TRUNCATED;
    }
    if (source.kind == SECTION_IMG) {
        uint64_t end = ((uint64_t)item.slot.sourceSector + item.slot.sourceSectors) * SECTOR_BYTES;
        if (end > source.bytes) {
            work->status = ERR_RANGE;
            return OK;
        }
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
    ok = ok && (data || !bytes) && (!bytes || ReadAt(file, 0, data, (size_t)bytes));
    fclose(file);
    return ok ? OK : ERR_TRUNCATED;
}

void CacheGenerator::Convert(GenerateWork *work)
{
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
    if (work->status != OK)
        return;
    work->sourceHash = Fnv1a64(FNV_OFFSET, work->input.Data(), work->input.Size());
    work->status = ConvertDictionary(work->input.Data(), work->input.Size(), &work->native, &work->textures,
                                     &work->stats, encoder_);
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
#ifdef _WIN32
    return fflush(file_) == 0 && _commit(_fileno(file_)) == 0;
#else
    return fflush(file_) == 0 && fsync(fileno(file_)) == 0;
#endif
}

// Before the first change: the canonical flag goes
// - the settings it may write join the header's
int CacheGenerator::PrepareWrites()
{
    if (prepared_)
        return OK;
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
    return WriteAt(0, head, sizeof(head)) && Sync() ? OK : ERR_TRUNCATED;
}

int CacheGenerator::Commit(GenerateWork *work)
{
    GenerateItem &item = items_[work->index];
    int status = PrepareWrites();
    if (status != OK)
        return status;
    // Out of memory is not a property of the source
    if (work->status == ERR_MEMORY)
        return ERR_MEMORY;
    if (work->status == STATUS_RETRY) {
        item.action = GENERATE_CONVERT;
        item.done = 0;
        if (cursor_ > work->index)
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
        if (!WriteAt((uint64_t)appendSector_ * SECTOR_BYTES, data.Data(), data.Size()) ||
            fwrite(padding, 1, pad, file_) != pad || !Sync())
            return ERR_TRUNCATED;
        appendSector_ += slot.nativeSectors;
    } else {
        slot.state = SLOT_UNSUPPORTED;
        slot.status = (uint8_t)work->status;
    }
    // The slot commits the entry
    uint8_t record[SLOT_BYTES];
    WriteSlot(slot, record);
    if (!WriteAt((uint64_t)header_.slotTableSector * SECTOR_BYTES + (uint64_t)work->index * SLOT_BYTES, record,
                 sizeof(record)) ||
        !Sync())
        return ERR_TRUNCATED;
    item.slot = slot;
    item.done = 1;
    return OK;
}

int CacheGenerator::Finish()
{
    int status = OK;
    // Remove our temporary file when an already complete cache exists.
    if (removeTemporary_ && temporaryPath_) {
        removeTemporary_ = false;
        removedTemporary_ = RemoveIfMadeBy(temporaryPath_, generator_);
    }
    bool finished = true;
    for (uint32_t i = 0; i < itemCount_; i++)
        finished = finished && items_[i].done == 1;
    if (file_) {
        // Section sizes and hashes of the sources
        if (rewriteSections_ && finished && target_ != TARGET_COMPLETE) {
            size_t bytes = (size_t)sourceCount_ * SECTION_BYTES;
            uint8_t *records = (uint8_t *)calloc(bytes ? bytes : 1, 1);
            for (uint32_t i = 0; records && i < sourceCount_; i++) {
                const GenerateSource &source = sources_[i];
                PackSection section;
                memset(&section, 0, sizeof(section));
                strcpy(section.path, source.path);
                section.kind = source.kind;
                section.firstSlot = source.firstItem;
                section.slotCount = source.itemCount;
                section.sourceEntries = source.entries;
                section.sourceBytes = source.bytes;
                section.sourceDirectoryHash =
                    source.kind == SECTION_IMG ? source.directoryHash : items_[source.firstItem].slot.sourceHash;
                WriteSection(section, records + i * SECTION_BYTES);
            }
            if (!records || !WriteAt((uint64_t)header_.sectionTableSector * SECTOR_BYTES, records, bytes) || !Sync())
                status = ERR_TRUNCATED;
            free(records);
        }
        if (fclose(file_) != 0)
            status = ERR_TRUNCATED;
        file_ = NULL;
    }
    if (copyFile_) {
        fclose(copyFile_);
        copyFile_ = NULL;
    }
    // A finished new file replaces the cache
    if (target_ == TARGET_NEW && finished && status == OK && temporaryPath_) {
#ifdef _WIN32
        if (!MoveFileExA(temporaryPath_, cachePath_, MOVEFILE_REPLACE_EXISTING))
            status = ERR_TRUNCATED;
#else
        // Only a file of this maker, checked at Open
        if (replaceCache_)
            remove(cachePath_);
        if (rename(temporaryPath_, cachePath_) != 0)
            status = ERR_TRUNCATED;
#endif
        target_ = TARGET_COMPLETE;
    }
    for (uint32_t i = 0; i < sourceCount_; i++)
        if (sources_[i].file) {
            fclose(sources_[i].file);
            sources_[i].file = NULL;
        }
    free(copySections_);
    free(copySlots_);
    free(copySlotValid_);
    copySections_ = NULL;
    copySlots_ = NULL;
    copySlotValid_ = NULL;
    return status;
}

}  // namespace TexCache
