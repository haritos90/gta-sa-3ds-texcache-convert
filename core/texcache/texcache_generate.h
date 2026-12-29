#ifndef GTASA_3DS_TEXCACHE_GENERATE_H
#define GTASA_3DS_TEXCACHE_GENERATE_H

// Resumable console texture cache generator over read-only game archives:
// - plans entries, keeps finished ones, fills the rest
// - each entry is appended, flushed, then its slot written
// - an interruption leaves a valid, resumable file
// - a failed read or allocation leaves every existing file alone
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
// Launches a failing dictionary is retried before it is skipped until its source or app version changes
const uint32_t MAX_LAUNCH_RETRIES = 3;

// Optional directory listing callback supplying file sizes directly:
// - add(context, name, directory, bytes) per entry
// - false: not listed; the plan falls back to readdir
typedef bool (*ListAdd)(void *context, const char *name, bool directory, uint64_t bytes);
typedef bool (*ListDirectory)(const char *path, ListAdd add, void *context);
// A size the listing did not give
const uint64_t UNLISTED_BYTES = ~(uint64_t)0;
// Optional report of a source that Plan leaves out
typedef void (*ReportSkipped)(const char *path, const char *reason);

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
    // Known only from the cache: the archive is gone by name
    bool absent;
};

// A source that is there but cannot be planned
struct LeftOutSource {
    char path[sizeof(((GenerateSource *)0)->path)];
    const char *reason;
};

enum GenerateState {
    ITEM_OPEN = 0,
    ITEM_DONE = 1,
    // Given out by Next; left for a later launch without a Commit
    ITEM_CLAIMED = 2,
    // Waits for RetryPostponed
    ITEM_POSTPONED = 3,
};

struct GenerateItem {
    PackSlot slot;
    uint32_t source;
    uint8_t action;
    // GenerateState
    uint8_t done;
    // Failed launches loaded from or recorded in the retry file
    uint8_t failures;
    // Non-zero when skipped after reaching the launch retry limit
    uint8_t givenUp;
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
    void SetSkipReport(ReportSkipped skipped) { skipped_ = skipped; }
    // Asked while Convert runs; false there cancels the entry
    void SetProceed(ConvertProceed proceed) { proceed_ = proceed; }
    // Give an unfinished file the cache's name, so that the game uses it:
    // - copies go in first; then it holds all that the old cache can give
    // - entries of an unfinished file for other sources are kept too
    // - without this only a finished file takes the name
    void SetPublishUnfinished(bool publish) { publish_ = publish; }
    // Keep the entries of archives that are gone by name:
    // - this maker's file keeps their sections, and so does a rebuilt one
    // - without this a rebuilt file holds only the sources of the plan
    void SetKeepAbsent(bool keep) { keepAbsent_ = keep; }
    // Persist per-dictionary failure counts beside the cache across launches:
    // - entries that reach maxRetries are skipped until source or appVersion changes
    void SetRetryFile(const char *retryPath, const char *appVersion, uint32_t maxRetries = MAX_LAUNCH_RETRIES);
    // The host converter's sources under a game directory
    // - IMG archives, then models/ dictionaries by path
    // - excluded sources are left out
    // - so is a file the cache cannot hold, without a failure
    // - a source that has to be copied again is left to Open
    bool Plan(const char *gameDirectory);
    // Plan, in the host converter's source order
    // - false: no memory, or an archive that could not be read
    // - file: the archive already open, or NULL
    // - bytes: the listed size, or UNLISTED_BYTES
    bool AddImg(const char *normalizedPath, const char *fullPath, FILE *file = NULL);
    bool AddLoose(const char *normalizedPath, const char *fullPath, uint64_t bytes = UNLISTED_BYTES);

    // Picks the target and each entry's action
    // - cachePath must not lie in a source directory
    // - readOnly: decides only, opens nothing for writing
    // - files whose readable header names another maker are never written
    // - not OK: a file could not be read or written, and none lost an entry
    // - ERR_INCOMPLETE: BadSource has to be copied again, and no file was touched
    int Open(const char *cachePath, const char *temporaryPath, bool readOnly = false);
    // Open the target chosen by a read-only Open for writing
    int BeginWrite();
    int Target() const { return target_; }
    const char *TargetReason() const { return reason_; }
    // The source that ends the plan, by its path in the game directory, or NULL
    const char *BadSource() const { return badSource_[0] ? badSource_ : NULL; }
    // "incomplete" or "unreadable"
    const char *BadSourceReason() const { return badReason_; }
    // The cache file's tables read and checked
    bool CacheUsable() const { return cacheUsable_; }
    // The cache file is the start of a copy that stopped
    // - its bytes: up to the last entry that is there
    // - no longer once this maker's file has its lost entries cleared
    bool CopyStopped() const { return copyStopped_; }
    uint64_t CopiedBytes() const { return copiedBytes_; }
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
    uint32_t GivenUpCount() const { return givenUpCount_; }
    // True when continuing an existing cache, copying entries, or retrying a prior failure
    bool IsResuming() const;

    // Texture count of an item from its source head
    // - kept and copied items: their slot's count
    unsigned CountTextures(uint32_t index);

    // Next pending item, or false; one caller at a time
    bool Next(uint32_t *index);
    // Set aside an item that found no memory beside the others in flight
    void Postpone(uint32_t index);
    // Open the items set aside again; false when there are none
    bool RetryPostponed();
    // Record a per-launch failure for an item; returns the updated launch failure count
    uint32_t RecordFailure(uint32_t index);

    // I/O: source bytes, or the old native bytes
    // - not OK: only this item failed
    int Read(GenerateWork *work);
    // No I/O: conversion of the input
    void Convert(GenerateWork *work);
    // I/O: append, flush, then the slot
    // - not OK: the file cannot be written
    int Commit(GenerateWork *work);

    // Closes files; renames a finished new file
    // - complete: removes this maker's temporary file
    int Finish();

private:
    CacheGenerator(const CacheGenerator &);
    CacheGenerator &operator=(const CacheGenerator &);
    bool Selected(const char *normalizedPath) const;
    bool Skip(const char *path, const char *reason);
    bool LeaveOut(const char *path, const char *reason, const char *detail);
    int FindLeftOut(const char *path);
    bool AddSource(const GenerateSource &source);
    bool AddItem(const GenerateItem &item);
    bool AddAbsent(const PackSection &section, const uint8_t *records, uint32_t place);
    bool AdoptAbsent(const PackHeader &header, const uint8_t *tables);
    void Reopen(GenerateItem *item) const;
    bool LayoutMatches(const PackHeader &header, const uint8_t *tables, bool *rewriteSections);
    void ClassifyAgainst(uint64_t fileBytes, const PackHeader &header, const uint8_t *tables);
    int LoadCopySource(const char *path);
    void FreeCopySource();
    const PackSlot *FindCopy(const GenerateItem &item) const;
    int CountCopies(const char *path, uint32_t *count);
    int CreateNew();
    int PrepareWrites();
    int WriteSections();
    bool Replace();
    int Publish();
    bool WriteAt(uint64_t offset, const void *data, size_t bytes);
    bool Sync();

    struct RetryRecord {
        char path[sizeof(((GenerateSource *)0)->path)];
        char name[sizeof(((PackSlot *)0)->name)];
        uint32_t kind;
        uint32_t sourceSector;
        uint32_t sourceSectors;
        uint64_t sourceTag;
        uint8_t failures;
    };

    bool LoadRetries();
    uint8_t FindRetries(const GenerateItem &item) const;
    void ApplyRetries();
    bool SaveRetries();
    void FreeRetries();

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
    char badSource_[sizeof(((GenerateSource *)0)->path)];
    const char *badReason_;
    LeftOutSource *leftOut_;
    uint32_t leftOutCount_;
    uint32_t leftOutCapacity_;
    ListDirectory lister_;
    ReportSkipped skipped_;
    ConvertProceed proceed_;

    int target_;
    const char *reason_;
    char *cachePath_;
    char *temporaryPath_;
    FILE *file_;
    PackHeader header_;
    uint32_t appendSector_;
    bool clearCanonical_;
    bool rewriteSections_;
    // Slots whose data is gone: cleared before new data takes its place
    bool staleSlots_;
    bool publish_;
    bool keepAbsent_;
    // Copies that are not in the new file yet
    uint32_t pendingCopies_;
    bool prepared_;
    // Complete at Open: Finish removes our temporary file
    bool removeTemporary_;
    bool cacheUsable_;
    // An own file at the cache path, replaced at the end
    bool replaceCache_;
    bool copyStopped_;
    uint64_t copiedBytes_;
    bool removedTemporary_;
    const char *foreignPath_;
    uint32_t pendingCount_;
    uint64_t pendingBytes_;
    uint32_t cursor_;
    // The action Next looks for
    uint8_t pass_;

    // The old cache, when entries are copied from it
    FILE *copyFile_;
    PackHeader copyHeader_;
    PackSection *copySections_;
    PackSlot *copySlots_;
    uint8_t *copySlotValid_;

    // Persistent per-dictionary launch retry tracking
    char *retryPath_;
    char *appVersion_;
    uint32_t maxRetries_;
    RetryRecord *retries_;
    uint32_t retryCount_;
    uint32_t retryCapacity_;
    bool retriesDirty_;
    uint32_t givenUpCount_;
    bool writable_;
    bool resumedTemporary_;
    bool promoteTemporary_;
};

// Inspect a cache file read-only for an incomplete copy made by another generator.
// Returns the usable byte prefix when the copy stopped early, or 0 otherwise.
uint64_t ProbeForeignCopyBytes(const char *cachePath, uint16_t ownGenerator);

}  // namespace TexCache

#endif
