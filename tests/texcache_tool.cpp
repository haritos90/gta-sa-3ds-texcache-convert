#include "texcache.h"
#include "texcache_generate.h"
#include "texcache_host.h"
#include "texcache_ui.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <cctype>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace {

int failures;

#define CHECK(condition)                                                                                               \
    do {                                                                                                               \
        if (!(condition)) {                                                                                            \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition);                                            \
            failures++;                                                                                                \
        }                                                                                                              \
    } while (0)

typedef std::vector<uint8_t> Bytes;

std::string work;
FILE *quiet;

void Put16(Bytes &bytes, uint16_t value)
{
    bytes.push_back((uint8_t)value);
    bytes.push_back((uint8_t)(value >> 8));
}

void Put32(Bytes &bytes, uint32_t value)
{
    for (int i = 0; i < 4; i++)
        bytes.push_back((uint8_t)(value >> (8 * i)));
}

void PutChunk(Bytes &bytes, uint32_t type, const Bytes &payload)
{
    Put32(bytes, type);
    Put32(bytes, (uint32_t)payload.size());
    Put32(bytes, 0x1803ffff);
    bytes.insert(bytes.end(), payload.begin(), payload.end());
}

// One D3D9 X8R8G8B8 or A8R8G8B8 texture
Bytes Texture(const char *name, unsigned width, unsigned height, uint8_t seed, bool alpha)
{
    Bytes data;
    Put32(data, 9);
    Put32(data, 0x1102);
    char text[64] = {0};
    strncpy(text, name, 31);
    data.insert(data.end(), text, text + 64);
    Put32(data, alpha ? 0x0500 : 0x0600);
    Put32(data, alpha ? 21 : 22);
    Put16(data, (uint16_t)width);
    Put16(data, (uint16_t)height);
    data.push_back(32);
    data.push_back(1);
    data.push_back(4);
    data.push_back(alpha ? 1 : 0);
    Put32(data, width * height * 4);
    for (unsigned i = 0; i < width * height; i++) {
        data.push_back((uint8_t)(seed + i));
        data.push_back((uint8_t)(seed * 3 + i / width * 9));
        data.push_back((uint8_t)(255 - seed - i % width * 7));
        data.push_back(alpha ? (uint8_t)(i * 5) : 255);
    }
    return data;
}

Bytes Txd(const std::vector<Bytes> &textures)
{
    Bytes inner, info;
    Put16(info, (uint16_t)textures.size());
    Put16(info, 2);
    PutChunk(inner, TexCache::RW_STRUCT, info);
    for (const Bytes &texture : textures) {
        Bytes native;
        PutChunk(native, TexCache::RW_STRUCT, texture);
        PutChunk(native, TexCache::RW_EXTENSION, Bytes());
        PutChunk(inner, TexCache::RW_TEXTURENATIVE, native);
    }
    PutChunk(inner, TexCache::RW_EXTENSION, Bytes());
    Bytes txd;
    PutChunk(txd, TexCache::RW_TEXDICTIONARY, inner);
    return txd;
}

struct Entry {
    std::string name;
    Bytes data;
    uint32_t forceSector = 0;
};

Bytes Img(const std::vector<Entry> &entries)
{
    uint32_t sector = 1;
    Bytes directory;
    const char magic[] = "VER2";
    directory.insert(directory.end(), magic, magic + 4);
    Put32(directory, (uint32_t)entries.size());
    std::vector<uint32_t> sectors;
    for (const Entry &entry : entries) {
        uint32_t count = (uint32_t)((entry.data.size() + 2047) / 2048);
        Put32(directory, entry.forceSector ? entry.forceSector : sector);
        Put16(directory, (uint16_t)count);
        Put16(directory, 0);
        char name[24] = {0};
        strncpy(name, entry.name.c_str(), 23);
        directory.insert(directory.end(), name, name + 24);
        sectors.push_back(sector);
        sector += count;
    }
    Bytes image((size_t)sector * 2048, 0);
    memcpy(image.data(), directory.data(), directory.size());
    for (size_t i = 0; i < entries.size(); i++)
        memcpy(image.data() + (size_t)sectors[i] * 2048, entries[i].data.data(), entries[i].data.size());
    return image;
}

bool WriteFile(const std::string &path, const Bytes &data)
{
    FILE *file = fopen(path.c_str(), "wb");
    if (!file)
        return false;
    bool ok = fwrite(data.data(), 1, data.size(), file) == data.size();
    return fclose(file) == 0 && ok;
}

Bytes ReadFile(const std::string &path)
{
    Bytes data;
    FILE *file = fopen(path.c_str(), "rb");
    if (!file)
        return data;
    int c;
    while ((c = fgetc(file)) != EOF)
        data.push_back((uint8_t)c);
    fclose(file);
    return data;
}

void Remove(const std::string &path)
{
    struct stat info;
    if (lstat(path.c_str(), &info) != 0)
        return;
    if (S_ISDIR(info.st_mode)) {
        chmod(path.c_str(), 0755);
        DIR *directory = opendir(path.c_str());
        while (directory) {
            struct dirent *entry = readdir(directory);
            if (!entry)
                break;
            if (strcmp(entry->d_name, ".") && strcmp(entry->d_name, ".."))
                Remove(path + "/" + entry->d_name);
        }
        if (directory)
            closedir(directory);
        rmdir(path.c_str());
    } else {
        unlink(path.c_str());
    }
}

// Every file under a tree with its contents
void Snapshot(const std::string &root, const std::string &relative, std::map<std::string, Bytes> *files)
{
    DIR *directory = opendir((root + relative).c_str());
    while (directory) {
        struct dirent *entry = readdir(directory);
        if (!entry)
            break;
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
            continue;
        std::string child = relative + "/" + entry->d_name;
        struct stat info;
        stat((root + child).c_str(), &info);
        if (S_ISDIR(info.st_mode))
            Snapshot(root, child, files);
        else
            (*files)[child] = ReadFile(root + child);
    }
    if (directory)
        closedir(directory);
}

std::string game;

void BuildGame()
{
    game = work + "/game";
    mkdir(game.c_str(), 0755);
    mkdir((game + "/models").c_str(), 0755);
    mkdir((game + "/models/txd").c_str(), 0755);
    mkdir((game + "/data").c_str(), 0755);
    std::vector<Entry> entries(6);
    entries[0].name = "first.dff";
    entries[0].data = Bytes(3000, 7);
    entries[1].name = "one.txd";
    entries[1].data = Txd({Texture("alpha", 16, 16, 1, false), Texture("beta", 32, 8, 2, true)});
    entries[2].name = "Two.TXD";
    entries[2].data = Txd({Texture("gamma", 64, 64, 3, false)});
    Bytes bad = Txd({Texture("odd", 16, 16, 4, false)});
    bad[12 + 16 + 12 + 12 + 80] = 12;  // width 12
    entries[3].name = "bad.txd";
    entries[3].data = bad;
    Bytes bad2 = Txd({Texture("delta", 8, 8, 5, false)});
    bad2[12 + 16 + 12 + 12 + 82] = 12;  // height 12 (unsupported)
    entries[4].name = "away.txd";
    entries[4].data = bad2;
    entries[5].name = "three.txd";
    entries[5].data = Txd({Texture("epsilon", 8, 8, 6, true), Texture("zeta", 4, 4, 7, false)});
    CHECK(WriteFile(game + "/models/gta3.img", Img(entries)));
    std::vector<Entry> extra(1);
    extra[0].name = "extra.txd";
    extra[0].data = Txd({Texture("eta", 16, 32, 8, false)});
    CHECK(WriteFile(game + "/models/EXTRA.IMG", Img(extra)));
    const char dat[] = "# data\r\nIMG MODELS\\EXTRA.IMG\r\nIDE x\r\n";
    CHECK(WriteFile(game + "/data/gta.dat", Bytes(dat, dat + sizeof(dat) - 1)));
    CHECK(WriteFile(game + "/models/fonts.txd", Txd({Texture("font", 32, 32, 9, true)})));
    CHECK(WriteFile(game + "/models/txd/LOADSCS.txd", Txd({Texture("load", 16, 16, 10, false)})));
    CHECK(WriteFile(game + "/models/txd/empty.txd", Txd({})));
    // CPU-locked sources get no section
    CHECK(WriteFile(game + "/models/PARTICLE.TXD", Txd({Texture("roadsignfont", 16, 16, 10, false)})));
}

bool Run(const std::string &output, unsigned jobs, bool rebuild, TexCacheHost::Summary *summary,
         std::vector<std::string> only = std::vector<std::string>(), int encoder = TexCache::ENCODER_MEDIUM)
{
    TexCacheHost::Options options;
    options.gameDirectory = game;
    options.outputDirectory = output;
    options.jobs = jobs;
    options.rebuild = rebuild;
    options.only = only;
    options.encoder = encoder;
    options.log = quiet;
    return TexCacheHost::Convert(options, summary) == 0;
}

std::string Cache(const std::string &output)
{
    return output + "/" + TexCacheHost::CACHE_FILE;
}

void Rewrite(const std::string &path, size_t offset, const Bytes &bytes)
{
    Bytes data = ReadFile(path);
    memcpy(data.data() + offset, bytes.data(), bytes.size());
    WriteFile(path, data);
}

void TestStructure(const Bytes &cache)
{
    TexCache::PackHeader header;
    CHECK(TexCache::ReadHeader(cache.data(), cache.size(), &header) == TexCache::OK);
    CHECK(header.sectionCount == 5 && header.slotCount == 9);
    CHECK(header.generator == TexCache::GENERATOR_HOST && (header.flags & TexCache::HEADER_CANONICAL));
    CHECK(header.formatMinor == TexCache::FORMAT_MINOR && header.encoders == 1u << TexCache::ENCODER_MEDIUM);
    const char *paths[5] = {"models/gta3.img", "models/extra.img", "models/fonts.txd", "models/txd/empty.txd",
                            "models/txd/loadscs.txd"};
    unsigned converted = 0, unsupported = 0;
    uint32_t lastSector = 0;
    for (uint32_t i = 0; i < header.sectionCount; i++) {
        TexCache::PackSection section;
        CHECK(TexCache::ReadSection(cache.data() + header.sectionTableSector * 2048 + i * 128, &section) == TexCache::OK);
        CHECK(!strcmp(section.path, paths[i]));
        uint32_t previous = 0;
        for (uint32_t s = 0; s < section.slotCount; s++) {
            TexCache::PackSlot slot;
            CHECK(TexCache::ReadSlot(cache.data() + header.slotTableSector * 2048 + (section.firstSlot + s) * 64, &slot) ==
                  TexCache::OK);
            CHECK(slot.sourceSector >= previous);
            previous = slot.sourceSector;
            if (slot.state == TexCache::SLOT_UNSUPPORTED) {
                unsupported++;
                CHECK(slot.status == TexCache::ERR_DIMENSIONS || slot.status == TexCache::ERR_RANGE);
                continue;
            }
            CHECK(TexCache::SlotUsable(slot));
            CHECK(slot.nativeSector >= header.dataSector && slot.nativeSector >= lastSector);
            lastSector = slot.nativeSector + slot.nativeSectors;
            const uint8_t *native = cache.data() + (size_t)slot.nativeSector * 2048;
            CHECK(TexCache::Crc32(0, native, slot.nativeBytes) == slot.nativeCrc);
            CHECK(TexCache::Read32(native) == TexCache::RW_TEXDICTIONARY);
            CHECK(TexCache::Read16(native + 24) == slot.textureCount);
            converted++;
        }
    }
    CHECK(converted == 7 && unsupported == 2);
    CHECK(cache.size() == (size_t)lastSector * 2048);
}

void TestConverter()
{
    TexCacheHost::Summary summary;
    std::map<std::string, Bytes> before, after;
    Snapshot(game, "", &before);

    std::string one = work + "/out-one", many = work + "/out-many";
    CHECK(Run(one, 1, false, &summary));
    CHECK(summary.dictionaries == 9 && summary.converted == 9 && summary.unsupported == 2 && !summary.upToDate);
    CHECK(Run(many, 7, false, &summary));
    Bytes first = ReadFile(Cache(one)), second = ReadFile(Cache(many));
    CHECK(!first.empty() && first == second);
    TestStructure(first);

    // A current cache is left alone
    struct stat statBefore, statAfter;
    stat(Cache(many).c_str(), &statBefore);
    CHECK(Run(many, 3, false, &summary));
    stat(Cache(many).c_str(), &statAfter);
    CHECK(summary.upToDate && summary.reused == 9 && summary.converted == 0);
    CHECK(statBefore.st_ino == statAfter.st_ino && ReadFile(Cache(many)) == first);

    // Stale source: same size, new bytes
    Bytes image = ReadFile(game + "/models/gta3.img");
    Bytes original = image;
    size_t pixel = 3 * 2048 + 24 + 12 + 12 + 12 + 88 + 4 + 40;
    image[pixel] ^= 0xff;
    CHECK(WriteFile(game + "/models/gta3.img", image));
    CHECK(Run(many, 4, false, &summary));
    CHECK(!summary.upToDate && summary.converted == 1 && summary.reused == 8);
    std::string fresh = work + "/out-fresh";
    CHECK(Run(fresh, 2, true, &summary));
    CHECK(summary.converted == 9);
    Bytes changed = ReadFile(Cache(many));
    CHECK(changed == ReadFile(Cache(fresh)) && changed != first);
    CHECK(WriteFile(game + "/models/gta3.img", original));
    CHECK(Run(many, 4, false, &summary));
    CHECK(summary.converted == 1 && ReadFile(Cache(many)) == first);

    // Wrong conversion version: everything converts again
    TexCache::PackHeader header;
    CHECK(TexCache::ReadHeader(first.data(), first.size(), &header) == TexCache::OK);
    header.conversionPatch++;
    Bytes headerBytes(TexCache::HEADER_BYTES);
    TexCache::WriteHeader(header, headerBytes.data());
    Rewrite(Cache(many), 0, headerBytes);
    CHECK(Run(many, 4, false, &summary));
    CHECK(summary.converted == 9 && summary.reused == 0 && ReadFile(Cache(many)) == first);

    // Wrong format version
    header.conversionPatch--;
    header.formatMajor++;
    TexCache::WriteHeader(header, headerBytes.data());
    Rewrite(Cache(many), 0, headerBytes);
    CHECK(Run(many, 4, false, &summary));
    CHECK(summary.converted == 9 && ReadFile(Cache(many)) == first);

    // Torn slot: that entry alone converts again
    Rewrite(Cache(many), (size_t)header.slotTableSector * 2048 + 2 * 64 + 40, Bytes(8, 0xee));
    CHECK(Run(many, 4, false, &summary));
    CHECK(summary.converted == 1 && summary.reused == 8 && ReadFile(Cache(many)) == first);

    // Damaged native bytes fail their checksum
    TexCache::PackSlot slot;
    CHECK(TexCache::ReadSlot(first.data() + header.slotTableSector * 2048 + 64, &slot) == TexCache::OK);
    Rewrite(Cache(many), (size_t)slot.nativeSector * 2048 + 200, Bytes(4, 0x11));
    CHECK(Run(many, 4, false, &summary));
    CHECK(summary.converted == 1 && ReadFile(Cache(many)) == first);

    // Truncated cache file
    Bytes truncated = first;
    truncated.resize(3000);
    WriteFile(Cache(many), truncated);
    CHECK(Run(many, 4, false, &summary));
    CHECK(summary.converted == 9 && ReadFile(Cache(many)) == first);

    // Garbage in place of a cache
    WriteFile(Cache(many), Bytes(5000, 0x42));
    CHECK(Run(many, 4, false, &summary));
    CHECK(summary.converted == 9 && ReadFile(Cache(many)) == first);

    // One source alone
    std::string only = work + "/out-only";
    CHECK(Run(only, 2, false, &summary, std::vector<std::string>(1, "MODELS\\FONTS.TXD")));
    CHECK(summary.dictionaries == 1 && summary.sections.size() == 1 && summary.sections[0].path == "models/fonts.txd");

    // Output inside the game directory is refused
    CHECK(!Run(game + "/models/cache", 2, false, &summary));
    CHECK(!Run(game, 2, false, &summary));
    CHECK(!Run(work + "/game/../game/x", 2, false, &summary));

    Snapshot(game, "", &after);
    CHECK(before == after);

    // Dump decodes native and source levels
    std::string png = work + "/png";
    CHECK(TexCacheHost::Dump(game, one, "models/gta3.img", "ONE.TXD", png) == 0);
    struct stat info;
    CHECK(stat((png + "/ONE-beta-native-L0.png").c_str(), &info) == 0);
    CHECK(stat((png + "/ONE-alpha-source-L0.png").c_str(), &info) == 0);
}

// Console cache generator results driven with the same steps as hardware
struct Generated {
    int open = -1;
    int target = -1;
    uint32_t pending = 0;
    uint32_t committed = 0;
    int finish = -1;
};

// stopAfter: commits before an abrupt stop
Generated Generate(const std::string &output, uint32_t stopAfter = 0xffffffffu, int encoder = TexCache::ENCODER_LOW,
                   const char *only = NULL)
{
    Generated result;
    mkdir(output.c_str(), 0755);
    std::string cache = Cache(output), temporary = cache + ".tmp";
    TexCache::CacheGenerator generator(encoder, TexCache::GENERATOR_CONSOLE);
    if (only)
        CHECK(generator.Only(only));
    CHECK(generator.Plan(game.c_str()));
    result.open = generator.Open(cache.c_str(), temporary.c_str());
    result.target = generator.Target();
    result.pending = generator.PendingCount();
    if (result.open != TexCache::OK)
        return result;
    TexCache::GenerateWork work;
    uint32_t index;
    while (result.committed < stopAfter && generator.Next(&index)) {
        work.index = index;
        CHECK(generator.Read(&work) == TexCache::OK);
        generator.Convert(&work);
        CHECK(generator.Commit(&work) == TexCache::OK);
        result.committed++;
    }
    if (result.committed < stopAfter)
        result.finish = generator.Finish();
    return result;
}

struct Entry2 {
    TexCache::PackSlot slot;
    Bytes native;
};

// Sections and entries, independent of file order
bool Logical(const Bytes &cache, std::vector<TexCache::PackSection> *sections, std::vector<Entry2> *entries)
{
    TexCache::PackHeader header;
    if (TexCache::ReadHeader(cache.data(), cache.size(), &header) != TexCache::OK)
        return false;
    for (uint32_t i = 0; i < header.sectionCount; i++) {
        TexCache::PackSection section;
        if (TexCache::ReadSection(cache.data() + header.sectionTableSector * 2048 + i * 128, &section) != TexCache::OK)
            return false;
        sections->push_back(section);
    }
    for (uint32_t i = 0; i < header.slotCount; i++) {
        Entry2 entry;
        if (TexCache::ReadSlot(cache.data() + header.slotTableSector * 2048 + i * 64, &entry.slot) != TexCache::OK)
            return false;
        if (entry.slot.state == TexCache::SLOT_CONVERTED) {
            if (!TexCache::SlotUsable(entry.slot) ||
                (size_t)entry.slot.nativeSector * 2048 + entry.slot.nativeBytes > cache.size())
                return false;
            const uint8_t *native = cache.data() + (size_t)entry.slot.nativeSector * 2048;
            entry.native.assign(native, native + entry.slot.nativeBytes);
            if (TexCache::Crc32(0, native, entry.slot.nativeBytes) != entry.slot.nativeCrc)
                return false;
        }
        entry.slot.nativeSector = 0;
        entries->push_back(entry);
    }
    return true;
}

bool SameSection(const TexCache::PackSection &a, const TexCache::PackSection &b)
{
    return !strcmp(a.path, b.path) && a.kind == b.kind && a.firstSlot == b.firstSlot && a.slotCount == b.slotCount &&
           a.sourceEntries == b.sourceEntries && a.sourceBytes == b.sourceBytes &&
           a.sourceDirectoryHash == b.sourceDirectoryHash;
}

bool SameSlot(const TexCache::PackSlot &a, const TexCache::PackSlot &b)
{
    return !memcmp(a.name, b.name, sizeof(a.name)) && a.sourceSector == b.sourceSector &&
           a.sourceSectors == b.sourceSectors && a.sourceHash == b.sourceHash && a.nativeSectors == b.nativeSectors &&
           a.nativeBytes == b.nativeBytes && a.nativeCrc == b.nativeCrc && a.textureCount == b.textureCount &&
           a.state == b.state && a.status == b.status;
}

// Same sections and entries as the host converter
bool SameContent(const Bytes &generated, const Bytes &host)
{
    std::vector<TexCache::PackSection> a, b;
    std::vector<Entry2> x, y;
    if (!Logical(generated, &a, &x) || !Logical(host, &b, &y) || a.size() != b.size() || x.size() != y.size())
        return false;
    for (size_t i = 0; i < a.size(); i++)
        if (!SameSection(a[i], b[i]))
            return false;
    for (size_t i = 0; i < x.size(); i++)
        if (!SameSlot(x[i].slot, y[i].slot) || x[i].native != y[i].native)
            return false;
    return true;
}

void TestGenerator()
{
    std::map<std::string, Bytes> before, after;
    Snapshot(game, "", &before);
    TexCacheHost::Summary summary;
    std::string hostLow = work + "/host-low", hostMedium = work + "/host-medium";
    CHECK(Run(hostLow, 2, false, &summary, std::vector<std::string>(), TexCache::ENCODER_LOW));
    CHECK(summary.encoder == TexCache::ENCODER_LOW && summary.converted == 9);
    CHECK(Run(hostMedium, 2, false, &summary));
    Bytes low = ReadFile(Cache(hostLow)), medium = ReadFile(Cache(hostMedium));
    CHECK(low != medium);

    // The host's low entries are not reused for medium
    std::string switched = work + "/host-switch";
    CHECK(Run(switched, 2, false, &summary, std::vector<std::string>(), TexCache::ENCODER_LOW));
    CHECK(Run(switched, 2, false, &summary));
    // Unsupported entries do not depend on it
    CHECK(summary.converted == 7 && summary.reused == 2 && ReadFile(Cache(switched)) == medium);

    // No cache: a new file, the host's low entries
    std::string fresh = work + "/gen-fresh";
    Generated result = Generate(fresh);
    CHECK(result.open == TexCache::OK && result.target == TexCache::TARGET_NEW && result.pending == 9);
    CHECK(result.committed == 9 && result.finish == TexCache::OK);
    Bytes generated = ReadFile(Cache(fresh));
    struct stat info;
    CHECK(stat((Cache(fresh) + ".tmp").c_str(), &info) != 0);
    CHECK(SameContent(generated, low));
    TexCache::PackHeader header;
    CHECK(TexCache::ReadHeader(generated.data(), generated.size(), &header) == TexCache::OK);
    CHECK(header.generator == TexCache::GENERATOR_CONSOLE && !(header.flags & TexCache::HEADER_CANONICAL));
    CHECK(header.encoders == 1u << TexCache::ENCODER_LOW);
    CHECK(header.formatMinor == TexCache::FORMAT_MINOR);

    // Each entry equals a fresh conversion at its setting
    CHECK(TexCacheHost::Verify(game, Cache(fresh), 2, quiet) == 0);
    CHECK(TexCacheHost::Verify(game, Cache(hostMedium), 2, quiet) == 0);
    Bytes damaged = generated;
    TexCache::PackSlot first;
    CHECK(TexCache::ReadSlot(damaged.data() + header.slotTableSector * 2048, &first) == TexCache::OK);
    damaged[(size_t)first.nativeSector * 2048 + 300] ^= 1;
    std::string damagedPath = work + "/damaged.cache";
    CHECK(WriteFile(damagedPath, damaged));
    CHECK(TexCacheHost::Verify(game, damagedPath, 2, quiet) == 1);

    // Console generator with medium encoder matches host medium cache byte-for-byte
    std::string genMedium = work + "/gen-medium";
    result = Generate(genMedium, 0xffffffffu, TexCache::ENCODER_MEDIUM);
    CHECK(result.open == TexCache::OK && result.target == TexCache::TARGET_NEW && result.pending == 9);
    CHECK(result.committed == 9 && result.finish == TexCache::OK);
    Bytes mediumGen = ReadFile(Cache(genMedium));
    CHECK(SameContent(mediumGen, medium));
    CHECK(TexCache::ReadHeader(mediumGen.data(), mediumGen.size(), &header) == TexCache::OK);
    CHECK(header.generator == TexCache::GENERATOR_CONSOLE && !(header.flags & TexCache::HEADER_CANONICAL));
    CHECK(header.encoders == (1u << TexCache::ENCODER_MEDIUM));
    {
        std::vector<TexCache::PackSection> medSections;
        std::vector<Entry2> medEntries;
        CHECK(Logical(mediumGen, &medSections, &medEntries));
        CHECK(medEntries.size() == 9);
        unsigned medConverted = 0;
        for (size_t i = 0; i < medEntries.size(); i++)
            if (medEntries[i].slot.state == TexCache::SLOT_CONVERTED) {
                CHECK(medEntries[i].slot.status == TexCache::ENCODER_MEDIUM);
                medConverted++;
            }
        CHECK(medConverted == 7);
    }
    CHECK(TexCacheHost::Verify(game, Cache(genMedium), 2, quiet) == 0);

    // Fast-worst setting, and one source only
    std::string hostFast = work + "/host-fast", genFast = work + "/gen-fast";
    CHECK(Run(hostFast, 2, false, &summary, std::vector<std::string>(1, "MODELS\\GTA3.IMG"),
              TexCache::ENCODER_FAST_WORST));
    result = Generate(genFast, 0xffffffffu, TexCache::ENCODER_FAST_WORST, "MODELS\\GTA3.IMG");
    CHECK(result.target == TexCache::TARGET_NEW && result.finish == TexCache::OK);
    Bytes fast = ReadFile(Cache(genFast));
    CHECK(SameContent(fast, ReadFile(Cache(hostFast))) && fast != generated);
    CHECK(TexCacheHost::Verify(game, Cache(genFast), 2, quiet) == 0);

    // Second launch: nothing to do, nothing written
    result = Generate(fresh);
    CHECK(result.open == TexCache::OK && result.target == TexCache::TARGET_COMPLETE && result.pending == 0);
    CHECK(ReadFile(Cache(fresh)) == generated);

    // Interrupted after 4 entries, a torn slot and garbage
    std::string stopped = work + "/gen-stopped";
    result = Generate(stopped, 4);
    CHECK(result.committed == 4 && stat(Cache(stopped).c_str(), &info) != 0);
    std::string temporary = Cache(stopped) + ".tmp";
    Bytes partial = ReadFile(temporary);
    CHECK(TexCache::ReadHeader(partial.data(), partial.size(), &header) == TexCache::OK);
    unsigned committed = 0;
    for (uint32_t i = 0; i < header.slotCount; i++) {
        TexCache::PackSlot slot;
        bool valid = TexCache::ReadSlot(partial.data() + header.slotTableSector * 2048 + i * 64, &slot) == TexCache::OK;
        committed += valid && slot.state != TexCache::SLOT_EMPTY;
    }
    CHECK(committed == 4);
    partial.insert(partial.end(), 3000, 0x5a);
    // The fifth slot torn mid-write
    memset(partial.data() + header.slotTableSector * 2048 + 4 * 64 + 20, 0x77, 10);
    CHECK(WriteFile(temporary, partial));
    result = Generate(stopped);
    CHECK(result.target == TexCache::TARGET_NEW && result.pending == 5 && result.committed == 5);
    CHECK(result.finish == TexCache::OK && SameContent(ReadFile(Cache(stopped)), low));

    // Unpacked beside a stopped run: the complete file wins
    std::string unpacked = work + "/gen-unpacked";
    result = Generate(unpacked, 3);
    CHECK(result.committed == 3 && stat((Cache(unpacked) + ".tmp").c_str(), &info) == 0);
    Bytes archive(5000, 0x37);
    CHECK(WriteFile(Cache(unpacked), medium) && WriteFile(unpacked + "/textures.7z", archive));
    result = Generate(unpacked);
    CHECK(result.target == TexCache::TARGET_COMPLETE && result.pending == 0 && result.finish == TexCache::OK);
    CHECK(stat((Cache(unpacked) + ".tmp").c_str(), &info) != 0 && ReadFile(Cache(unpacked)) == medium);
    CHECK(ReadFile(unpacked + "/textures.7z") == archive);

    // Files of another maker are never written or removed
    std::string truncated = work + "/gen-truncated";
    mkdir(truncated.c_str(), 0755);
    Bytes part(medium.begin(), medium.begin() + 4096);
    CHECK(WriteFile(Cache(truncated), part));
    result = Generate(truncated);
    CHECK(result.target == TexCache::TARGET_FOREIGN && result.pending == 0 && result.finish == TexCache::OK);
    CHECK(ReadFile(Cache(truncated)) == part && stat((Cache(truncated) + ".tmp").c_str(), &info) != 0);
    std::string foreignTemporary = work + "/gen-foreign-tmp";
    mkdir(foreignTemporary.c_str(), 0755);
    CHECK(WriteFile(Cache(foreignTemporary) + ".tmp", medium));
    result = Generate(foreignTemporary);
    CHECK(result.target == TexCache::TARGET_FOREIGN && result.finish == TexCache::OK);
    CHECK(ReadFile(Cache(foreignTemporary) + ".tmp") == medium && stat(Cache(foreignTemporary).c_str(), &info) != 0);
    // A complete cache leaves another maker's temporary file
    CHECK(WriteFile(Cache(foreignTemporary), generated));
    result = Generate(foreignTemporary);
    CHECK(result.target == TexCache::TARGET_COMPLETE && ReadFile(Cache(foreignTemporary) + ".tmp") == medium);

    // Verify host-generated caches stay untouched while console caches fill in place
    // A host medium cache stays, and stays as is when stale
    std::string mixed = work + "/gen-mixed", own = work + "/gen-own";
    mkdir(mixed.c_str(), 0755);
    mkdir(own.c_str(), 0755);
    CHECK(WriteFile(Cache(mixed), medium) && WriteFile(Cache(own), generated));
    result = Generate(mixed);
    CHECK(result.target == TexCache::TARGET_COMPLETE && ReadFile(Cache(mixed)) == medium);
    Bytes fonts = ReadFile(game + "/models/fonts.txd");
    CHECK(WriteFile(game + "/models/fonts.txd", Txd({Texture("font", 64, 32, 9, true)})));
    result = Generate(mixed);
    CHECK(result.target == TexCache::TARGET_FOREIGN && result.pending == 0 && result.finish == TexCache::OK);
    CHECK(ReadFile(Cache(mixed)) == medium && stat((Cache(mixed) + ".tmp").c_str(), &info) != 0);
    // A console-made file: the stale entry filled in place
    result = Generate(own, 0xffffffffu, TexCache::ENCODER_FAST_WORST);
    CHECK(result.target == TexCache::TARGET_IN_PLACE && result.pending == 1 && result.finish == TexCache::OK);
    Bytes filled = ReadFile(Cache(own));
    std::vector<TexCache::PackSection> sections, oldSections;
    std::vector<Entry2> entries, oldEntries;
    CHECK(Logical(filled, &sections, &entries) && Logical(generated, &oldSections, &oldEntries));
    CHECK(entries.size() == 9 && oldEntries.size() == 9);
    unsigned same = 0, fastEntries = 0;
    for (size_t i = 0; i < entries.size() && i < oldEntries.size(); i++) {
        same += SameSlot(entries[i].slot, oldEntries[i].slot) && entries[i].native == oldEntries[i].native;
        fastEntries += entries[i].slot.state == TexCache::SLOT_CONVERTED &&
                       entries[i].slot.status == TexCache::ENCODER_FAST_WORST;
    }
    CHECK(same == 8 && fastEntries == 1);
    CHECK(TexCache::ReadHeader(filled.data(), filled.size(), &header) == TexCache::OK);
    CHECK(header.generator == TexCache::GENERATOR_CONSOLE && !(header.flags & TexCache::HEADER_CANONICAL));
    // Low entries kept, a fast one added
    CHECK(header.encoders == ((1u << TexCache::ENCODER_LOW) | (1u << TexCache::ENCODER_FAST_WORST)));
    CHECK(sections.size() == 5 && sections[2].sourceBytes == ReadFile(game + "/models/fonts.txd").size());
    result = Generate(own);
    CHECK(result.target == TexCache::TARGET_COMPLETE);

    // A new source: other entries copied, not converted
    CHECK(WriteFile(game + "/models/fonts.txd", fonts));
    CHECK(WriteFile(game + "/models/added.txd", Txd({Texture("added", 16, 16, 11, false)})));
    std::string grown = work + "/gen-grown";
    mkdir(grown.c_str(), 0755);
    CHECK(WriteFile(Cache(grown), generated));
    result = Generate(grown);
    CHECK(result.target == TexCache::TARGET_NEW && result.pending == 10 && result.finish == TexCache::OK);
    sections.clear();
    entries.clear();
    CHECK(Logical(ReadFile(Cache(grown)), &sections, &entries));
    CHECK(sections.size() == 6 && entries.size() == 10 && !strcmp(sections[2].path, "models/added.txd"));
    unsigned copied = 0;
    for (size_t i = 0; i < entries.size(); i++)
        for (size_t j = 0; j < oldEntries.size(); j++)
            copied += SameSlot(entries[i].slot, oldEntries[j].slot) && entries[i].native == oldEntries[j].native;
    CHECK(copied == 9 && entries[sections[2].firstSlot].slot.status == TexCache::ENCODER_LOW);
    // The host's file with other sources stays as is
    result = Generate(mixed);
    CHECK(result.target == TexCache::TARGET_FOREIGN && ReadFile(Cache(mixed)) == medium);
    unlink((game + "/models/added.txd").c_str());

    // Another conversion version: a new file, no copies
    std::string version = work + "/gen-version";
    mkdir(version.c_str(), 0755);
    Bytes bumped = generated;
    CHECK(TexCache::ReadHeader(bumped.data(), bumped.size(), &header) == TexCache::OK);
    header.conversionMinor++;
    TexCache::WriteHeader(header, bumped.data());
    CHECK(WriteFile(Cache(version), bumped));
    result = Generate(version);
    CHECK(result.target == TexCache::TARGET_NEW && result.finish == TexCache::OK);
    CHECK(SameContent(ReadFile(Cache(version)), low));
    // The host's file of another version stays as is
    std::string hostVersion = work + "/gen-host-version";
    mkdir(hostVersion.c_str(), 0755);
    bumped = medium;
    CHECK(TexCache::ReadHeader(bumped.data(), bumped.size(), &header) == TexCache::OK);
    header.conversionMinor++;
    TexCache::WriteHeader(header, bumped.data());
    CHECK(WriteFile(Cache(hostVersion), bumped));
    result = Generate(hostVersion);
    CHECK(result.target == TexCache::TARGET_FOREIGN && ReadFile(Cache(hostVersion)) == bumped);

    Snapshot(game, "", &after);
    CHECK(before == after);
}

// Count directory listings and report sizes matching console listing callbacks
int listings = 0;

bool HostList(const char *path, TexCache::ListAdd add, void *context)
{
    DIR *directory = opendir(path);
    if (!directory)
        return false;
    listings++;
    bool ok = true;
    while (ok) {
        struct dirent *entry = readdir(directory);
        if (!entry)
            break;
        struct stat info;
        std::string full = std::string(path) + "/" + entry->d_name;
        ok = stat(full.c_str(), &info) == 0 &&
             add(context, entry->d_name, S_ISDIR(info.st_mode), (uint64_t)info.st_size);
    }
    closedir(directory);
    return ok;
}

// A listing that fails after one entry
bool FailingList(const char *path, TexCache::ListAdd add, void *context)
{
    (void)path;
    add(context, "ghost.txd", false, 1);
    return false;
}

bool SamePlan(const TexCache::CacheGenerator &a, const TexCache::CacheGenerator &b)
{
    if (a.SourceCount() != b.SourceCount() || a.ItemCount() != b.ItemCount())
        return false;
    for (uint32_t i = 0; i < a.SourceCount(); i++) {
        const TexCache::GenerateSource &x = a.Source(i), &y = b.Source(i);
        if (strcmp(x.path, y.path) || strcmp(x.fullPath, y.fullPath) || x.kind != y.kind || x.bytes != y.bytes ||
            x.entries != y.entries || x.directoryHash != y.directoryHash || x.firstItem != y.firstItem ||
            x.itemCount != y.itemCount)
            return false;
    }
    for (uint32_t i = 0; i < a.ItemCount(); i++) {
        const TexCache::GenerateItem &x = a.Item(i), &y = b.Item(i);
        if (memcmp(x.slot.name, y.slot.name, sizeof(x.slot.name)) || x.slot.sourceSector != y.slot.sourceSector ||
            x.slot.sourceSectors != y.slot.sourceSectors || x.source != y.source)
            return false;
    }
    return true;
}

// The same sources and decision with a lister
void TestPlanLister()
{
    std::string cache = Cache(work + "/host-medium");
    TexCache::CacheGenerator plain(TexCache::ENCODER_MEDIUM, TexCache::GENERATOR_CONSOLE);
    CHECK(plain.Plan(game.c_str()));
    CHECK(plain.Open(cache.c_str(), (cache + ".tmp").c_str(), true) == TexCache::OK);
    // gta3.img, EXTRA.IMG, fonts, LOADSCS, empty
    CHECK(plain.Target() == TexCache::TARGET_COMPLETE && plain.SourceCount() == 5);
    TexCache::ListDirectory listers[] = {HostList, FailingList};
    for (size_t i = 0; i < sizeof(listers) / sizeof(listers[0]); i++) {
        TexCache::CacheGenerator listed(TexCache::ENCODER_MEDIUM, TexCache::GENERATOR_CONSOLE);
        listed.SetLister(listers[i]);
        CHECK(listed.Plan(game.c_str()));
        CHECK(SamePlan(plain, listed));
        CHECK(listed.Open(cache.c_str(), (cache + ".tmp").c_str(), true) == TexCache::OK);
        CHECK(listed.Target() == plain.Target() && listed.PendingCount() == plain.PendingCount());
    }
    CHECK(listings == 2);
}

void TestMissingGame()
{
    TexCacheHost::Options options;
    options.gameDirectory = work + "/no-such-game";
    options.outputDirectory = work + "/out-missing";
    options.log = quiet;
    TexCacheHost::Summary summary;
    CHECK(TexCacheHost::Convert(options, &summary) != 0);
    struct stat info;
    CHECK(stat(options.outputDirectory.c_str(), &info) != 0);
}

bool ContainsInvalidFloatText(const std::string &text)
{
    std::string lower = text;
    for (char &c : lower)
        c = (char)std::tolower((unsigned char)c);
    return lower.find("nan") != std::string::npos || lower.find("inf") != std::string::npos;
}

void TestCleanUserPathAndJobsParsing()
{
    // Surrounding quotes, outer whitespace, PowerShell call prefix, POSIX escapes, and trailing slashes
    CHECK(TexCacheUi::CleanUserPath("") == "");
    CHECK(TexCacheUi::CleanUserPath("   \t\r\n ") == "");
    CHECK(TexCacheUi::CleanUserPath("\"\"") == "");
    CHECK(TexCacheUi::CleanUserPath("''") == "");
    CHECK(TexCacheUi::CleanUserPath("  \"/Users/test/GTA San Andreas/\"  ") == "/Users/test/GTA San Andreas");
    CHECK(TexCacheUi::CleanUserPath("'/Users/test/GTA San Andreas/'") == "/Users/test/GTA San Andreas");
    CHECK(TexCacheUi::CleanUserPath("& 'C:\\Games\\GTA San Andreas\\'") == "C:\\Games\\GTA San Andreas");
    CHECK(TexCacheUi::CleanUserPath("& \"/opt/gta sa/\"") == "/opt/gta sa");
    CHECK(TexCacheUi::CleanUserPath("  &\t/tmp/gtasa/  ") == "/tmp/gtasa");
    CHECK(TexCacheUi::CleanUserPath("  &   C:\\Games\\GTA\\  ") == "C:\\Games\\GTA");
    CHECK(TexCacheUi::CleanUserPath("/Users/test/GTA\\ San\\ Andreas/") == "/Users/test/GTA San Andreas");
    CHECK(TexCacheUi::CleanUserPath("/Users/test/Grand\\ Theft\\ Auto\\ \\(PC\\)///") ==
          "/Users/test/Grand Theft Auto (PC)");
    CHECK(TexCacheUi::CleanUserPath("C:\\Games\\GTA San Andreas\\") == "C:\\Games\\GTA San Andreas");
    CHECK(TexCacheUi::CleanUserPath("/") == "/");
    CHECK(TexCacheUi::CleanUserPath("///") == "/");
    CHECK(TexCacheUi::CleanUserPath("C:\\") == "C:\\");
    CHECK(TexCacheUi::CleanUserPath("C:\\\\\\") == "C:\\");
    CHECK(TexCacheUi::CleanUserPath("/a/b/c///") == "/a/b/c");

    // Reject malformed or out-of-range job counts outside 1 to 256
    unsigned jobs = 0;
    std::string error;
    CHECK(TexCacheUi::ParseJobsArgument("1", &jobs, &error) && jobs == 1);
    CHECK(TexCacheUi::ParseJobsArgument("8", &jobs, &error) && jobs == 8);
    CHECK(TexCacheUi::ParseJobsArgument("256", &jobs, &error) && jobs == 256);

    const char *invalidJobs[] = {"", "0", "-1", "4abc", "257", "999999999999", "999999999999999999999999999999",
                                 " 4", "+4"};
    for (size_t i = 0; i < sizeof(invalidJobs) / sizeof(invalidJobs[0]); i++) {
        jobs = 99;
        error.clear();
        CHECK(!TexCacheUi::ParseJobsArgument(invalidJobs[i], &jobs, &error));
        CHECK(jobs == 99 && !error.empty());
    }
    jobs = 99;
    error.clear();
    CHECK(!TexCacheUi::ParseJobsArgument(nullptr, &jobs, &error) && jobs == 99 && !error.empty());

    // Output directory normalization strips trailing textures.cache unless it names an existing directory
    bool stripped = false;
    std::string nonExisting = work + "/norm-out";
    CHECK(TexCacheHost::NormalizeOutputDirectory(nonExisting + "/textures.cache", &stripped) == nonExisting &&
          stripped);
    CHECK(TexCacheHost::NormalizeOutputDirectory(nonExisting + "/TEXTURES.CACHE", &stripped) == nonExisting &&
          stripped);
    CHECK(TexCacheHost::NormalizeOutputDirectory(nonExisting + "///Textures.Cache", &stripped) == nonExisting &&
          stripped);
    CHECK(TexCacheHost::NormalizeOutputDirectory("textures.cache", &stripped) == "." && stripped);
    CHECK(TexCacheHost::NormalizeOutputDirectory("/TEXTURES.CACHE", &stripped) == "/" && stripped);
    CHECK(TexCacheHost::NormalizeOutputDirectory(nonExisting + "/other.cache", &stripped) ==
              nonExisting + "/other.cache" &&
          !stripped);
    CHECK(TexCacheHost::NormalizeOutputDirectory(nonExisting, &stripped) == nonExisting && !stripped);
    CHECK(TexCacheHost::NormalizeOutputDirectory("", &stripped) == "" && !stripped);

    std::string existingRoot = work + "/norm-existing";
    std::string dirNamedCache = existingRoot + "/textures.cache";
    mkdir(existingRoot.c_str(), 0755);
    mkdir(dirNamedCache.c_str(), 0755);
    CHECK(TexCacheHost::NormalizeOutputDirectory(existingRoot, &stripped) == existingRoot && !stripped);
    CHECK(TexCacheHost::NormalizeOutputDirectory(dirNamedCache, &stripped) == dirNamedCache && !stripped);
    Remove(existingRoot);
}

void TestSteamVdfAndFormatting()
{
    const std::string vdf =
        "\xef\xbb\xbf"
        "// Steam library folders\n"
        "\"libraryfolders\"\n"
        "{\n"
        "    \"0\"\n"
        "    {\n"
        "        \"path\"\t\"C:\\\\Program Files (x86)\\\\Steam\"\n"
        "        \"label\"\t\"\"\n"
        "    }\n"
        "    \"1\"\n"
        "    {\n"
        "        \"path\"\t\"D:\\\\SteamLibrary\\\\\"\n"
        "    }\n"
        "    \"2\"\n"
        "    {\n"
        "        \"path\"\t\"d:\\\\steamlibrary\"\n"
        "    }\n"
        "    \"3\"\n"
        "    {\n"
        "        \"path\"\t\"/mnt/games/SteamLibrary/\"\n"
        "    }\n"
        "    \"4\"\n"
        "    {\n"
        "        \"path\"\t\"/mnt/games/SteamLibrary\"\n"
        "    }\n"
        "    \"5\"\t\"E:\\\\LegacySteam\\\\\"\n"
        "}\n";
    std::vector<std::string> libs = TexCacheUi::ParseSteamLibraryFoldersVdf(vdf);
    CHECK(libs.size() == 4);
    if (libs.size() == 4) {
        CHECK(libs[0] == "C:\\Program Files (x86)\\Steam");
        CHECK(libs[1] == "D:\\SteamLibrary");
        CHECK(libs[2] == "/mnt/games/SteamLibrary");
        CHECK(libs[3] == "E:\\LegacySteam");
    }
    CHECK(TexCacheUi::ParseSteamLibraryFoldersVdf("// empty\n").empty());

    const double nanVal = std::numeric_limits<double>::quiet_NaN();
    const double infVal = std::numeric_limits<double>::infinity();
    CHECK(TexCacheUi::FormatDuration(0.0) == "00:00");
    CHECK(TexCacheUi::FormatDuration(-5.0) == "00:00");
    CHECK(TexCacheUi::FormatDuration(nanVal) == "00:00");
    CHECK(TexCacheUi::FormatDuration(infVal) == "00:00");
    CHECK(TexCacheUi::FormatDuration(5.2) == "00:05");
    CHECK(TexCacheUi::FormatDuration(65.0) == "01:05");
    CHECK(TexCacheUi::FormatDuration(3599.0) == "59:59");
    CHECK(TexCacheUi::FormatDuration(3600.0) == "1h 00m");
    CHECK(TexCacheUi::FormatDuration(7384.0) == "2h 03m");

    CHECK(TexCacheUi::FormatBytes(0) == "0 B");
    CHECK(TexCacheUi::FormatBytes(1023) == "1023 B");
    CHECK(TexCacheUi::FormatBytes(1024) == "1.0 KiB");
    CHECK(TexCacheUi::FormatBytes(1536) == "1.5 KiB");
    CHECK(TexCacheUi::FormatBytes(1024ULL * 1024ULL) == "1.0 MiB");
    CHECK(TexCacheUi::FormatBytes(1024ULL * 1024ULL * 1024ULL) == "1.00 GiB");
    CHECK(TexCacheUi::FormatBytes(1536ULL * 1024ULL * 1024ULL) == "1.50 GiB");

    TexCacheHost::Progress scan;
    scan.phase = TexCacheHost::ProgressPhase::Scanning;
    scan.completed = 40;
    scan.total = 100;
    scan.elapsedSeconds = 2.0;
    scan.currentLabel = "models/gta3.img";
    std::string scanLine = TexCacheUi::FormatProgressLine(scan, 100, false);
    CHECK(scanLine.find("Scanning sources 40/100") != std::string::npos);
    CHECK(scanLine.find("00:02") != std::string::npos);
    CHECK(!ContainsInvalidFloatText(scanLine));

    TexCacheHost::Progress conv;
    conv.phase = TexCacheHost::ProgressPhase::Converting;
    conv.completed = 50;
    conv.total = 100;
    conv.sourceBytes = 50ULL * 1024ULL * 1024ULL;
    conv.totalSourceBytes = 100ULL * 1024ULL * 1024ULL;
    conv.elapsedSeconds = 10.0;
    conv.currentLabel = "models/gta3.img:very_long_dictionary_name_for_truncation.txd";
    std::string convAscii = TexCacheUi::FormatProgressLine(conv, 120, false);
    std::string convUnicode = TexCacheUi::FormatProgressLine(conv, 120, true);
    CHECK(convAscii.find("Converting [") != std::string::npos);
    CHECK(convAscii.find("50%") != std::string::npos && convAscii.find("50/100") != std::string::npos);
    CHECK(convAscii.find("ETA 00:10") != std::string::npos);
    CHECK(!ContainsInvalidFloatText(convAscii));
    CHECK(convUnicode.find("\xe2\x94\x81") != std::string::npos && convUnicode.find("ETA 00:10") != std::string::npos);
    CHECK(!ContainsInvalidFloatText(convUnicode));

    TexCacheHost::Progress fin;
    fin.phase = TexCacheHost::ProgressPhase::Finalizing;
    fin.completed = 100;
    fin.total = 100;
    fin.cacheBytes = 128ULL * 1024ULL * 1024ULL;
    fin.elapsedSeconds = 12.0;
    std::string finLine = TexCacheUi::FormatProgressLine(fin, 100, false);
    CHECK(finLine.find("Finalizing textures.cache...") != std::string::npos);
    CHECK(finLine.find("128.0 MiB") != std::string::npos && finLine.find("00:12") != std::string::npos);
    CHECK(!ContainsInvalidFloatText(finLine));

    TexCacheHost::Progress ver;
    ver.phase = TexCacheHost::ProgressPhase::Verifying;
    ver.completed = 25;
    ver.total = 100;
    ver.elapsedSeconds = 5.0;
    ver.currentLabel = "models/fonts.txd";
    std::string verLine = TexCacheUi::FormatProgressLine(ver, 120, false);
    CHECK(verLine.find("Verifying [") != std::string::npos);
    CHECK(verLine.find("25%") != std::string::npos && verLine.find("ETA 00:15") != std::string::npos);
    CHECK(!ContainsInvalidFloatText(verLine));

    const TexCacheHost::Progress samples[] = {scan, conv, fin, ver};
    const unsigned widths[] = {24, 32, 40, 56, 76, 80, 100, 120};
    for (size_t i = 0; i < sizeof(samples) / sizeof(samples[0]); i++) {
        for (size_t w = 0; w < sizeof(widths) / sizeof(widths[0]); w++) {
            for (int u = 0; u < 2; u++) {
                std::string line = TexCacheUi::FormatProgressLine(samples[i], widths[w], u != 0);
                CHECK(TexCacheUi::DisplayColumns(line) <= widths[w]);
                CHECK(!ContainsInvalidFloatText(line));
            }
        }
        std::string defaultLine = TexCacheUi::FormatProgressLine(samples[i], 0, false);
        CHECK(TexCacheUi::DisplayColumns(defaultLine) <= 80);
    }

    // Degenerate progress counters and non-finite timings never emit NaN or Inf
    TexCacheHost::Progress edge = conv;
    edge.completed = 0;
    edge.sourceBytes = 0;
    std::string zeroLine = TexCacheUi::FormatProgressLine(edge, 120, false);
    CHECK(zeroLine.find("ETA") == std::string::npos && !ContainsInvalidFloatText(zeroLine));
    edge = conv;
    edge.elapsedSeconds = nanVal;
    CHECK(!ContainsInvalidFloatText(TexCacheUi::FormatProgressLine(edge, 120, false)));
    edge.elapsedSeconds = infVal;
    CHECK(!ContainsInvalidFloatText(TexCacheUi::FormatProgressLine(edge, 120, false)));
    edge = conv;
    edge.sourceBytes = 200;
    edge.totalSourceBytes = 100;
    std::string overflowBytesLine = TexCacheUi::FormatProgressLine(edge, 120, false);
    CHECK(overflowBytesLine.find("ETA 00:10") != std::string::npos && !ContainsInvalidFloatText(overflowBytesLine));
}

void TestGameDirectoryInspection()
{
    TexCacheHost::GameInspection missing = TexCacheHost::InspectGameDirectory(work + "/inspect-missing");
    CHECK(missing.status == TexCacheHost::GameStatus::Missing);
    CHECK(!missing.hasGta3Img && missing.sourceCount == 0);
    CHECK(TexCacheHost::InspectGameDirectory("").status == TexCacheHost::GameStatus::Missing);

    std::string plainFile = work + "/inspect-plain.txt";
    CHECK(WriteFile(plainFile, Bytes(4, 0x41)));
    TexCacheHost::GameInspection notDir = TexCacheHost::InspectGameDirectory(plainFile);
    CHECK(notDir.status == TexCacheHost::GameStatus::NotDirectory && notDir.suggestedPath.empty());

    std::string emptyDir = work + "/inspect-empty";
    mkdir(emptyDir.c_str(), 0755);
    TexCacheHost::GameInspection emptyInsp = TexCacheHost::InspectGameDirectory(emptyDir);
    CHECK(emptyInsp.status == TexCacheHost::GameStatus::NotGameFolder);
    CHECK(!emptyInsp.hasGta3Img && emptyInsp.sourceCount == 0 && emptyInsp.suggestedPath.empty());

    std::string emptyOut = work + "/out-inspect-empty";
    TexCacheHost::Options emptyOptions;
    emptyOptions.gameDirectory = emptyDir;
    emptyOptions.outputDirectory = emptyOut;
    emptyOptions.log = quiet;
    TexCacheHost::Summary emptySummary;
    CHECK(TexCacheHost::Convert(emptyOptions, &emptySummary) != 0);
    struct stat info;
    CHECK(stat(emptyOut.c_str(), &info) != 0);

    std::string wrapDir = work + "/inspect-wrap";
    std::string gameDir = wrapDir + "/gtasa";
    mkdir(wrapDir.c_str(), 0755);
    mkdir(gameDir.c_str(), 0755);
    mkdir((gameDir + "/models").c_str(), 0755);
    std::vector<Entry> single(1);
    single[0].name = "sample.txd";
    single[0].data = Txd({Texture("sample", 8, 8, 1, false)});
    CHECK(WriteFile(gameDir + "/models/gta3.img", Img(single)));
    CHECK(WriteFile(gameDir + "/gta_sa.exe", Bytes(2, 0x4d)));

    TexCacheHost::GameInspection validInsp = TexCacheHost::InspectGameDirectory(gameDir);
    CHECK(validInsp.status == TexCacheHost::GameStatus::UnverifiedOrModified);
    CHECK(validInsp.hasGta3Img && validInsp.sourceCount == 1 && !validInsp.normalizedPath.empty());

    TexCacheHost::GameInspection modelsInsp = TexCacheHost::InspectGameDirectory(gameDir + "/models");
    CHECK(modelsInsp.status == TexCacheHost::GameStatus::NotGameFolder);
    CHECK(modelsInsp.suggestedPath == validInsp.normalizedPath);

    TexCacheHost::GameInspection exeInsp = TexCacheHost::InspectGameDirectory(gameDir + "/gta_sa.exe");
    CHECK(exeInsp.status == TexCacheHost::GameStatus::NotDirectory);
    CHECK(exeInsp.suggestedPath == validInsp.normalizedPath);

    TexCacheHost::GameInspection imgInsp = TexCacheHost::InspectGameDirectory(gameDir + "/models/gta3.img");
    CHECK(imgInsp.status == TexCacheHost::GameStatus::NotDirectory);
    CHECK(imgInsp.suggestedPath == validInsp.normalizedPath);

    TexCacheHost::GameInspection wrapInsp = TexCacheHost::InspectGameDirectory(wrapDir);
    CHECK(wrapInsp.status == TexCacheHost::GameStatus::NotGameFolder);
    CHECK(wrapInsp.suggestedPath == validInsp.normalizedPath);

    Remove(plainFile);
    Remove(emptyDir);
    Remove(emptyOut);
    Remove(wrapDir);
}

struct ProgressRecord {
    std::mutex lock;
    bool sawScanning = false;
    bool sawConverting = false;
    bool sawFinalizing = false;
    bool sawVerifying = false;
    unsigned lastConvertCompleted = 0;
    unsigned lastConvertTotal = 0;
    unsigned lastFinalCompleted = 0;
    unsigned lastFinalTotal = 0;
    unsigned lastVerifyCompleted = 0;
    unsigned lastVerifyTotal = 0;
    bool countExceededTotal = false;

    void Record(const TexCacheHost::Progress &p)
    {
        std::lock_guard<std::mutex> guard(lock);
        if (p.total > 0 && p.completed > p.total)
            countExceededTotal = true;
        switch (p.phase) {
        case TexCacheHost::ProgressPhase::Scanning:
            sawScanning = true;
            break;
        case TexCacheHost::ProgressPhase::Converting:
            sawConverting = true;
            lastConvertCompleted = p.completed;
            lastConvertTotal = p.total;
            break;
        case TexCacheHost::ProgressPhase::Finalizing:
            sawFinalizing = true;
            lastFinalCompleted = p.completed;
            lastFinalTotal = p.total;
            break;
        case TexCacheHost::ProgressPhase::Verifying:
            sawVerifying = true;
            lastVerifyCompleted = p.completed;
            lastVerifyTotal = p.total;
            break;
        }
    }
};

void TestProgressReuseRaceAndCancel()
{
    std::string progGame = work + "/progress-game";
    std::string progOut = work + "/progress-out";
    mkdir(progGame.c_str(), 0755);
    mkdir((progGame + "/models").c_str(), 0755);

    auto writeFixture = [&](uint8_t evenDelta, uint8_t oddDelta) {
        std::vector<Entry> entries(16);
        for (unsigned i = 0; i < 16; i++) {
            char fileName[24];
            snprintf(fileName, sizeof(fileName), "d%02u.txd", i);
            char texName[24];
            snprintf(texName, sizeof(texName), "tex_%02u", i);
            uint8_t delta = (i % 2 == 0) ? evenDelta : oddDelta;
            uint8_t seed = (uint8_t)(i + 1 + delta);
            entries[i].name = fileName;
            entries[i].data = Txd({Texture(texName, 16, 16, seed, (i & 1u) != 0)});
        }
        CHECK(WriteFile(progGame + "/models/gta3.img", Img(entries)));
        for (unsigned i = 0; i < 4; i++) {
            char fileName[24];
            snprintf(fileName, sizeof(fileName), "l%u.txd", i);
            char texName[24];
            snprintf(texName, sizeof(texName), "loose_%u", i);
            uint8_t delta = (i % 2 == 0) ? evenDelta : oddDelta;
            uint8_t seed = (uint8_t)(40 + i + delta);
            CHECK(WriteFile(progGame + "/models/" + fileName, Txd({Texture(texName, 16, 16, seed, (i & 1u) != 0)})));
        }
    };

    writeFixture(0, 0);

    ProgressRecord firstRec;
    TexCacheHost::Options options;
    options.gameDirectory = progGame;
    options.outputDirectory = progOut;
    options.jobs = 4;
    options.encoder = TexCache::ENCODER_MEDIUM;
    options.log = quiet;
    options.onProgress = [&](const TexCacheHost::Progress &p) { firstRec.Record(p); };

    TexCacheHost::Summary summary;
    CHECK(TexCacheHost::Convert(options, &summary) == 0);
    CHECK(!summary.cancelled && !summary.upToDate);
    CHECK(summary.dictionaries == 20 && summary.converted == 20 && summary.reused == 0);
    CHECK(firstRec.sawScanning && firstRec.sawConverting && firstRec.sawFinalizing && !firstRec.countExceededTotal);
    CHECK(firstRec.lastConvertTotal == 20 && firstRec.lastConvertCompleted == firstRec.lastConvertTotal);
    CHECK(firstRec.lastFinalTotal == 20 && firstRec.lastFinalCompleted == firstRec.lastFinalTotal);

    // Interleave modified and reused entries across four workers to exercise Pass 2 reuse handling
    writeFixture(77, 0);
    ProgressRecord reuseRec;
    options.onProgress = [&](const TexCacheHost::Progress &p) { reuseRec.Record(p); };
    CHECK(TexCacheHost::Convert(options, &summary) == 0);
    CHECK(!summary.cancelled && !summary.upToDate);
    CHECK(summary.dictionaries == 20 && summary.reused == 10 && summary.converted == 10);
    CHECK(reuseRec.sawScanning && reuseRec.sawConverting && reuseRec.sawFinalizing && !reuseRec.countExceededTotal);
    CHECK(reuseRec.lastConvertTotal == 20 && reuseRec.lastConvertCompleted == reuseRec.lastConvertTotal);
    CHECK(reuseRec.lastFinalTotal == 20 && reuseRec.lastFinalCompleted == reuseRec.lastFinalTotal);

    ProgressRecord verifyRec;
    CHECK(TexCacheHost::Verify(progGame, Cache(progOut), 4, quiet,
                               [&](const TexCacheHost::Progress &p) { verifyRec.Record(p); }) == 0);
    CHECK(verifyRec.sawVerifying && !verifyRec.countExceededTotal);
    CHECK(verifyRec.lastVerifyTotal == 20 && verifyRec.lastVerifyCompleted == verifyRec.lastVerifyTotal);

    // Swap modified parity so leading entries reuse while trailing entries convert concurrently
    writeFixture(77, 55);
    ProgressRecord swapRec;
    options.onProgress = [&](const TexCacheHost::Progress &p) { swapRec.Record(p); };
    CHECK(TexCacheHost::Convert(options, &summary) == 0);
    CHECK(!summary.cancelled && !summary.upToDate);
    CHECK(summary.dictionaries == 20 && summary.reused == 10 && summary.converted == 10);
    CHECK(swapRec.sawScanning && swapRec.sawConverting && swapRec.sawFinalizing && !swapRec.countExceededTotal);
    CHECK(TexCacheHost::Verify(progGame, Cache(progOut), 4, quiet) == 0);

    // Pre-cancelled conversion exits with 130 without leaving a temporary cache
    struct stat info;
    std::string cancelPreOut = work + "/progress-cancel-pre";
    std::atomic<bool> cancelPre(true);
    TexCacheHost::Options cancelPreOpts;
    cancelPreOpts.gameDirectory = progGame;
    cancelPreOpts.outputDirectory = cancelPreOut;
    cancelPreOpts.jobs = 4;
    cancelPreOpts.log = quiet;
    cancelPreOpts.cancel = &cancelPre;
    TexCacheHost::Summary cancelPreSummary;
    CHECK(TexCacheHost::Convert(cancelPreOpts, &cancelPreSummary) == 130);
    CHECK(cancelPreSummary.cancelled);
    CHECK(stat((Cache(cancelPreOut) + ".tmp").c_str(), &info) != 0);
    CHECK(stat(Cache(cancelPreOut).c_str(), &info) != 0);

    // Cancelling once Converting begins must clean up the open temporary cache file
    std::string cancelMidOut = work + "/progress-cancel-mid";
    std::atomic<bool> cancelMid(false);
    bool triggeredCancel = false;
    TexCacheHost::Options cancelMidOpts;
    cancelMidOpts.gameDirectory = progGame;
    cancelMidOpts.outputDirectory = cancelMidOut;
    cancelMidOpts.jobs = 4;
    cancelMidOpts.log = quiet;
    cancelMidOpts.cancel = &cancelMid;
    cancelMidOpts.onProgress = [&](const TexCacheHost::Progress &p) {
        if (p.phase == TexCacheHost::ProgressPhase::Converting) {
            triggeredCancel = true;
            cancelMid.store(true, std::memory_order_relaxed);
        }
    };
    TexCacheHost::Summary cancelMidSummary;
    CHECK(TexCacheHost::Convert(cancelMidOpts, &cancelMidSummary) == 130);
    CHECK(triggeredCancel && cancelMidSummary.cancelled);
    CHECK(stat((Cache(cancelMidOut) + ".tmp").c_str(), &info) != 0);
    CHECK(stat(Cache(cancelMidOut).c_str(), &info) != 0);

    Remove(progGame);
    Remove(progOut);
    Remove(cancelPreOut);
    Remove(cancelMidOut);
}

void TestVerifyInvalidGameDir()
{
    std::string validCache = Cache(work + "/out-one");
    CHECK(TexCacheHost::Verify(game, validCache, 2, quiet) == 0);

    CHECK(TexCacheHost::Verify(work + "/verify-no-such-game", validCache, 2, quiet) != 0);

    std::string notDir = work + "/verify-not-a-dir";
    CHECK(WriteFile(notDir, Bytes(8, 0x33)));
    CHECK(TexCacheHost::Verify(notDir, validCache, 2, quiet) != 0);

    std::string emptyGame = work + "/verify-empty-game";
    mkdir(emptyGame.c_str(), 0755);
    CHECK(TexCacheHost::Verify(emptyGame, validCache, 2, quiet) != 0);

    std::string wrongGame = work + "/verify-wrong-game";
    mkdir(wrongGame.c_str(), 0755);
    mkdir((wrongGame + "/models").c_str(), 0755);
    CHECK(WriteFile(wrongGame + "/models/fonts.txd", Txd({Texture("font", 32, 32, 9, true)})));
    CHECK(TexCacheHost::Verify(wrongGame, validCache, 2, quiet) != 0);

    Remove(notDir);
    Remove(emptyGame);
    Remove(wrongGame);
}

void TestHostHardening()
{
    // Traversal IMG paths in data/gta.dat are ignored cleanly without escaping game directory.
    {
        std::string escapeRoot = work + "/escape-root";
        std::string escapeGame = escapeRoot + "/game";
        mkdir(escapeRoot.c_str(), 0755);
        mkdir(escapeGame.c_str(), 0755);
        mkdir((escapeGame + "/models").c_str(), 0755);
        mkdir((escapeGame + "/data").c_str(), 0755);

        std::vector<Entry> outside(1);
        outside[0].name = "secret.txd";
        outside[0].data = Txd({Texture("secret", 8, 8, 1, false)});
        CHECK(WriteFile(escapeRoot + "/outside.img", Img(outside)));

        std::vector<Entry> inside(1);
        inside[0].name = "ok.txd";
        inside[0].data = Txd({Texture("ok", 8, 8, 2, false)});
        CHECK(WriteFile(escapeGame + "/models/gta3.img", Img(inside)));

        const char dat[] = "IMG ../outside.img\r\nIMG /etc/passwd\r\nIMG C:\\escape.img\r\n";
        CHECK(WriteFile(escapeGame + "/data/gta.dat", Bytes(dat, dat + sizeof(dat) - 1)));

        TexCacheHost::Options opts;
        opts.gameDirectory = escapeGame;
        opts.outputDirectory = work + "/escape-out";
        opts.jobs = 1;
        opts.log = quiet;
        TexCacheHost::Summary sum;
        CHECK(TexCacheHost::Convert(opts, &sum) == 0);
        CHECK(sum.sections.size() == 1 && sum.sections[0].path == "models/gta3.img");

        Remove(escapeRoot);
        Remove(opts.outputDirectory);
    }

    // Symlink at textures.cache.tmp or textures.cache is refused without touching the symlink target.
    {
        std::string victim = work + "/host-victim.bin";
        Bytes victimData = {'S', 'A', 'F', 'E'};
        CHECK(WriteFile(victim, victimData));

        std::string symTmpOut = work + "/sym-tmp-out";
        mkdir(symTmpOut.c_str(), 0755);
        CHECK(symlink(victim.c_str(), (Cache(symTmpOut) + ".tmp").c_str()) == 0);
        TexCacheHost::Summary sum;
        CHECK(!Run(symTmpOut, 1, false, &sum));
        CHECK(ReadFile(victim) == victimData);

        std::string symCacheOut = work + "/sym-cache-out";
        mkdir(symCacheOut.c_str(), 0755);
        CHECK(symlink(victim.c_str(), Cache(symCacheOut).c_str()) == 0);
        CHECK(!Run(symCacheOut, 1, true, &sum));
        CHECK(ReadFile(victim) == victimData);

        Remove(symTmpOut);
        Remove(symCacheOut);
        Remove(victim);
    }

    // Existing directory at textures.cache is rejected cleanly.
    {
        std::string dirCacheOut = work + "/dir-cache-out";
        mkdir(dirCacheOut.c_str(), 0755);
        mkdir(Cache(dirCacheOut).c_str(), 0755);
        TexCacheHost::Summary sum;
        CHECK(!Run(dirCacheOut, 1, true, &sum));
        Remove(dirCacheOut);
    }

    // Dump rejects corrupt section whose firstSlot + slotCount overflows header.slotCount.
    {
        std::string ovfDir = work + "/dump-overflow";
        Remove(ovfDir);
        mkdir(ovfDir.c_str(), 0755);
        Bytes pack(3 * TexCache::SECTOR_BYTES, 0);
        TexCache::PackHeader hdr{};
        hdr.formatMajor = TexCache::FORMAT_MAJOR;
        hdr.formatMinor = TexCache::FORMAT_MINOR;
        hdr.formatPatch = TexCache::FORMAT_PATCH;
        hdr.conversionMajor = TexCache::CONVERSION_MAJOR;
        hdr.conversionMinor = TexCache::CONVERSION_MINOR;
        hdr.conversionPatch = TexCache::CONVERSION_PATCH;
        hdr.generator = TexCache::GENERATOR_HOST;
        hdr.sectionCount = 1;
        hdr.sectionTableSector = 1;
        hdr.slotCount = 1;
        hdr.slotTableSector = 2;
        hdr.dataSector = 3;
        TexCache::WriteHeader(hdr, pack.data());
        TexCache::PackSection sec{};
        sec.kind = TexCache::SECTION_LOOSE;
        sec.firstSlot = 0xFFFFFFFEu;
        sec.slotCount = 4;
        std::strcpy(sec.path, "models/bad.txd");
        TexCache::WriteSection(sec, pack.data() + TexCache::SECTOR_BYTES);
        CHECK(WriteFile(Cache(ovfDir), pack));
        CHECK(TexCacheHost::Dump(ovfDir, game, "models/bad.txd", "bad.txd", ovfDir + "/png") != 0);
        Remove(ovfDir);
    }
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc != 2) {
        fprintf(stderr, "usage: texcache_tool_test WORK_DIR\n");
        return 2;
    }
    work = argv[1];
    Remove(work);
    mkdir(work.c_str(), 0755);
    quiet = fopen("/dev/null", "w");
    BuildGame();
    TestMissingGame();
    TestCleanUserPathAndJobsParsing();
    TestSteamVdfAndFormatting();
    TestGameDirectoryInspection();
    TestConverter();
    TestGenerator();
    TestPlanLister();
    TestProgressReuseRaceAndCancel();
    TestVerifyInvalidGameDir();
    TestHostHardening();
    fclose(quiet);
    if (failures) {
        fprintf(stderr, "%d texcache tool check(s) failed\n", failures);
        return 1;
    }
    Remove(work);
    printf("texcache tool: all checks passed\n");
    return 0;
}
