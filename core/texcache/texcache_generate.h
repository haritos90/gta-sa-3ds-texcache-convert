#ifndef GTASA_3DS_TEXCACHE_GENERATE_H
#define GTASA_3DS_TEXCACHE_GENERATE_H

// Resumable console texture cache generator over read-only game archives:
// - plans entries, keeps finished ones, fills the rest
// - each entry is appended, flushed, then its slot written
// - an interruption leaves a valid, resumable file
// - sources are opened read only
// - the caller serialises Read and Commit across threads

#include "texcache.h"

#include <stdio.h>

namespace TexCache {

// Commit status of a copy whose bytes failed their CRC
// - the entry is queued again, as a conversion
const int STATUS_RETRY = -1;
// Sources Only can keep
const unsigned MAX_ONLY = 16;

// Optional directory listing callback supplying file sizes directly:
// - add(context, name, directory, bytes) per entry
// - false: not listed; the plan falls back to readdir
typedef bool (*ListAdd)(void *context, const char *name, bool directory, uint64_t bytes);
typedef bool (*ListDirectory)(const char *path, ListAdd add, void *context);
// A size the listing did not give
const uint64_t UNLISTED_BYTES = ~(uint64_t)0;

enum GenerateAction {
    GENERATE_KEEP = 0,
    GENERATE_CONVERT = 1,
    GENERATE_COPY = 2,
};

enum GenerateTarget {
    // Every entry finished, nothing written
    TARGET_COMPLETE = 0,
    // The existing cache, filled in place
    TARGET_IN_PLACE = 1,
    // textures.cache.tmp, renamed when finished
    TARGET_NEW = 2,
    // Incomplete cache owned by another generator; leave untouched.
    TARGET_FOREIGN = 3,
};

struct GenerateSource {
    char path[64];
    char *fullPath;
    uint32_t kind;
    FILE *file;
    uint64_t bytes;
    uint32_t entries;
    uint64_t directoryHash;
    uint32_t firstItem;
    uint32_t itemCount;
};

struct GenerateItem {
    PackSlot slot;
    uint32_t source;
    uint8_t action;
    uint8_t done;
    // COPY: the old cache's record
    PackSlot copy;
};

// One entry's data between Read, Convert and Commit
struct GenerateWork {
    uint32_t index;
    Buffer input;
    Buffer native;
    uint64_t sourceHash;
    int status;
    unsigned textures;
    ConvertStats stats;
};

class CacheGenerator {
public:
    CacheGenerator(int encoder, uint16_t generator);
    ~CacheGenerator();

    // Before Plan: keep only the named sources
    // - like the host converter's --only; false when full
    bool Only(const char *path);
    // Supply optional directory lister before Plan to avoid stat calls:
    // - without one: readdir, then a stat per file
    void SetLister(ListDirectory lister) { lister_ = lister; }
    // The host converter's sources under a game directory
    // - IMG archives, then models/ dictionaries by path
    // - excluded sources are left out
    bool Plan(const char *gameDirectory);
    // Plan, in the host converter's source order
    // - false: unreadable source or path too long
    // - file: the archive already open, or NULL
    // - bytes: the listed size, or UNLISTED_BYTES
    bool AddImg(const char *normalizedPath, const char *fullPath, FILE *file = NULL);
    bool AddLoose(const char *normalizedPath, const char *fullPath, uint64_t bytes = UNLISTED_BYTES);

    // Picks the target and each entry's action
    // - cachePath must not lie in a source directory
    // - readOnly: decides only, opens nothing for writing
    // - files whose header names another maker are never written
    int Open(const char *cachePath, const char *temporaryPath, bool readOnly = false);
    int Target() const { return target_; }
    const char *TargetReason() const { return reason_; }
    // The cache file's tables read and checked
    bool CacheUsable() const { return cacheUsable_; }
    // Finish removed this maker's leftover temporary file
    bool RemovedTemporary() const { return removedTemporary_; }
    // TARGET_FOREIGN: the file left as is
    const char *ForeignPath() const { return foreignPath_; }

    uint32_t SourceCount() const { return sourceCount_; }
    const GenerateSource &Source(uint32_t index) const { return sources_[index]; }
    uint32_t ItemCount() const { return itemCount_; }
    const GenerateItem &Item(uint32_t index) const { return items_[index]; }
    uint32_t PendingCount() const { return pendingCount_; }
    uint64_t PendingSourceBytes() const { return pendingBytes_; }

    // Texture count of an item from its source head
    // - kept and copied items: their slot's count
    unsigned CountTextures(uint32_t index);

    // Next pending item, or false; one caller at a time
    bool Next(uint32_t *index);

    // I/O: source bytes, or the old native bytes
    int Read(GenerateWork *work);
    // No I/O: conversion of the input
    void Convert(GenerateWork *work);
    // I/O: append, flush, then the slot
    int Commit(GenerateWork *work);

    // Closes files; renames a finished new file
    // - complete: removes this maker's temporary file
    int Finish();

private:
    CacheGenerator(const CacheGenerator &);
    CacheGenerator &operator=(const CacheGenerator &);
    bool Selected(const char *normalizedPath) const;
    bool AddSource(const GenerateSource &source);
    bool AddItem(const GenerateItem &item);
    bool LayoutMatches(const PackHeader &header, const uint8_t *tables, bool *rewriteSections);
    bool ClassifyAgainst(FILE *file, uint64_t fileBytes, const PackHeader &header, const uint8_t *tables);
    bool LoadCopySource(const char *path);
    void FindCopy(GenerateItem *item);
    int CreateNew();
    int PrepareWrites();
    bool WriteAt(uint64_t offset, const void *data, size_t bytes);
    bool Sync();
    bool LooseHash(uint32_t source, uint64_t *hash);

    int encoder_;
    uint16_t generator_;
    GenerateSource *sources_;
    uint32_t sourceCount_;
    uint32_t sourceCapacity_;
    GenerateItem *items_;
    uint32_t itemCount_;
    uint32_t itemCapacity_;
    char *only_[MAX_ONLY];
    uint32_t onlyCount_;
    ListDirectory lister_;

    int target_;
    const char *reason_;
    char *cachePath_;
    char *temporaryPath_;
    FILE *file_;
    PackHeader header_;
    uint32_t appendSector_;
    bool clearCanonical_;
    bool rewriteSections_;
    bool prepared_;
    // Complete at Open: Finish removes our temporary file
    bool removeTemporary_;
    bool cacheUsable_;
    // An own file at the cache path, replaced at the end
    bool replaceCache_;
    bool removedTemporary_;
    const char *foreignPath_;
    uint32_t pendingCount_;
    uint64_t pendingBytes_;
    uint32_t cursor_;

    // The old cache, when entries are copied from it
    FILE *copyFile_;
    PackHeader copyHeader_;
    PackSection *copySections_;
    PackSlot *copySlots_;
    uint8_t *copySlotValid_;
};

}  // namespace TexCache

#endif
