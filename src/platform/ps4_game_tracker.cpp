#include "pscordia/platform/ps4_game_tracker.hpp"
#include "pscordia/core/config.hpp"
#include "pscordia/core/logger.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <curl/curl.h>
#include <fstream>
#include <mbedtls/md.h>
#include <nlohmann/json.hpp>
#include <vector>

#ifdef __PS4__
#include <dirent.h>
#include <orbis/libkernel.h>
#endif

namespace pscordia {

namespace {

constexpr const char* kGamesOverridePath = "/data/pscordia/games.json";
constexpr const char* kTitleCachePath = "/data/pscordia/title_cache.json";
constexpr const char* kDetectableIndexPath = "/data/pscordia/detectable_index.txt";
constexpr const char* kPlaytimePath = "/data/pscordia/playtime.json";

struct DetectableGameEntry {
    const char* matchKey;
    const char* canonicalName;
    const char* applicationId;
};

// IDs oficiales verificados contra Discord /api/v10/applications/detectable.
// Ordenados de patrón más específico a más general para evitar falsos positivos.
constexpr DetectableGameEntry kDetectableGames[] = {
    {"elden ring nightreign", "ELDEN RING NIGHTREIGN", "1377783621775130694"},
    {"elden ring", "ELDEN RING", "1402418436809953330"},
    {"bloodborne", "Bloodborne", "1440139778141196421"},
    {"dark souls iii", "DARK SOULS III", "359509500199436288"},
    {"dark souls 3", "DARK SOULS III", "359509500199436288"},
    {"dark souls ii", "DARK SOULS II: Scholar of the First Sin", "363426741269692416"},
    {"dark souls 2", "DARK SOULS II: Scholar of the First Sin", "363426741269692416"},
    {"sekiro", "Sekiro: Shadows Die Twice", "1402416796874834143"},
    {"grand theft auto v", "Grand Theft Auto V Legacy", "1402418714716143646"},
    {"gta v", "Grand Theft Auto V Legacy", "1402418714716143646"},
    {"red dead redemption 2", "Red Dead Redemption 2", "1402418648332898466"},
    {"minecraft dungeons", "Minecraft Dungeons", "1124352351269048370"},
    {"minecraft legends", "MINECRAFT: Legends", "1124356402102685828"},
    {"fortnite", "Fortnite", "1402418703554842694"},
    {"rocket league", "Rocket League", "356877880938070016"},
    {"brawlhalla", "Brawlhalla", "356944273133928458"},
    {"little nightmares ii", "Little Nightmares II", "1124352224613642252"},
    {"little nightmares 2", "Little Nightmares II", "1124352224613642252"},
    {"little nightmares", "Little Nightmares", "455788266860445696"},
    {"hollow knight silksong", "Hollow Knight: Silksong", "1413176957381771337"},
    {"hollow knight", "Hollow Knight", "363431029484027904"},
    {"god of war ragnarok", "God of War Ragnarök", "1286371274003841115"},
    {"god of war", "God of War", "1124351711486689290"},
    {"witcher 3", "The Witcher 3: Wild Hunt", "359510249486417920"},
    {"cyberpunk 2077", "Cyberpunk 2077", "787443973538971748"},
    {"resident evil 7", "Resident Evil 7: Biohazard", "443160369192632330"},
    {"resident evil 5", "Resident Evil 5", "451539402896703490"},
    {"persona 5 royal", "Persona 5 Royal", "1207749542183960657"},
    {"persona 5 tactica", "Persona 5 Tactica", "1175888244785807520"},
    {"monster hunter world", "Monster Hunter: World", "477152881196269569"},
    {"monster hunter rise", "Monster Hunter Rise", "1022248949865791588"},
    {"terraria", "Terraria", "1402418344912752671"},
    {"black ops iii", "Call of Duty: Black Ops III", "359509332490059776"},
    {"black ops 3", "Call of Duty: Black Ops III", "359509332490059776"},
    {"spider man", "Marvel's Spider-Man Remastered", "1124351769175150702"},
    {"apex legends", "Apex Legends", "542075586886107149"},
    {"devil may cry 5", "Devil May Cry 5", "1124351724228988948"},
    {"metal gear solid v", "Metal Gear Solid V: The Phantom Pain", "363425113879609344"},
    {"final fantasy xiv", "FINAL FANTASY XIV ONLINE", "356889262362329098"},
    {"final fantasy xv", "Final Fantasy XV: Windows Edition", "425748942676819968"},
    {"crash bandicoot 4", "Crash Bandicoot 4: It's About Time", "1124357479057338519"},
    {"crash bandicoot", "Crash Bandicoot N. Sane Trilogy", "468099355962900480"},
    {"cuphead", "Cuphead", "363430002181668864"},
    {"dead cells", "Dead Cells", "1402418233633669170"},
    {"undertale", "UNDERTALE", "363409849859571722"},
    {"stardew valley", "Stardew Valley", "359509387670192128"},
    {"subnautica below zero", "Subnautica: Below Zero", "1402416999887278220"},
    {"subnautica", "Subnautica", "1402418337052622949"},
    {"skyrim", "The Elder Scrolls V: Skyrim - Special Edition", "359801269008859136"},
    {"fallout 4", "Fallout 4", "359509759642042378"},
    {"nier automata", "NieR:Automata", "363425276300099584"},
    {"nier replicant", "NieR Replicant ver.1.22474487139...", "1124352198789312512"},
    {"ghost of tsushima", "Ghost of Tsushima", "1440141722167279687"},
    {"the last of us part ii", "The Last of Us Part II Remastered", "1357429516900761620"},
    {"the last of us part 2", "The Last of Us Part II Remastered", "1357429516900761620"},
    {"the last of us", "The Last of Us Part I", "1129504517474504826"},
};

struct TitleIdFallbackEntry {
    const char* titleId;
    const char* name;
};

constexpr TitleIdFallbackEntry kTitleIdFallbacks[] = {
    {"CUSA28863", "ELDEN RING"},
    {"CUSA18723", "ELDEN RING"},
    {"CUSA18581", "ELDEN RING"},
    {"CUSA00900", "Bloodborne"},
    {"CUSA00207", "Bloodborne"},
    {"CUSA03173", "Bloodborne"},
    {"CUSA03388", "DARK SOULS III"},
    {"CUSA03365", "DARK SOULS III"},
    {"CUSA01760", "DARK SOULS II"},
    {"CUSA01589", "DARK SOULS II"},
    {"CUSA12047", "Sekiro"},
    {"CUSA13801", "Sekiro"},
    {"CUSA00419", "Grand Theft Auto V"},
    {"CUSA00411", "Grand Theft Auto V"},
    {"CUSA03041", "Red Dead Redemption 2"},
    {"CUSA08519", "Red Dead Redemption 2"},
    {"CUSA13632", "Hollow Knight"},
    {"CUSA13285", "Hollow Knight"},
    {"CUSA05929", "Little Nightmares"},
    {"CUSA05952", "Little Nightmares"},
    {"CUSA12779", "Little Nightmares II"},
    {"CUSA19112", "Little Nightmares II"},
    {"CUSA07408", "God of War"},
    {"CUSA07410", "God of War"},
    {"CUSA34384", "God of War Ragnarok"},
    {"CUSA34386", "God of War Ragnarok"},
    {"CUSA00527", "Witcher 3"},
    {"CUSA01439", "Witcher 3"},
    {"CUSA05725", "Witcher 3"},
    {"CUSA16596", "Cyberpunk 2077"},
    {"CUSA16579", "Cyberpunk 2077"},
    {"CUSA03962", "Resident Evil 7"},
    {"CUSA03842", "Resident Evil 7"},
    {"CUSA17416", "Persona 5 Royal"},
    {"CUSA17419", "Persona 5 Royal"},
    {"CUSA07713", "Monster Hunter World"},
    {"CUSA07708", "Monster Hunter World"},
    {"CUSA00744", "Minecraft"},
    {"CUSA00265", "Minecraft"},
    {"CUSA07022", "Fortnite"},
    {"CUSA07669", "Fortnite"},
    {"CUSA01163", "Rocket League"},
    {"CUSA01433", "Rocket League"},
    {"CUSA04193", "Brawlhalla"},
    {"CUSA20499", "Cuphead"},
    {"CUSA08801", "UNDERTALE"},
    {"CUSA06840", "Stardew Valley"},
    {"CUSA05333", "Skyrim"},
    {"CUSA05486", "Skyrim"},
    {"CUSA02557", "Fallout 4"},
    {"CUSA02961", "Fallout 4"},
    {"CUSA04551", "NieR:Automata"},
    {"CUSA04480", "NieR:Automata"},
    {"CUSA11456", "Ghost of Tsushima"},
    {"CUSA13323", "Ghost of Tsushima"},
    {"CUSA00552", "The Last of Us"},
    {"CUSA00556", "The Last of Us"},
    {"CUSA07820", "The Last of Us Part II"},
    {"CUSA10249", "The Last of Us Part II"},
    {"CUSA02299", "Spider-Man"},
    {"CUSA11993", "Spider-Man"},
    {"CUSA08216", "Devil May Cry 5"},
    {"CUSA08161", "Devil May Cry 5"},
    {"CUSA07402", "Crash Bandicoot"},
    {"CUSA07399", "Crash Bandicoot"},
    {"CUSA19035", "Crash Bandicoot 4"},
    {"CUSA10425", "Dead Cells"},
    {"CUSA13529", "Subnautica"},
    {"CUSA00473", "LittleBigPlanet 3"},
    {"CUSA00063", "LittleBigPlanet 3"},
    {"CUSA00001", "THE PLAYROOM"},
};

uint16_t readLe16(const std::vector<uint8_t>& buf, size_t off) {
    return static_cast<uint16_t>(buf[off]) |
           (static_cast<uint16_t>(buf[off + 1]) << 8);
}

uint32_t readLe32(const std::vector<uint8_t>& buf, size_t off) {
    return static_cast<uint32_t>(buf[off]) |
           (static_cast<uint32_t>(buf[off + 1]) << 8) |
           (static_cast<uint32_t>(buf[off + 2]) << 16) |
           (static_cast<uint32_t>(buf[off + 3]) << 24);
}

void replaceAll(std::string& s, const std::string& from, const std::string& to) {
    if (from.empty()) return;
    size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::string::npos) {
        s.replace(pos, from.size(), to);
        pos += to.size();
    }
}

std::string trimAndCollapseSpaces(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    bool prevSpace = true;
    for (unsigned char c : s) {
        if (c == '\0') {
            break;
        }
        const bool isWs = (c == ' ' || c == '\t' || c == '\r' || c == '\n');
        if (isWs) {
            if (!prevSpace) {
                out.push_back(' ');
                prevSpace = true;
            }
        } else {
            out.push_back(static_cast<char>(c));
            prevSpace = false;
        }
    }
    while (!out.empty() && out.back() == ' ') {
        out.pop_back();
    }
    return out;
}

std::string cleanDisplayTitle(std::string raw) {
    // Quitar símbolos UTF-8 habituales de param.sfo (™, ®, ©)
    replaceAll(raw, "\xE2\x84\xA2", " ");
    replaceAll(raw, "\xC2\xAE", " ");
    replaceAll(raw, "\xC2\xA9", " ");

    // Quitar sufijos regionales comunes como (US), (EU), (JP), (ASIA), (PS4)
    static const char* kSuffixes[] = {"(US)", "(EU)", "(JP)", "(ASIA)", "(PS4)", "(EN)"};
    for (const char* suf : kSuffixes) {
        replaceAll(raw, suf, " ");
    }
    return trimAndCollapseSpaces(raw);
}

std::string normalizeForMatch(const std::string& s) {
    std::string clean = cleanDisplayTitle(s);
    std::string norm;
    norm.reserve(clean.size());
    bool prevSpace = true;
    for (unsigned char c : clean) {
        if (c < 128 && std::isalnum(c)) {
            norm.push_back(static_cast<char>(std::tolower(c)));
            prevSpace = false;
        } else {
            if (!prevSpace) {
                norm.push_back(' ');
                prevSpace = true;
            }
        }
    }
    while (!norm.empty() && norm.back() == ' ') {
        norm.pop_back();
    }
    return norm;
}

bool containsWordBoundary(const std::string& haystack, const std::string& needle) {
    if (needle.empty() || haystack.size() < needle.size()) {
        return false;
    }
    size_t pos = 0;
    while ((pos = haystack.find(needle, pos)) != std::string::npos) {
        const bool leftOk = (pos == 0 || haystack[pos - 1] == ' ');
        const size_t endPos = pos + needle.size();
        const bool rightOk = (endPos == haystack.size() || haystack[endPos] == ' ');
        if (leftOk && rightOk) {
            return true;
        }
        ++pos;
    }
    return false;
}

size_t boundedWriteCallback(char* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* out = static_cast<std::string*>(userdata);
    constexpr size_t kMaxBytes = 32768;
    const size_t total = size * nmemb;
    const size_t avail = (out->size() < kMaxBytes) ? (kMaxBytes - out->size()) : 0;
    const size_t take = std::min(total, avail);
    if (take > 0) {
        out->append(ptr, take);
    }
    return take;
}

bool httpGetSmall(const std::string& url, std::string& outBody) {
    outBody.clear();
    CURL* curl = curl_easy_init();
    if (!curl) {
        return false;
    }

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "PSCordia/1.0");
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 3L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 5L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, boundedWriteCallback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &outBody);

    const CURLcode rc = curl_easy_perform(curl);
    long httpCode = 0;
    if (rc == CURLE_OK) {
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);
    }
    curl_easy_cleanup(curl);
    return (rc == CURLE_OK && httpCode == 200 && !outBody.empty());
}

std::string fetchTitleFromSerialStation(const std::string& titleId) {
    std::string body;
    const std::string url = "https://api.serialstation.com/v1/title-ids/" + titleId;
    if (!httpGetSmall(url, body)) {
        return "";
    }
    const nlohmann::json j = nlohmann::json::parse(body, nullptr, false);
    if (j.is_discarded() || !j.is_object()) {
        return "";
    }
    if (j.contains("name") && j["name"].is_string()) {
        std::string name = j["name"].get<std::string>();
        if (!name.empty() && name != "Unknown Title") {
            return name;
        }
    }
    return "";
}

std::string fetchTitleFromSonyTmdb(const std::string& titleId) {
    static constexpr uint8_t kTmdbHmacKey[64] = {
        0xF5, 0xDE, 0x66, 0xD2, 0x68, 0x0E, 0x25, 0x5B,
        0x2D, 0xF7, 0x9E, 0x74, 0xF8, 0x90, 0xEB, 0xF3,
        0x49, 0x26, 0x2F, 0x61, 0x8B, 0xCA, 0xE2, 0xA9,
        0xAC, 0xCD, 0xEE, 0x51, 0x56, 0xCE, 0x8D, 0xF2,
        0xCD, 0xF2, 0xD4, 0x8C, 0x71, 0x17, 0x3C, 0xDC,
        0x25, 0x94, 0x46, 0x5B, 0x87, 0x40, 0x5D, 0x19,
        0x7C, 0xF1, 0xAE, 0xD3, 0xB7, 0xE9, 0x67, 0x1E,
        0xEB, 0x56, 0xCA, 0x67, 0x53, 0xC2, 0xE6, 0xB0
    };

    const mbedtls_md_info_t* mdInfo = mbedtls_md_info_from_type(MBEDTLS_MD_SHA1);
    if (!mdInfo) {
        return "";
    }

    const std::string id00 = titleId + "_00";
    uint8_t digest[20] {};
    if (mbedtls_md_hmac(mdInfo,
                        kTmdbHmacKey,
                        sizeof(kTmdbHmacKey),
                        reinterpret_cast<const unsigned char*>(id00.data()),
                        id00.size(),
                        digest) != 0) {
        return "";
    }

    char hex[41] {};
    for (int i = 0; i < 20; ++i) {
        std::snprintf(hex + i * 2, 3, "%02X", digest[i]);
    }

    const std::string url = "https://tmdb.np.dl.playstation.net/tmdb2/" +
                            id00 + "_" + hex + "/" + id00 + ".json";
    std::string body;
    if (!httpGetSmall(url, body)) {
        return "";
    }

    const nlohmann::json j = nlohmann::json::parse(body, nullptr, false);
    if (j.is_discarded() || !j.is_object()) {
        return "";
    }
    if (j.contains("names") && j["names"].is_array() && !j["names"].empty()) {
        const auto& first = j["names"][0];
        if (first.is_object() && first.contains("name") && first["name"].is_string()) {
            return first["name"].get<std::string>();
        }
    }
    return "";
}

std::string parseSfoTitle(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f.is_open()) {
        return "";
    }

    f.seekg(0, std::ios::end);
    const std::streamoff sz = f.tellg();
    if (sz < 20 || sz > 65536) {
        return "";
    }
    f.seekg(0, std::ios::beg);

    std::vector<uint8_t> buf(static_cast<size_t>(sz));
    if (!f.read(reinterpret_cast<char*>(buf.data()), sz)) {
        return "";
    }

    if (buf[0] != 0x00 || buf[1] != 'P' || buf[2] != 'S' || buf[3] != 'F') {
        return "";
    }

    const uint32_t keyTableOff = readLe32(buf, 8);
    const uint32_t dataTableOff = readLe32(buf, 12);
    const uint32_t count = readLe32(buf, 16);
    if (count == 0 || count > 256) {
        return "";
    }
    if (20 + static_cast<size_t>(count) * 16 > buf.size()) {
        return "";
    }

    for (uint32_t i = 0; i < count; ++i) {
        const size_t entryOff = 20 + static_cast<size_t>(i) * 16;
        const uint16_t kOff = readLe16(buf, entryOff);
        const uint32_t dataLen = readLe32(buf, entryOff + 4);
        const uint32_t dOff = readLe32(buf, entryOff + 12);

        const size_t keyStart = static_cast<size_t>(keyTableOff) + kOff;
        if (keyStart >= buf.size()) {
            continue;
        }
        size_t keyEnd = keyStart;
        while (keyEnd < buf.size() && buf[keyEnd] != 0) {
            ++keyEnd;
        }
        const std::string key(reinterpret_cast<const char*>(&buf[keyStart]), keyEnd - keyStart);
        if (key != "TITLE") {
            continue;
        }

        const size_t valStart = static_cast<size_t>(dataTableOff) + dOff;
        if (valStart >= buf.size() || dataLen == 0) {
            return "";
        }
        const size_t avail = buf.size() - valStart;
        const size_t readLen = std::min(static_cast<size_t>(dataLen), avail);
        std::string raw(reinterpret_cast<const char*>(&buf[valStart]), readLen);
        while (!raw.empty() && raw.back() == '\0') {
            raw.pop_back();
        }
        return raw;
    }
    return "";
}

std::string parsePronunciationXmlTitle(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f.is_open()) {
        return "";
    }
    std::string xml;
    xml.resize(8192);
    f.read(&xml[0], static_cast<std::streamsize>(xml.size()));
    xml.resize(static_cast<size_t>(f.gcount()));

    size_t pos = 0;
    while ((pos = xml.find("<text", pos)) != std::string::npos) {
        const size_t gt = xml.find('>', pos + 5);
        if (gt == std::string::npos) break;
        const size_t endTag = xml.find("</text>", gt + 1);
        if (endTag == std::string::npos) break;
        const std::string candidate = trimAndCollapseSpaces(xml.substr(gt + 1, endTag - (gt + 1)));
        if (!candidate.empty()) {
            return candidate;
        }
        pos = endTag + 7;
    }
    return "";
}

bool isValidTitleIdFormat(const std::string& tid) {
    if (tid.size() != 9) {
        return false;
    }
    for (size_t i = 0; i < 4; ++i) {
        const unsigned char c = static_cast<unsigned char>(tid[i]);
        if (c < 'A' || c > 'Z') {
            return false;
        }
    }
    for (size_t i = 4; i < 9; ++i) {
        const unsigned char c = static_cast<unsigned char>(tid[i]);
        if (c < '0' || c > '9') {
            return false;
        }
    }
    return true;
}

bool isIgnoredTitleIdStatic(const std::string& titleId) {
    if (titleId.empty()) {
        return true;
    }
    if (titleId == "CUSA00960") {  // PlayStation Vue / VueAfterFree exploit host
        return true;
    }
    static const char* kIgnoredPrefixes[] = {
        "PSCD", "NPXS", "JOBE", "BREW", "NULL", "CHTM"
    };
    for (const char* pfx : kIgnoredPrefixes) {
        if (titleId.rfind(pfx, 0) == 0) {
            return true;
        }
    }
    return false;
}

#ifdef __PS4__
std::string scanRunningTitleIdFromSandbox() {
    auto pickFromDir = [](const char* dirPath, const char* suffix, size_t suffixLen) -> std::string {
        DIR* dir = opendir(dirPath);
        if (!dir) {
            return "";
        }
        std::string best;
        const size_t expectedLen = 9 + suffixLen;
        while (struct dirent* ent = readdir(dir)) {
            const std::string name(ent->d_name);
            if (name.size() != expectedLen) {
                continue;
            }
            if (name.compare(9, suffixLen, suffix) != 0) {
                continue;
            }
            const std::string tid = name.substr(0, 9);
            if (!isValidTitleIdFormat(tid) || isIgnoredTitleIdStatic(tid)) {
                continue;
            }
            if (best.empty() || tid.rfind("CUSA", 0) == 0 || tid.rfind("PPSA", 0) == 0) {
                best = tid;
                if (tid.rfind("CUSA", 0) == 0 || tid.rfind("PPSA", 0) == 0) {
                    break;
                }
            }
        }
        closedir(dir);
        return best;
    };

    std::string tid = pickFromDir("/mnt/sandbox/pfsmnt", "-app0", 5);
    if (!tid.empty()) {
        return tid;
    }
    return pickFromDir("/mnt/sandbox", "_000", 4);
}
#endif

#ifdef __PS4__
std::string extractTitleIdFromAppInfo(const uint8_t* buf, size_t len) {
    if (!buf || len < 26) {
        return "";
    }
    auto tryAt = [&](size_t off) -> std::string {
        if (off + 10 > len || buf[off + 9] != '\0') {
            return "";
        }
        std::string candidate(reinterpret_cast<const char*>(buf + off), 9);
        return isValidTitleIdFormat(candidate) ? candidate : std::string();
    };

    if (std::string tid = tryAt(0x10); !tid.empty()) {
        return tid;
    }
    if (std::string tid = tryAt(0x14); !tid.empty()) {
        return tid;
    }
    for (size_t off = 0x04; off + 10 <= len; ++off) {
        if (std::string tid = tryAt(off); !tid.empty()) {
            return tid;
        }
    }
    return "";
}

struct DynamicPresenceApi {
    using GetBigAppFn = int32_t (*)(void);
    using GetAppInfoFn = int32_t (*)(int32_t pid, void* info);

    GetBigAppFn getBigApp = nullptr;
    GetAppInfoFn getAppInfo = nullptr;
    bool attempted = false;

    void resolve() {
        if (attempted && getBigApp && getAppInfo) {
            return;
        }
        attempted = true;

        if (!getBigApp) {
            int32_t sysMod = static_cast<int32_t>(
                sceKernelLoadStartModule("/system/common/lib/libSceSystemService.sprx", 0, nullptr, 0, nullptr, nullptr));
            if (sysMod < 0) {
                sysMod = static_cast<int32_t>(
                    sceKernelLoadStartModule("libSceSystemService.sprx", 0, nullptr, 0, nullptr, nullptr));
            }
            if (sysMod >= 0) {
                void* p = nullptr;
                sceKernelDlsym(sysMod, "sceSystemServiceGetAppIdOfBigApp", &p);
                getBigApp = reinterpret_cast<GetBigAppFn>(p);
            }
        }

        const char* appInfoSrc = "none";
        if (!getAppInfo) {
            static constexpr int32_t kKnownHandles[] = {0x2001, 1, 2};
            for (int32_t h : kKnownHandles) {
                void* p = nullptr;
                if (sceKernelDlsym(h, "sceKernelGetAppInfo", &p) >= 0 && p) {
                    getAppInfo = reinterpret_cast<GetAppInfoFn>(p);
                    appInfoSrc = "preload_handle";
                    break;
                }
            }
        }

        if (!getAppInfo) {
            static const char* kKernelSprxs[] = {
                "/system/common/lib/libkernel_sys.sprx",
                "libkernel_sys.sprx",
                "/system/common/lib/libkernel.sprx",
                "libkernel.sprx",
            };
            for (const char* path : kKernelSprxs) {
                const int32_t mod = static_cast<int32_t>(
                    sceKernelLoadStartModule(path, 0, nullptr, 0, nullptr, nullptr));
                if (mod >= 0) {
                    void* p = nullptr;
                    if (sceKernelDlsym(mod, "sceKernelGetAppInfo", &p) >= 0 && p) {
                        getAppInfo = reinterpret_cast<GetAppInfoFn>(p);
                        appInfoSrc = path;
                        break;
                    }
                }
            }
        } else if (std::strcmp(appInfoSrc, "none") == 0) {
            appInfoSrc = "cached";
        }

        PSC_LOG_INFO("PRESENCE", std::string("Dynamic PS4 game APIs resolved: bigApp=") +
                                     (getBigApp ? "1" : "0") + " getAppInfo=" +
                                     (getAppInfo ? "1" : "0") + " (src=" + appInfoSrc + ")");
    }
};

DynamicPresenceApi& presenceApi() {
    static DynamicPresenceApi api;
    return api;
}
#endif

}  // namespace

void Ps4GameTracker::init() {
    std::lock_guard<std::mutex> lk(mutex_);
    if (initialized_) {
        return;
    }
    loadCustomOverrides();
    loadTitleCache();
    loadPlaytime();
    ensureDynamicApis();
    initialized_ = true;
}

void Ps4GameTracker::ensureDynamicApis() {
#ifdef __PS4__
    if (!apisResolved_) {
        auto& api = presenceApi();
        api.resolve();
        apisResolved_ = true;
    }
#else
    apisResolved_ = true;
#endif
}

std::string Ps4GameTracker::detectForegroundTitleId() {
#ifdef __PS4__
    ensureDynamicApis();
    auto& api = presenceApi();
    static int32_t lastLoggedAppId = -1;

    if (api.getBigApp) {
        const int32_t bigAppId = api.getBigApp();
        if (bigAppId <= 0) {
            if (bigAppId != lastLoggedAppId) {
                lastLoggedAppId = bigAppId;
                char buf[96];
                std::snprintf(buf, sizeof(buf), "BigApp cleared: appId=0x%08X",
                              static_cast<unsigned>(bigAppId));
                PSC_LOG_INFO("PRESENCE", buf);
            }
            return "";
        }

        if (api.getAppInfo) {
            int okPids = 0;
            int matchedPid = -1;
            std::string tid;
            for (int32_t pid = 1; pid <= 4096; ++pid) {
                uint8_t infoBuf[128] {};
                if (api.getAppInfo(pid, infoBuf) == 0) {
                    ++okPids;
                    int32_t entryAppId = 0;
                    std::memcpy(&entryAppId, infoBuf, sizeof(entryAppId));
                    if (entryAppId == bigAppId) {
                        matchedPid = pid;
                        tid = extractTitleIdFromAppInfo(infoBuf, sizeof(infoBuf));
                        break;
                    }
                }
            }

            if (bigAppId != lastLoggedAppId) {
                lastLoggedAppId = bigAppId;
                char buf[160];
                std::snprintf(buf, sizeof(buf),
                              "BigApp scan: target=0x%08X okPids=%d matchedPid=%d tid='%s'",
                              static_cast<unsigned>(bigAppId),
                              okPids,
                              matchedPid,
                              tid.c_str());
                PSC_LOG_INFO("PRESENCE", buf);
            }

            return tid;
        }
    }

    return scanRunningTitleIdFromSandbox();
#else
    return "";
#endif
}

bool Ps4GameTracker::isIgnoredTitleId(const std::string& titleId) const {
    return isIgnoredTitleIdStatic(titleId);
}

void Ps4GameTracker::resolveGameInfo(const std::string& titleId,
                                     std::string& outName,
                                     std::string& outAppId) const {
    outName.clear();
    outAppId.clear();

    // 1. Override manual en /data/pscordia/games.json
    const auto ovIt = customOverrides_.find(titleId);
    if (ovIt != customOverrides_.end()) {
        outName = ovIt->second.name;
        outAppId = ovIt->second.applicationId;
        if (!outName.empty()) {
            PSC_LOG_INFO("PRESENCE", "Resolved titleId=" + titleId + " via override -> name='" +
                                         outName + "' app_id='" +
                                         (outAppId.empty() ? std::string("none") : outAppId) + "'");
            return;
        }
    }

    std::string rawTitle;
    const char* titleSource = "none";

    // 2. Caché persistente local (/data/pscordia/title_cache.json)
    const auto cacheIt = titleCache_.find(titleId);
    if (cacheIt != titleCache_.end() && !cacheIt->second.empty()) {
        rawTitle = cacheIt->second;
        titleSource = "cache";
    }

    // 3. Leer TITLE real desde param.sfo / pronunciation.xml
    if (rawTitle.empty()) {
        const std::string sfoPaths[] = {
            "/system_data/priv/appmeta/" + titleId + "/param.sfo",
            "/mnt/sandbox/pfsmnt/" + titleId + "-app0/sce_sys/param.sfo",
            "/user/appmeta/" + titleId + "/param.sfo",
        };
        for (const auto& p : sfoPaths) {
            rawTitle = parseSfoTitle(p);
            if (!rawTitle.empty()) {
                titleSource = "sfo";
                break;
            }
        }
    }

    if (rawTitle.empty()) {
        rawTitle = parsePronunciationXmlTitle("/user/appmeta/" + titleId + "/pronunciation.xml");
        if (!rawTitle.empty()) {
            titleSource = "xml";
        }
    }

    // 4. Tabla integrada por TITLE_ID
    if (rawTitle.empty()) {
        for (const auto& fb : kTitleIdFallbacks) {
            if (titleId == fb.titleId) {
                rawTitle = fb.name;
                titleSource = "builtin";
                break;
            }
        }
    }

    // 5. Resolución online universal: SerialStation API -> Sony TMDB
    if (rawTitle.empty()) {
        rawTitle = fetchTitleFromSerialStation(titleId);
        if (!rawTitle.empty()) {
            titleSource = "serialstation";
        } else {
            rawTitle = fetchTitleFromSonyTmdb(titleId);
            if (!rawTitle.empty()) {
                titleSource = "sony_tmdb";
            }
        }
        if (!rawTitle.empty()) {
            titleCache_[titleId] = rawTitle;
            saveTitleCache();
        }
    }

    const std::string cleaned = cleanDisplayTitle(rawTitle);
    const std::string norm = normalizeForMatch(cleaned);

    // 6. Buscar coincidencia en el índice completo (/data/pscordia/detectable_index.txt)
    bool matched = false;
    if (!norm.empty()) {
        matched = lookupDetectableIndex(norm, outName, outAppId);
    }

    // 7. Fallback contra la tabla mínima integrada
    if (!matched && !norm.empty()) {
        for (const auto& entry : kDetectableGames) {
            if (norm == entry.matchKey || norm.find(entry.matchKey) != std::string::npos) {
                outName = entry.canonicalName;
                outAppId = entry.applicationId;
                matched = true;
                break;
            }
        }
    }

    if (!matched) {
        outName = cleaned.empty() ? titleId : cleaned;
        outAppId.clear();
    }

    PSC_LOG_INFO("PRESENCE", "Resolved titleId=" + titleId + " via " + titleSource +
                                 " raw='" + (rawTitle.empty() ? std::string("<empty>") : rawTitle) +
                                 "' -> name='" + outName + "' app_id='" +
                                 (outAppId.empty() ? std::string("none") : outAppId) + "'");
}

void Ps4GameTracker::loadTitleCache() {
    std::ifstream f(kTitleCachePath);
    if (!f.is_open()) {
        return;
    }
    const nlohmann::json j = nlohmann::json::parse(f, nullptr, false);
    if (j.is_discarded() || !j.is_object()) {
        return;
    }
    for (auto it = j.begin(); it != j.end(); ++it) {
        if (it.value().is_string()) {
            const std::string val = it.value().get<std::string>();
            if (!val.empty()) {
                titleCache_[it.key()] = val;
            }
        }
    }
    PSC_LOG_INFO("PRESENCE", "Loaded " + std::to_string(titleCache_.size()) + " cached titles");
}

void Ps4GameTracker::saveTitleCache() const {
    ensureDataDirectory(kDefaultDataDir);
    nlohmann::json j = nlohmann::json::object();
    for (const auto& kv : titleCache_) {
        j[kv.first] = kv.second;
    }
    std::ofstream f(kTitleCachePath, std::ios::trunc);
    if (f.is_open()) {
        f << j.dump(2) << "\n";
    }
}

bool Ps4GameTracker::lookupDetectableIndex(const std::string& normTitle,
                                           std::string& outName,
                                           std::string& outAppId) const {
    if (normTitle.empty()) {
        return false;
    }
    std::ifstream f(kDetectableIndexPath);
    if (!f.is_open()) {
        return false;
    }

    std::string line;
    line.reserve(256);

    bool hasContained = false;
    size_t bestContainedLen = 0;
    std::string bestContainedName;
    std::string bestContainedAppId;

    bool hasPrefix = false;
    size_t bestPrefixLen = SIZE_MAX;
    std::string bestPrefixName;
    std::string bestPrefixAppId;

    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        const size_t t1 = line.find('\t');
        if (t1 == std::string::npos) continue;
        const size_t t2 = line.find('\t', t1 + 1);
        if (t2 == std::string::npos) continue;

        const std::string key = line.substr(0, t1);
        const std::string appId = line.substr(t1 + 1, t2 - (t1 + 1));
        const std::string canon = line.substr(t2 + 1);
        if (key.empty() || appId.empty() || canon.empty()) {
            continue;
        }

        // 1. Coincidencia exacta
        if (key == normTitle) {
            outName = canon;
            outAppId = appId;
            return true;
        }

        // 2. El nombre del juego contiene la entrada de Discord con fronteras de palabra
        if (key.size() >= 5 && key.size() > bestContainedLen && containsWordBoundary(normTitle, key)) {
            hasContained = true;
            bestContainedLen = key.size();
            bestContainedName = canon;
            bestContainedAppId = appId;
            continue;
        }

        // 3. El índice tiene un sufijo adicional (ej. "Legacy" / "Windows Edition")
        if (!hasContained && normTitle.size() >= 6 &&
            key.size() > normTitle.size() + 1 && key.size() < bestPrefixLen &&
            key.compare(0, normTitle.size(), normTitle) == 0 && key[normTitle.size()] == ' ') {
            hasPrefix = true;
            bestPrefixLen = key.size();
            bestPrefixName = canon;
            bestPrefixAppId = appId;
        }
    }

    if (hasContained) {
        outName = std::move(bestContainedName);
        outAppId = std::move(bestContainedAppId);
        return true;
    }
    if (hasPrefix) {
        outName = std::move(bestPrefixName);
        outAppId = std::move(bestPrefixAppId);
        return true;
    }
    return false;
}

void Ps4GameTracker::loadCustomOverrides() {
    std::ifstream f(kGamesOverridePath);
    if (!f.is_open()) {
        return;
    }
    const nlohmann::json j = nlohmann::json::parse(f, nullptr, false);
    if (j.is_discarded() || !j.is_object()) {
        return;
    }
    for (auto it = j.begin(); it != j.end(); ++it) {
        if (!it.value().is_object()) continue;
        CustomGameOverride ov;
        ov.name = it.value().value("name", "");
        ov.applicationId = it.value().value("application_id", "");
        if (!ov.name.empty()) {
            customOverrides_[it.key()] = std::move(ov);
        }
    }
    PSC_LOG_INFO("PRESENCE", "Loaded " + std::to_string(customOverrides_.size()) + " overrides from games.json");
}

void Ps4GameTracker::loadPlaytime() {
    std::ifstream f(kPlaytimePath);
    if (!f.is_open()) {
        return;
    }
    const nlohmann::json j = nlohmann::json::parse(f, nullptr, false);
    if (j.is_discarded() || !j.is_object()) {
        return;
    }
    for (auto it = j.begin(); it != j.end(); ++it) {
        if (!it.value().is_object()) continue;
        PlaytimeEntry entry;
        entry.name = it.value().value("name", "");
        entry.seconds = it.value().value("seconds", static_cast<uint64_t>(0));
        playtime_[it.key()] = std::move(entry);
    }
}

void Ps4GameTracker::savePlaytime() const {
    ensureDataDirectory(kDefaultDataDir);
    nlohmann::json j = nlohmann::json::object();
    for (const auto& kv : playtime_) {
        j[kv.first] = {
            {"name", kv.second.name},
            {"seconds", kv.second.seconds}
        };
    }
    std::ofstream f(kPlaytimePath, std::ios::trunc);
    if (f.is_open()) {
        f << j.dump(2) << "\n";
    }
}

void Ps4GameTracker::accumulatePlaytimeLocked(int64_t nowEpochMs) {
    if (active_.titleId.empty() || lastTickMs_ <= 0) {
        return;
    }
    const int64_t deltaMs = nowEpochMs - lastTickMs_;
    if (deltaMs < 0 || deltaMs > 120000) {
        lastTickMs_ = nowEpochMs;
        return;
    }
    const uint64_t wholeSec = static_cast<uint64_t>(deltaMs / 1000);
    if (wholeSec > 0) {
        auto& entry = playtime_[active_.titleId];
        if (!active_.name.empty()) {
            entry.name = active_.name;
        }
        entry.seconds += wholeSec;
        lastTickMs_ += static_cast<int64_t>(wholeSec) * 1000;
    }
}

bool Ps4GameTracker::poll(int64_t nowEpochMs, ActiveGameInfo& outCurrent) {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!initialized_) {
        loadCustomOverrides();
        loadTitleCache();
        loadPlaytime();
        ensureDynamicApis();
        initialized_ = true;
    }

    std::string tid = detectForegroundTitleId();
    if (isIgnoredTitleId(tid)) {
        tid.clear();
    }

    if (tid != active_.titleId) {
        if (!active_.titleId.empty()) {
            accumulatePlaytimeLocked(nowEpochMs);
            savePlaytime();
        }

        if (tid.empty()) {
            active_ = ActiveGameInfo{};
            lastTickMs_ = 0;
            lastSaveMs_ = nowEpochMs;
        } else {
            ActiveGameInfo next;
            next.titleId = tid;
            resolveGameInfo(tid, next.name, next.applicationId);
            next.startEpochMs = nowEpochMs;
            active_ = std::move(next);
            lastTickMs_ = nowEpochMs;
            lastSaveMs_ = nowEpochMs;
            auto& entry = playtime_[active_.titleId];
            if (!active_.name.empty()) {
                entry.name = active_.name;
            }
            savePlaytime();
        }
        outCurrent = active_;
        return true;
    }

    if (!active_.titleId.empty()) {
        accumulatePlaytimeLocked(nowEpochMs);
        if (nowEpochMs - lastSaveMs_ >= 60000 || nowEpochMs < lastSaveMs_) {
            savePlaytime();
            lastSaveMs_ = nowEpochMs;
        }
    }

    outCurrent = active_;
    return false;
}

ActiveGameInfo Ps4GameTracker::current() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return active_;
}

}  // namespace pscordia
