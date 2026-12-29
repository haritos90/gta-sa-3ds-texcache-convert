#ifndef GTASA_3DS_PS2_TEXTS_H
#define GTASA_3DS_PS2_TEXTS_H

#include <stddef.h>
#include <stdint.h>

#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace Ps2 {

static constexpr uint16_t kGxtVersion = 4;
static constexpr uint16_t kGxtBits = 8;
static constexpr size_t kGxtMaxTables = 200;
static constexpr size_t kGxtMaxTableEntries = 32767;
static constexpr size_t kGxtMaxTableName = 7;
static constexpr size_t kGxtLanguageCount = 5;

struct GxtTable {
    std::string name;
    std::map<uint32_t, std::vector<uint8_t>> entries;
};

struct GxtArchive {
    // Empty when the input archive omits the version header, otherwise four bytes.
    std::vector<uint8_t> header;
    std::vector<GxtTable> tables;
};

struct GxtRemappedEntry {
    std::string table;
    uint32_t keyCrc = 0;
    std::vector<std::pair<std::string, std::string>> replacements;
    std::string beforeText;
    std::string afterText;
};

struct GxtLeftoverEntry {
    std::string table;
    uint32_t keyCrc = 0;
    std::vector<std::string> tokens;
};

struct GxtConvertStats {
    std::string language;
    size_t tables = 0;
    size_t entries = 0;
    std::vector<GxtRemappedEntry> remappedEntries;
    size_t remappedCount = 0;
    size_t tokenReplacements = 0;
    std::vector<GxtLeftoverEntry> leftoverPs2Tokens;
    std::vector<std::string> injectedKeys;
    size_t injectedCount = 0;
    std::vector<std::string> preservedExistingKeys;
};

struct GxtPortTextEntry {
    const char *key;
    // UTF-8 translations ordered as AMERICAN, FRENCH, GERMAN, ITALIAN, and SPANISH.
    const char *texts[kGxtLanguageCount];
};

using ReadTextFileFn = std::function<bool(const std::string &discPath,
                                          std::vector<uint8_t> *out,
                                          std::string *err)>;
using WriteTextFileFn = std::function<bool(const std::string &relOutputPath,
                                           const uint8_t *data,
                                           size_t size,
                                           std::string *err)>;

const std::vector<std::string> &SupportedGxtLanguages();
int GxtLanguageIndex(const std::string &language);
const std::vector<GxtPortTextEntry> &PortTextEntries();
bool IsValidControllerAction(const std::string &action);

uint32_t GxtHash(const std::string &key);
bool EncodeGxtText(const std::string &utf8Text, std::vector<uint8_t> *out, std::string *err = nullptr);
std::string DecodeGxtText(const uint8_t *data, size_t size);
std::string DecodeGxtText(const std::vector<uint8_t> &data);

bool ReadGxt(const uint8_t *data, size_t size, GxtArchive *out, std::string *err = nullptr);
bool WriteGxt(const GxtArchive &archive, std::vector<uint8_t> *out, std::string *err = nullptr);

std::vector<std::string> FindPs2ButtonTokens(const uint8_t *data, size_t size);
std::vector<std::string> FindPs2ButtonTokens(const std::vector<uint8_t> &data);
std::vector<std::string> FindActionTokens(const uint8_t *data, size_t size);
std::vector<std::string> FindActionTokens(const std::vector<uint8_t> &data);

std::vector<uint8_t> RemapPs2Tokens(const std::string &tableName,
                                    uint32_t keyCrc,
                                    const uint8_t *data,
                                    size_t size,
                                    std::vector<std::pair<std::string, std::string>> *replacements = nullptr);
std::vector<uint8_t> RemapPs2Tokens(const std::string &tableName,
                                    uint32_t keyCrc,
                                    const std::vector<uint8_t> &data,
                                    std::vector<std::pair<std::string, std::string>> *replacements = nullptr);

bool PortTextsForLanguage(const std::string &language,
                          std::map<std::string, std::pair<uint32_t, std::vector<uint8_t>>> *out,
                          std::string *err = nullptr);

bool ConvertGxt(const uint8_t *data,
                size_t size,
                const std::string &language,
                std::vector<uint8_t> *out,
                GxtConvertStats *stats = nullptr,
                std::string *err = nullptr);

std::vector<std::string> DetectDiscLanguages(const std::vector<std::string> &discPaths);

bool ConvertDiscTexts(const std::vector<std::string> &discPaths,
                      const ReadTextFileFn &readDiscFile,
                      const WriteTextFileFn &writeOutputFile,
                      std::vector<GxtConvertStats> *results = nullptr,
                      std::string *err = nullptr);

std::string FormatGxtReport(const std::string &discLabel, const std::vector<GxtConvertStats> &results);

}  // namespace Ps2

#endif
