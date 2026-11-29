#include "rules.h"
#include "byml.h"
#include "json_doc.h"
#include "save_formats.h"
#include "cJSON.h"
#include "platform.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>

// Expands glob patterns in a Game's saveFiles against the files available in a SaveSource.
std::vector<std::string> expandSaveFiles(const Game& g, SaveSource& src) {
    std::vector<std::pair<std::string, uint64_t>> availablePairs;
    src.listSaveFiles(availablePairs);
    std::vector<std::string> available;
    available.reserve(availablePairs.size());
    for (const auto& p : availablePairs) available.push_back(p.first);
    return expandGlobs(g.saveFiles, available);
}

// ---------------------------------------------------------------- crc32
uint32_t crc32str(const std::string& s) {
    static uint32_t table[256];
    static bool init = false;
    if (!init) {
        for (uint32_t n = 0; n < 256; n++) {
            uint32_t c = n;
            for (int k = 0; k < 8; k++) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            table[n] = c;
        }
        init = true;
    }
    uint32_t crc = 0xFFFFFFFFu;
    for (unsigned char ch : s) crc = (crc >> 8) ^ table[(crc ^ ch) & 0xFF];
    return crc ^ 0xFFFFFFFFu;
}

uint32_t murmur3str(const std::string& s) {
    const uint8_t* d = (const uint8_t*)s.data();
    size_t len = s.size(), n = len / 4;
    uint32_t h = 0, c1 = 0xcc9e2d51, c2 = 0x1b873593;
    auto rotl = [](uint32_t x, int r) { return (x << r) | (x >> (32 - r)); };
    for (size_t i = 0; i < n; i++) {
        uint32_t k = d[i * 4] | (d[i * 4 + 1] << 8) | (d[i * 4 + 2] << 16) | ((uint32_t)d[i * 4 + 3] << 24);
        k *= c1; k = rotl(k, 15); k *= c2;
        h ^= k; h = rotl(h, 13); h = h * 5 + 0xe6546b64;
    }
    const uint8_t* t = d + n * 4;
    uint32_t k = 0;
    switch (len & 3) {
        case 3: k ^= t[2] << 16; // fallthrough
        case 2: k ^= t[1] << 8;  // fallthrough
        case 1: k ^= t[0]; k *= c1; k = rotl(k, 15); k *= c2; h ^= k;
    }
    h ^= (uint32_t)len;
    h ^= h >> 16; h *= 0x85ebca6b; h ^= h >> 13; h *= 0xc2b2ae35; h ^= h >> 16;
    return h;
}

// ---------------------------------------------------------------- hash/value save reader
uint32_t GamedataSave::rd(size_t off) const {
    const uint8_t* p = &m_data[off];
    if (m_le) return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

bool GamedataSave::parse(std::vector<uint8_t>&& data, const std::string& format) {
    m_data = std::move(data);
    m_index.clear();
    if (m_data.size() < 0x30) return false;
    if (format == "totk_progress") {
        m_le = true;
        if (rd(0) != 0x01020304u) return false;
        m_index.reserve(40000);
        for (size_t o = 0x28; o + 8 <= m_data.size(); o += 8) {
            uint32_t h = rd(o);
            if (h == 0xa3db7114u) break;   // MetaData.SaveTypeHash: end of the simple-value table
            m_index.emplace(h, (uint32_t)(o + 4));
        }
        return !m_index.empty();
    }
    // Header: u32 version hash (small number), u32 0xFFFFFFFF. Switch saves are little-endian,
    // Wii U saves big-endian; detect from the version field.
    m_le = true;
    if (rd(4) != 0xFFFFFFFFu) return false;
    if (rd(0) >= 0x01000000u) m_le = false;
    m_index.reserve(m_data.size() / 8);
    for (size_t o = 0x0C; o + 8 <= m_data.size(); o += 8) {
        uint32_t h = rd(o);
        m_index.emplace(h, (uint32_t)(o + 4)); // keeps first occurrence (arrays repeat the hash)
    }
    return true;
}

bool GamedataSave::get(uint32_t hash, uint32_t& out) const {
    auto it = m_index.find(hash);
    if (it == m_index.end()) return false;
    out = m_filtered ? it->second : rd(it->second);
    return true;
}

bool GamedataSave::parseStream(const std::function<bool(uint64_t, uint8_t*, size_t)>& read, uint64_t size,
                               const std::string& format, const std::unordered_set<uint32_t>& wanted) {
    m_data.clear();
    m_index.clear();
    m_filtered = true;
    m_pairs = 0;
    if (size < 0x30) return false;
    uint8_t head[0x30];
    if (!read(0, head, sizeof(head))) return false;
    m_data.assign(head, head + sizeof(head));   // rd() works on the header
    bool totk = format == "totk_progress";
    uint64_t start;
    m_le = true;
    if (totk) {
        if (rd(0) != 0x01020304u) return false;
        start = 0x28;
    } else {
        if (rd(4) != 0xFFFFFFFFu) return false;
        if (rd(0) >= 0x01000000u) m_le = false;
        start = 0x0C;
    }
    m_data.clear();
    const size_t CHUNK = 64 * 1024;   // multiple of 8: pairs never straddle two chunks
    std::vector<uint8_t> buf(CHUNK);
    auto u32 = [&](const uint8_t* p) -> uint32_t {
        return m_le ? (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24)
                    : ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
    };
    for (uint64_t o = start; o + 8 <= size; o += CHUNK) {
        size_t len = (size_t)std::min<uint64_t>(CHUNK, (size - o) & ~(uint64_t)7);
        if (len == 0) break;
        if (!read(o, buf.data(), len)) return false;
        for (size_t i = 0; i + 8 <= len; i += 8) {
            uint32_t h = u32(&buf[i]);
            if (totk && h == 0xa3db7114u) return true;   // MetaData.SaveTypeHash: end of the simple values
            m_pairs++;
            if (wanted.count(h)) m_index.emplace(h, u32(&buf[i + 4]));   // keeps the first occurrence
        }
    }
    return totk ? m_pairs > 0 : true;
}

// ---------------------------------------------------------------- definitions
static std::string jstr(cJSON* o, const char* k, const char* def = "") {
    cJSON* v = cJSON_GetObjectItemCaseSensitive(o, k);
    return cJSON_IsString(v) ? std::string(v->valuestring) : std::string(def);
}
static double jnum(cJSON* o, const char* k, double def) {
    cJSON* v = cJSON_GetObjectItemCaseSensitive(o, k);
    return cJSON_IsNumber(v) ? v->valuedouble : def;
}
static bool jbool(cJSON* o, const char* k, bool def) {
    cJSON* v = cJSON_GetObjectItemCaseSensitive(o, k);
    return cJSON_IsBool(v) ? cJSON_IsTrue(v) : def;
}

typedef uint32_t (*HashFn)(const std::string&);

static uint32_t parseHashOrName(const std::string& s, HashFn fn) {
    if (s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) return (uint32_t)strtoul(s.c_str(), nullptr, 16);
    return fn(s);
}

static bool parseRule(cJSON* r, Rule& rule, std::string& err, HashFn fn) {
    std::string t = jstr(r, "type");
    if (t == "flag" || t == "value") rule.type = RuleType::Flag;
    else if (t == "count") rule.type = RuleType::Count;
    else if (t == "sum") rule.type = RuleType::Sum;
    else if (t == "playtime_hours") rule.type = RuleType::PlaytimeHours;
    else if (t == "launches") rule.type = RuleType::Launches;
    else if (t == "games_played") rule.type = RuleType::GamesPlayed;
    else if (t == "total_hours") rule.type = RuleType::TotalHours;
    else if (t == "unlocked_total") rule.type = RuleType::UnlockedTotal;
    else if (t == "days_played") rule.type = RuleType::DaysPlayed;
    else if (t == "streak_days") rule.type = RuleType::StreakDays;
    else if (t == "comeback_days") rule.type = RuleType::ComebackDays;
    else if (t == "screenshots") rule.type = RuleType::Screenshots;
    else if (t == "videos") rule.type = RuleType::Videos;
    else if (t == "days_total") rule.type = RuleType::DaysTotal;
    else if (t == "streak_total") rule.type = RuleType::StreakTotal;
    else if (t == "captures_total") rule.type = RuleType::CapturesTotal;
    else if (t == "memory") {
        // live only: the background module reads the game's memory; the app shows the unlocks it stored
        rule.type = RuleType::Memory;
        if (!mem::parseMemRule(r, rule.mem, err)) return false;
        rule.target = rule.mem.all[0].target;
        rule.maxSane = rule.mem.all[0].max;
        rule.showProgress = jbool(r, "show_progress", false);   // the app never sees the live value
        return true;
    }
    else { err = "unknown rule type '" + t + "'"; return false; }

    std::string single = jstr(r, "name");
    if (single.empty()) single = jstr(r, "hash");
    if (!single.empty()) rule.hashes.push_back(parseHashOrName(single, fn));
    cJSON* names = cJSON_GetObjectItemCaseSensitive(r, "names");
    if (cJSON_IsArray(names)) {
        cJSON* n;
        cJSON_ArrayForEach(n, names) if (cJSON_IsString(n)) rule.hashes.push_back(parseHashOrName(n->valuestring, fn));
    }
    std::string pattern = jstr(r, "pattern");   // e.g. "Clear_Dungeon%03d"
    if (!pattern.empty()) {
        int from = (int)jnum(r, "from", 0), to = (int)jnum(r, "to", -1);
        for (int i = from; i <= to; i++) {
            char buf[128];
            snprintf(buf, sizeof(buf), pattern.c_str(), i);
            rule.hashes.push_back(fn(buf));
        }
    }
    cJSON* eq = cJSON_GetObjectItemCaseSensitive(r, "equals");
    if (cJSON_IsString(eq)) { rule.hasEquals = true; rule.equals = parseHashOrName(eq->valuestring, fn); rule.hasEqualsStr = true; rule.equalsStr = eq->valuestring; }
    else if (cJSON_IsNumber(eq)) {
        rule.hasEquals = true; rule.equals = (uint32_t)eq->valuedouble;
        char nb[64]; snprintf(nb, sizeof(nb), "%.17g", eq->valuedouble);
        rule.hasEqualsStr = true; rule.equalsStr = nb;
    } else if (cJSON_IsBool(eq)) { rule.hasEqualsStr = true; rule.equalsStr = cJSON_IsTrue(eq) ? "true" : "false"; }
    std::string path = jstr(r, "path");
    if (!path.empty()) rule.paths.push_back(path);
    cJSON* paths = cJSON_GetObjectItemCaseSensitive(r, "paths");
    if (cJSON_IsArray(paths)) { cJSON* pp; cJSON_ArrayForEach(pp, paths) if (cJSON_IsString(pp)) rule.paths.push_back(pp->valuestring); }
    rule.isFloat = jbool(r, "float", false);
    rule.target = jnum(r, "target", 1);
    rule.divisor = jnum(r, "divisor", 1);
    if (rule.divisor <= 0) rule.divisor = 1;
    rule.showProgress = jbool(r, "show_progress", rule.target > 1);
    auto parseOff = [](cJSON* v) -> uint32_t {
        if (cJSON_IsNumber(v)) return (uint32_t)v->valuedouble;
        if (cJSON_IsString(v)) return (uint32_t)strtoul(v->valuestring, nullptr, 0);
        return 0;
    };
    cJSON* off = cJSON_GetObjectItemCaseSensitive(r, "offset");
    if (off) rule.offsets.push_back(parseOff(off));
    cJSON* offs = cJSON_GetObjectItemCaseSensitive(r, "offsets");
    if (cJSON_IsArray(offs)) { cJSON* o; cJSON_ArrayForEach(o, offs) rule.offsets.push_back(parseOff(o)); }
    rule.size = (int)jnum(r, "size", 4);
    if (rule.size != 1 && rule.size != 2 && rule.size != 4) rule.size = 4;
    rule.maxSane = jnum(r, "max", 0);
    cJSON* mask = cJSON_GetObjectItemCaseSensitive(r, "mask");
    if (mask) rule.mask = parseOff(mask);
    rule.bits = jbool(r, "bits", false);
    cJSON* masks = cJSON_GetObjectItemCaseSensitive(r, "masks");
    if (cJSON_IsArray(masks)) { cJSON* m; cJSON_ArrayForEach(m, masks) rule.masks.push_back(parseOff(m)); }
    cJSON* needs = cJSON_GetObjectItemCaseSensitive(r, "needs");
    if (cJSON_IsObject(needs)) {
        rule.hasNeeds = true;
        rule.needsOffset = parseOff(cJSON_GetObjectItemCaseSensitive(needs, "offset"));
        rule.needsSize = (int)jnum(needs, "size", 4);
        if (rule.needsSize != 1 && rule.needsSize != 2 && rule.needsSize != 4) rule.needsSize = 4;
        rule.needsMin = jnum(needs, "min", 1);
    }
    rule.file = jstr(r, "file");
    bool saveRule = rule.type == RuleType::Flag || rule.type == RuleType::Count || rule.type == RuleType::Sum;
    if (saveRule && rule.hashes.empty() && rule.offsets.empty() && rule.paths.empty()) { err = "rule needs name, hash, names, pattern, offset(s) or path(s)"; return false; }
    cJSON* reqs = cJSON_GetObjectItemCaseSensitive(r, "requires");
    if (reqs) {
        if (!cJSON_IsArray(reqs) || rule.paths.empty()) { err = "\"requires\" is a list of conditions for path rules"; return false; }
        cJSON* q;
        cJSON_ArrayForEach(q, reqs) {
            Rule::Require c;
            c.path = jstr(q, "path");
            cJSON* mn = cJSON_GetObjectItemCaseSensitive(q, "min");
            cJSON* bl = cJSON_GetObjectItemCaseSensitive(q, "below");
            if (cJSON_IsNumber(mn)) { c.hasMin = true; c.min = mn->valuedouble; }
            if (cJSON_IsNumber(bl)) { c.hasBelow = true; c.below = bl->valuedouble; }
            if (c.path.empty() || (!c.hasMin && !c.hasBelow)) { err = "each \"requires\" condition needs a path and min and/or below"; return false; }
            rule.reqs.push_back(c);
        }
    }
    return true;
}

static bool parseAchList(cJSON* arr, std::vector<Achievement>& out, std::string& err, HashFn fn = crc32str) {
    if (!cJSON_IsArray(arr)) return true;
    cJSON* a;
    cJSON_ArrayForEach(a, arr) {
        Achievement ach;
        ach.id = jstr(a, "id");
        ach.name = jstr(a, "name");
        ach.desc = jstr(a, "desc");
        ach.points = (int)jnum(a, "points", 10);
        ach.hidden = jbool(a, "hidden", false);
        ach.tier = jstr(a, "tier");
        cJSON* r = cJSON_GetObjectItemCaseSensitive(a, "rule");
        std::string e;
        if (ach.id.empty() || !cJSON_IsObject(r) || !parseRule(r, ach.rule, e, fn)) {
            err += "achievement '" + ach.id + "': " + (e.empty() ? "missing id or rule" : e) + "\n";
            continue;
        }
        out.push_back(ach);
    }
    return true;
}

static cJSON* loadJson(const std::string& path) {
    std::vector<uint8_t> buf;
    if (!readFile(path, buf)) return nullptr;
    buf.push_back(0);
    return cJSON_Parse((const char*)buf.data());
}

static bool gameDefFromJson(cJSON* root, GameDef& d, std::string& err) {
    d = GameDef();
    d.id = strtoull(jstr(root, "title_id").c_str(), nullptr, 16);
    d.name = jstr(root, "name");
    d.reader = jstr(root, "reader");
    d.magic = jstr(root, "magic");
    d.xorKey = jstr(root, "xor_key");
    d.keyFile = jstr(root, "key_file");
    d.fileSize = (uint64_t)jnum(root, "file_size", 0);
    d.closeScan = jbool(root, "close_scan", true);
    d.liveSave = jbool(root, "live_save", d.closeScan);   // same reasons to be off: wrong offsets...
    cJSON* sf = cJSON_GetObjectItemCaseSensitive(root, "save_files");
    cJSON* s;
    if (cJSON_IsArray(sf)) cJSON_ArrayForEach(s, sf) if (cJSON_IsString(s)) d.saveFiles.push_back(s->valuestring);
    // "slots": { "<save file>": { "base", "stride", "count", "magic", "check": { "offset", "size", "min", "max" } } }
    auto num = [](cJSON* o, const char* k, double def) -> double {
        cJSON* v = cJSON_GetObjectItemCaseSensitive(o, k);
        if (cJSON_IsNumber(v)) return v->valuedouble;
        if (cJSON_IsString(v)) return (double)strtoull(v->valuestring, nullptr, 0);
        return def;
    };
    cJSON* slots = cJSON_GetObjectItemCaseSensitive(root, "slots");
    if (cJSON_IsObject(slots)) {
        cJSON_ArrayForEach(s, slots) {
            if (!cJSON_IsObject(s) || !s->string) continue;
            SlotLayout L;
            L.base = (uint64_t)num(s, "base", 0);
            L.stride = (uint64_t)num(s, "stride", 0);
            L.count = (int)num(s, "count", 0);
            L.magic = jstr(s, "magic");
            cJSON* c = cJSON_GetObjectItemCaseSensitive(s, "check");
            if (cJSON_IsObject(c)) {
                L.hasCheck = true;
                L.checkOffset = (uint32_t)num(c, "offset", 0);
                L.checkSize = (int)num(c, "size", 4);
                if (L.checkSize != 1 && L.checkSize != 2 && L.checkSize != 4) L.checkSize = 4;
                L.checkMin = num(c, "min", 1);
                L.checkMax = num(c, "max", 0);
            }
            if (L.stride == 0 || L.count <= 0) { err += std::string("slots '") + s->string + "': needs stride and count\n"; continue; }
            d.slots[s->string] = L;
        }
    }
    HashFn fn = d.reader == "totk_progress" ? murmur3str : crc32str;
    parseAchList(cJSON_GetObjectItemCaseSensitive(root, "achievements"), d.achs, err, fn);
    if (!d.id) { err += "missing title_id\n"; return false; }
    return true;
}

bool parseGameDef(const char* text, GameDef& out, std::string& err) {
    cJSON* root = cJSON_Parse(text);
    if (!root) { err += "invalid JSON\n"; return false; }
    bool ok = gameDefFromJson(root, out, err);
    cJSON_Delete(root);
    return ok;
}

void loadGameDefs(const std::string& dir, std::map<uint64_t, GameDef>& defs, std::string& errors, std::vector<std::string>& loaded) {
    plat::trace("loadGameDefs: scanning " + dir);
    for (const std::string& f : listDir(dir)) {
        if (f.size() < 6 || f.substr(f.size() - 5) != ".json") continue;
        cJSON* root = loadJson(dir + "/" + f);
        if (!root) { errors += f + ": invalid JSON\n"; continue; }
        GameDef d;
        std::string e;
        bool ok = gameDefFromJson(root, d, e);
        cJSON_Delete(root);
        if (!e.empty()) errors += f + ": " + e;
        if (ok) { loaded.push_back(dir + "/" + f + " (" + std::to_string(d.achs.size()) + " achievements)"); defs[d.id] = std::move(d); plat::trace("loadGameDefs: loaded " + f + " (" + std::to_string(d.achs.size()) + " achievements) id=" + std::to_string(d.id)); }  // later folders override earlier ones
    }
}

void applyGameDef(Game& g, const GameDef& d) {
    g.hasDefinition = true;
    g.reader = d.reader;
    g.fileSize = d.fileSize;
    g.magic = d.magic;
    g.xorKey = d.xorKey;
    g.keyFile = d.keyFile;
    g.saveFiles = d.saveFiles;
    g.slots = d.slots;
    g.achs = d.achs;
}

static void universalFromJson(cJSON* root, std::vector<Achievement>& perGame, std::vector<Achievement>& global, std::string& errors) {
    perGame.clear();
    global.clear();
    std::string e;
    parseAchList(cJSON_GetObjectItemCaseSensitive(root, "per_game"), perGame, e);
    parseAchList(cJSON_GetObjectItemCaseSensitive(root, "global"), global, e);
    if (!e.empty()) errors += "universal.json: " + e;
}

void loadUniversal(const std::string& path, std::vector<Achievement>& perGame, std::vector<Achievement>& global, std::string& errors) {
    cJSON* root = loadJson(path);
    if (!root) return;
    universalFromJson(root, perGame, global, errors);
    cJSON_Delete(root);
}

bool parseUniversal(const char* text, std::vector<Achievement>& perGame, std::vector<Achievement>& global, std::string& errors) {
    cJSON* root = text ? cJSON_Parse(text) : nullptr;
    if (!root) return false;
    universalFromJson(root, perGame, global, errors);
    cJSON_Delete(root);
    return true;
}

std::vector<const Achievement*> playStatsMet(const std::vector<Achievement>& achs, double hours, double launches,
                                             const std::set<std::string>& done) {
    std::vector<const Achievement*> out;
    for (const Achievement& a : achs) {
        if (!isPlayStatsRule(a.rule.type) || done.count(a.id)) continue;
        double v = a.rule.type == RuleType::PlaytimeHours ? hours : launches;
        if (v + 1e-9 >= a.rule.target) out.push_back(&a);
    }
    return out;
}

// ---------------------------------------------------------------- evaluation
static double ruleValueOnSave(const Rule& r, const GamedataSave& s) {
    double total = 0;
    for (uint32_t h : r.hashes) {
        uint32_t raw;
        if (!s.get(h, raw)) continue;
        double v;
        if (r.isFloat) { float f; memcpy(&f, &raw, 4); v = f; }
        else v = (double)(int32_t)raw;
        bool hit = r.hasEquals ? raw == r.equals : raw != 0;
        if (r.type == RuleType::Count) total += hit ? 1 : 0;
        else if (r.type == RuleType::Sum) total += v;
        else return r.hasEquals ? (hit ? 1 : 0) : v;   // Flag: single value
    }
    return total;
}

static std::string fmtd(double v) {
    char b[32];
    if (v == (long long)v) snprintf(b, sizeof(b), "%lld", (long long)v);
    else snprintf(b, sizeof(b), "%.2f", v);
    return b;
}

// Fixed-offset little-endian saves (Smash Ultimate system_data.bin, MK8D userdata.dat).
static void evaluateBinary(Game& g, SaveSource& src) {
    if (!src.open(g.id)) {
        g.debug.push_back("Save " + src.lastError());
        g.saveStatus = SaveStatus::NoSave;
        return;
    }
    g.debug.push_back("Save mounted (read-only).");
    // Expand glob patterns in save_files against available files
    std::vector<std::string> expandedFiles = expandSaveFiles(g, src);
    if (expandedFiles.empty()) {
        src.close();
        g.saveStatus = SaveStatus::NoSave;
        return;
    }
    const bool stream = src.streaming();
    // every recognised file (save slots): each achievement takes its best value over them, like the tree readers
    // A "slots" file gives one BinFile per valid slot: offsets are relative to `base`, limited to the slot's size.
    struct BinFile { std::string name, file; uint64_t base, size; int buf; };   // buf: index in bufs (app only)
    std::vector<std::vector<uint8_t>> bufs;   // whole files (app only), shared by their slots
    std::vector<BinFile> usable;
    for (const std::string& f : expandedFiles) {
        std::vector<uint8_t> buf;
        uint64_t size = 0;
        if (stream) {
            if (!src.fileSize(f, size)) { g.debug.push_back("  " + f + ": not present"); continue; }
            if (!g.magic.empty()) {
                buf.resize(g.magic.size());
                if (size < g.magic.size() || !src.readAt(f, 0, buf.data(), buf.size())) buf.clear();
            }
        } else {
            if (!src.readAll(f, buf)) { g.debug.push_back("  " + f + ": not present"); continue; }
            size = buf.size();
        }
        std::string why;
        if (g.fileSize && size != g.fileSize)
            why = "size " + std::to_string(size) + ", expected " + std::to_string(g.fileSize) + " (other game version?)";
        else if (!g.magic.empty() && (buf.size() < g.magic.size() || memcmp(buf.data(), g.magic.data(), g.magic.size()) != 0))
            why = "header is not '" + g.magic + "'";
        if (!why.empty()) { g.debug.push_back("  " + f + ": " + why + " -> NOT RECOGNISED"); continue; }
        int bi = -1;
        if (!stream) { bufs.push_back(std::move(buf)); bi = (int)bufs.size() - 1; }
        auto layout = g.slots.find(f);
        if (layout == g.slots.end()) {
            g.debug.push_back("  " + f + ": " + std::to_string(size) + " bytes -> OK");
            usable.push_back(BinFile{f, f, 0, size, bi});
            continue;
        }
        const SlotLayout& L = layout->second;
        int found = 0;
        for (int i = 0; i < L.count; i++) {
            uint64_t start = L.base + (uint64_t)i * L.stride;
            if (start >= size) break;
            uint64_t len = std::min<uint64_t>(L.stride, size - start);
            auto readSlot = [&](uint32_t off, void* out, size_t n) {
                if ((uint64_t)off + n > len) return false;
                if (stream) return src.readAt(f, start + off, out, n);
                memcpy(out, &bufs[bi][start + off], n);
                return true;
            };
            if (!L.magic.empty()) {
                std::string m(L.magic.size(), '\0');
                if (!readSlot(0, &m[0], m.size()) || m != L.magic) continue;
            }
            if (L.hasCheck) {
                uint8_t b[4] = {0, 0, 0, 0};
                if (!readSlot(L.checkOffset, b, L.checkSize)) continue;
                uint32_t v = 0;
                for (int k = 0; k < L.checkSize; k++) v |= (uint32_t)b[k] << (8 * k);
                if (v < L.checkMin || (L.checkMax > 0 && v > L.checkMax)) continue;
            }
            usable.push_back(BinFile{f + " slot " + std::to_string(i), f, start, len, bi});
            found++;
        }
        g.debug.push_back("  " + f + ": " + std::to_string(size) + " bytes, " + std::to_string(found) + " save slot(s) -> " +
                          (found ? "OK" : "NONE"));
    }
    if (usable.empty()) {
        src.close();
        g.saveStatus = SaveStatus::Unreadable;
        g.debug.push_back("No usable save file: nothing is unlocked from the save (safety).");
        return;
    }
    g.saveStatus = SaveStatus::Ok;
    g.debug.push_back("");
    g.debug.push_back("Achievement values:");
    // File (slot) by file, every achievement on it: each slot is read once. Streaming (live module): a slot that
    // fits in memory is read in one piece, instead of one read per value spread over a big file (Kingdom Hearts:
    // ~100 slots in 18 MB, which missed the save image cache on almost every value).
    struct Acc { double best = 0; int bestFile = -1; bool anyBad = false, allSkipped = true; std::string skipNote; };
    std::vector<Acc> accs(g.achs.size());
    std::vector<uint8_t> slotBuf;
    for (size_t fi = 0; fi < usable.size(); fi++) {
        const BinFile& bf = usable[fi];
        const uint8_t* mem = stream ? nullptr : bufs[bf.buf].data() + bf.base;
        if (stream && g.slots.count(bf.file) && bf.size <= 512 * 1024 &&
            src.memoryAvailable() > bf.size + 128 * 1024) {
            slotBuf.resize((size_t)bf.size);
            if (src.readAt(bf.file, bf.base, slotBuf.data(), slotBuf.size())) mem = slotBuf.data();
        }
        auto readLe = [&](uint32_t off, int size, uint32_t& v) {
            if ((uint64_t)off + size > bf.size) return false;
            uint8_t b[4] = {0, 0, 0, 0};
            if (mem) memcpy(b, mem + off, size);
            else if (!src.readAt(bf.file, bf.base + off, b, size)) return false;
            v = 0;
            for (int i = 0; i < size; i++) v |= (uint32_t)b[i] << (8 * i);
            return true;
        };
        for (size_t ai = 0; ai < g.achs.size(); ai++) {
            const Achievement& a = g.achs[ai];
            RuleType t = a.rule.type;
            if (!isSaveRule(t)) continue;
            if (!a.rule.file.empty() && a.rule.file != bf.file) continue;
            Acc& acc = accs[ai];
            double& best = acc.best;
            int& bestFile = acc.bestFile;
            bool& anyBad = acc.anyBad;
            bool& allSkipped = acc.allSkipped;
            std::string& skipNote = acc.skipNote;
            if (a.rule.hasNeeds) {
                uint32_t nv = 0;
                if (!readLe(a.rule.needsOffset, a.rule.needsSize, nv) || nv < a.rule.needsMin) {
                    skipNote = "not in this save: needs " + fmtd(a.rule.needsMin) + ", has " + std::to_string(nv);
                    continue;
                }
            }
            allSkipped = false;
            double total = 0;
            bool bad = false;
            for (size_t oi = 0; oi < a.rule.offsets.size(); oi++) {
                uint32_t off = a.rule.offsets[oi], v = 0;
                uint32_t mask = oi < a.rule.masks.size() ? a.rule.masks[oi] : a.rule.mask;
                if (!readLe(off, a.rule.size, v)) { bad = true; continue; }
                if (a.rule.maxSane > 0 && v > a.rule.maxSane) { bad = true; continue; }
                if (a.rule.bits) v = (uint32_t)__builtin_popcount(mask ? v & mask : v);
                else if (mask) v = (v & mask) ? 1 : 0;
                if (t == RuleType::Count) total += v ? 1 : 0;
                else total += v;
            }
            if (bad) { anyBad = true; continue; }   // a suspicious value never unlocks anything
            if (bestFile < 0 || total > best) { best = total; bestFile = (int)fi; }
        }
    }
    std::vector<uint8_t>().swap(slotBuf);
    for (size_t ai = 0; ai < g.achs.size(); ai++) {
        Achievement& a = g.achs[ai];
        if (!isSaveRule(a.rule.type)) continue;
        const Acc& acc = accs[ai];
        a.value = acc.best;
        std::string line = "  " + a.id + ": " + fmtd(a.value) + " / " + fmtd(a.rule.target);
        line += a.value + 1e-9 >= a.rule.target ? "  [MET]" : "  [not yet]";
        if (acc.bestFile >= 0 && usable.size() > 1 && acc.best > 0) line += "  in " + usable[acc.bestFile].name;
        if (acc.allSkipped && !acc.skipNote.empty()) line += "  [" + acc.skipNote + "]";
        if (acc.anyBad) line += "  !! value out of range: offset probably moved in a game update";
        g.debug.push_back(line);
    }
    src.close();
}

// ---------------------------------------------------------------- BYML reader (Super Mario Odyssey File*.bin, ...)
// Value of a rule on one document: flag/value -> largest matched value, count -> matched values that
// are truthy (or equal to `equals`), sum -> sum of matched values. `found` = paths that matched something.
// Works for any path-addressed document (BymlDoc, JsonDoc).
template <class Doc>
double treeRuleValue(const Rule& rule, const Doc& doc, size_t& found) {
    double total = 0, best = 0;
    bool any = false;
    found = 0;
    for (const std::string& p : rule.paths) {
        std::vector<BymlValue> vals;
        if (!doc.query(p, vals) || vals.empty()) continue;
        found++;
        for (const BymlValue& v : vals) {
            double x;
            if (rule.hasEqualsStr) {
                BymlValue w = v;
                bool eq;
                if (w.kind == BymlValue::String) eq = w.str == rule.equalsStr;
                else if (rule.equalsStr == "true") eq = w.num == 1;
                else if (rule.equalsStr == "false") eq = w.num == 0;
                else eq = w.num == strtod(rule.equalsStr.c_str(), nullptr);
                x = eq ? 1 : 0;
            } else {
                x = v.kind == BymlValue::String ? (v.str.empty() ? 0 : 1) : v.num;
            }
            if (rule.type == RuleType::Count) total += (rule.hasEqualsStr ? x : (v.truthy() ? 1 : 0));
            else if (rule.type == RuleType::Sum) total += x;
            else if (!any || x > best) best = x;
            any = true;
        }
    }
    return rule.type == RuleType::Flag ? best : total;
}

// First "requires" condition that fails on this document (nullptr: all hold). Value = largest at the path, missing = 0.
template <class Doc>
const Rule::Require* failedRequire(const Rule& rule, const Doc& doc) {
    for (const Rule::Require& c : rule.reqs) {
        std::vector<BymlValue> vals;
        double v = 0;
        bool any = false;
        if (doc.query(c.path, vals))
            for (const BymlValue& w : vals) {
                double x = w.kind == BymlValue::String ? (w.str.empty() ? 0 : 1) : w.num;
                if (!any || x > v) v = x;
                any = true;
            }
        if ((c.hasMin && v < c.min) || (c.hasBelow && !(v < c.below))) return &c;
    }
    return nullptr;
}

static std::string describeDoc(const BymlDoc& d) {
    if (d.streamed()) return "BYML v" + std::to_string(d.version()) + (d.bigEndian() ? " BE" : " LE") + " (read in pages, " + std::to_string(d.pageReads()) + " page reads)";
    char info[64];
    snprintf(info, sizeof(info), "BYML v%d %s at 0x%zX", d.version(), d.bigEndian() ? "BE" : "LE", d.base());
    return info;
}
static std::string describeDoc(const JsonDoc& d) { return "JSON, " + std::to_string(d.topLevelCount()) + " top-level entries"; }
static std::string describeDoc(const GvasDoc& d) {
    return "GVAS " + d.info.summary + (d.info.skipped ? ", " + std::to_string(d.info.skipped) + " value(s) not decoded" : "");
}
static std::string describeDoc(const NrbfDoc& d) { return "NRBF, " + d.info.summary; }
static std::string describeDoc(const SgbDoc& d) { return d.info.summary; }
static std::string describeDoc(const DeltaruneDoc& d) { return d.info.summary; }
static std::string describeDoc(const TheatrhythmDoc& d) { return d.info.summary; }
static std::string describeDoc(const RpgMakerDoc& d) { return d.info.summary; }
static std::string describeDoc(const GameMakerDoc& d) { return d.info.summary; }
static std::string describeDoc(const Es3Doc& d) { return d.info.summary; }

// Rough peak memory of a parsed document per byte of file (BymlDoc keeps the file; the others build
// a cJSON tree, ~10 bytes of tree per byte of text, more for dense binary formats).
static size_t memoryFactor(const BymlDoc*) { return 1; }
static size_t memoryFactor(const JsonDoc*) { return 12; }
static size_t memoryFactor(const GvasDoc*) { return 16; }
static size_t memoryFactor(const NrbfDoc*) { return 16; }
static size_t memoryFactor(const SgbDoc*) { return 160; }   // LZ4 (x4..x40) then a Lua state tree
static size_t memoryFactor(const DeltaruneDoc*) { return 3; }   // parsed JSON text (~1x) + a small tree (flags kept sparse)
static size_t memoryFactor(const RpgMakerDoc*) { return 48; }   // LZString / zlib (x3..x10) then a JSON tree
static size_t memoryFactor(const GameMakerDoc*) { return 16; }
static size_t memoryFactor(const TheatrhythmDoc*) { return 4; }   // pre-check only: the reader checks its real need after decrypting
static size_t memoryFactor(const Es3Doc*) { return 14; }   // decrypted copy + JSON tree
// (live module: only the rule values are built, ~2.3 MB peak for musicBackup.inf instead of ~11 MB)

// Password of an encrypted save ("key_file"), given to the readers that need one.
static std::string g_keyDir;
static std::vector<std::string> g_metaDirs;
void setSaveKeyDir(const std::string& dir) { g_keyDir = dir; }
void setSaveKeySearchDirs(const std::vector<std::string>& dirs) { g_metaDirs = dirs; }
static GameFileOpener g_gameReader;
void setSaveKeyGameReader(GameFileOpener fn) { g_gameReader = std::move(fn); }
static std::set<uint64_t> g_keySearched;   // live module: each game's files are searched once per boot

// No password file yet -> read the game's global-metadata.dat from the installed game, else from a dump (nxdumptool,
// or copied to the keys folder), find the password in it with one of the save files, and save it as the key file.
// Easy Save 3 games ("es3"): same, with the game's resources.assets (it holds the ES3Defaults settings).
// Game files are read in pieces, so the live module (small heap) does it too, as soon as the game closes:
// nothing to dump, nothing to do in the app. The module only searches Easy Save 3 games (a THEATRHYTHM save needs
// ~11 MB to confirm a password) and each game once per boot.
static std::string findKeyFromGame(Game& g, SaveSource& src, const std::string& keyPath) {
    const bool es3 = g.reader == "es3";
    if (g.reader != "theatrhythm" && !es3) return "";
    if (src.streaming()) {
        if (!es3 || !g_keySearched.insert(g.id).second) return "";
    }
    const char* fileName = es3 ? "resources.assets" : "global-metadata.dat";
    std::vector<uint8_t> save;
    for (const std::string& f : g.saveFiles) {
        if (src.streaming()) {   // module: only a small save is read whole
            uint64_t sz = 0;
            if (!src.fileSize(f, sz) || sz > (2u << 20)) continue;
        }
        if (src.readAll(f, save)) break;
    }
    if (save.empty()) return "";
    auto tryFile = [&](const std::string& label, const ByteReader& rd, uint64_t size) -> std::string {
        std::string pw;
        int idx = -1;
        bool found = es3 ? es3FindPasswordIn(rd, size, save.data(), save.size(), pw)
                         : theatrhythmFindPasswordIn(rd, size, save.data(), save.size(), pw, &idx);
        if (!found) {
            g.debug.push_back("Password search: " + label + " -> no string decrypts this save (other game or version?)");
            return "";
        }
        makeDirs(g_keyDir);
        bool saved = writeFile(keyPath, pw);
        g.debug.push_back("Password found in " + label + (idx >= 0 ? " (string #" + std::to_string(idx) + ")" : std::string()) +
                          (saved ? ", saved to " + keyPath : ", but " + keyPath + " could not be written"));
        return pw;
    };
    // 1. the installed game itself: nothing to dump
    if (g_gameReader) {
        std::string rel = es3 ? "Data/resources.assets" : "Data/Managed/Metadata/global-metadata.dat", why;
        GameFile gf;
        if (g_gameReader(g.id, rel, gf, why)) {
            std::string pw = tryFile("the installed game (" + rel + ", " + std::to_string(gf.size) + " bytes)", gf.read, gf.size);
            if (gf.close) gf.close();
            if (!pw.empty()) return pw;
        } else {
            g.debug.push_back("Password search: can't read " + rel + " from the installed game (" + why + ")");
        }
    }
    // 2. a dump (nxdumptool output, or the file copied to the keys folder)
    std::vector<std::string> metas;
    for (const std::string& root : g_metaDirs) findFilesNamed(root, fileName, metas);
    for (const std::string& m : metas) {
        FILE* fp = fopen(m.c_str(), "rb");
        if (!fp) continue;
        fseek(fp, 0, SEEK_END);
        long sz = ftell(fp);
        ByteReader rd = [fp](uint64_t off, void* buf, size_t len) {
            return fseek(fp, (long)off, SEEK_SET) == 0 && fread(buf, 1, len, fp) == len;
        };
        std::string pw = sz > 0 ? tryFile(m, rd, (uint64_t)sz) : "";
        fclose(fp);
        if (!pw.empty()) return pw;
    }
    return "";
}
template <class Doc> static void giveKey(Doc&, const std::string&) {}
static void giveKey(TheatrhythmDoc& d, const std::string& k) { d.password = k; }
static void giveKey(Es3Doc& d, const std::string& k) { d.password = k; }
// Live module (small heap): readers that can, build only what the rule paths reach, within `budget` bytes.
template <class Doc> static void givePruning(Doc&, const std::vector<std::string>&, size_t) {}
static void givePruning(TheatrhythmDoc& d, const std::vector<std::string>& paths, size_t budget) { d.keepPaths = paths; d.memoryBudget = budget; }
// Live module: readers that read a file in pieces and keep only the rule values, so any save size fits.
// The others read the whole file; when it doesn't fit, the module heap is grown for it (SaveSource::reserveMemory).
typedef std::function<bool(uint64_t, void*, size_t)> ReadFn;
template <class Doc> static bool readsInPieces(const Doc*) { return false; }
static bool readsInPieces(const SgbDoc*) { return true; }
static bool readsInPieces(const BymlDoc*) { return true; }
static bool readsInPieces(const JsonDoc*) { return true; }   // only plain JSON (GVAS, NRBF... derive from JsonDoc)
template <class Doc> static bool parseInPieces(Doc&, const ReadFn&, uint64_t, const std::vector<std::string>&, size_t) { return false; }
static bool parseInPieces(SgbDoc& d, const ReadFn& rd, uint64_t size, const std::vector<std::string>& paths, size_t avail) {
    size_t budget = avail > 160 * 1024 ? avail - 160 * 1024 : 1;   // the reader itself takes ~100 KB
    return d.parseStream(rd, size, paths, budget);
}
// Plain JSON (Hollow Knight, Unity games...): read 16 KB at a time, only the rule values are built.
static bool parseInPieces(JsonDoc& d, const ReadFn& rd, uint64_t size, const std::vector<std::string>& paths, size_t avail) {
    size_t budget = avail > 64 * 1024 ? avail - 64 * 1024 : 1;
    return d.parseStream(rd, size, paths, budget);
}
// BYML (Super Mario Odyssey, ~2 MB per file): offsets everywhere, so the file is read in 16 KB pages as the
// rule paths are walked; every path is walked here once (results kept by the document) to catch read errors.
static bool parseInPieces(BymlDoc& d, const ReadFn& rd, uint64_t size, const std::vector<std::string>& paths, size_t avail) {
    size_t budget = avail > 96 * 1024 ? avail - 96 * 1024 : 1;
    if (!d.parseStream(rd, size, budget)) return false;
    std::vector<BymlValue> v;
    for (const std::string& p : paths) { v.clear(); d.query(p, v); }
    if (d.readFailed()) { d.error = "read error"; return false; }
    return true;
}

// Best value of each achievement over the save files (several slots), shared by every reader.
// Files are read and evaluated one at a time, so only one document is in memory.
struct BestValues {
    std::vector<double> best;
    std::vector<int> bestFile;     // -1 = no usable file yet
    std::vector<size_t> foundMax;  // paths / hashes found in the best-covered file
    std::vector<std::string> files;
    void init(size_t n) { best.assign(n, 0); bestFile.assign(n, -1); foundMax.assign(n, 0); files.clear(); }
    void add(size_t i, double v, size_t found) {
        if (bestFile[i] < 0 || v > best[i]) { best[i] = v; bestFile[i] = (int)files.size() - 1; }
        if (found > foundMax[i]) foundMax[i] = found;
    }
};

static void reportValues(Game& g, const BestValues& bv, const char* header, const char* fileLabel, bool paths) {
    g.debug.push_back(std::to_string(bv.files.size()) + " usable save file(s).");
    g.debug.push_back("");
    g.debug.push_back(header);
    for (size_t i = 0; i < g.achs.size(); i++) {
        Achievement& a = g.achs[i];
        if (!isSaveRule(a.rule.type)) continue;
        a.value = bv.best[i];
        std::string line = "  " + a.id + ": " + fmtd(a.value) + " / " + fmtd(a.rule.target);
        line += a.value + 1e-9 >= a.rule.target ? "  [MET]" : "  [not yet]";
        if (bv.bestFile[i] >= 0 && bv.files.size() > 1) line += std::string("  ") + fileLabel + bv.files[bv.bestFile[i]];
        size_t want = paths ? a.rule.paths.size() : a.rule.hashes.size();
        if ((paths ? !bv.files.empty() : true) && bv.foundMax[i] < want)
            line += "  !! " + std::to_string(want - bv.foundMax[i]) + "/" + std::to_string(want) +
                    (paths ? " path(s) not found" : " flag(s) missing in save");
        g.debug.push_back(line);
    }
}

// Expands glob patterns in g.saveFiles against the actual available save files.
static std::vector<std::string> expandSaveFiles(Game& g, SaveSource& src) {
    std::vector<std::pair<std::string, uint64_t>> available;
    src.listSaveFiles(available);
    std::vector<std::string> availablePaths;
    availablePaths.reserve(available.size());
    for (const auto& p : available) availablePaths.push_back(p.first);
    std::vector<std::string> expanded = expandGlobs(g.saveFiles, availablePaths);
    if (expanded.empty()) {
        g.debug.push_back("No save files matched (available: " + std::to_string(availablePaths.size()) + ")");
    }
    return expanded;
}

template <class Doc>
static void evaluateTree(Game& g, SaveSource& src) {
    if (!src.open(g.id)) {
        g.debug.push_back("Save " + src.lastError());
        g.saveStatus = SaveStatus::NoSave;
        return;
    }
    g.debug.push_back("Save mounted (read-only).");
    // Expand glob patterns in save_files against available files
    std::vector<std::string> expandedFiles = expandSaveFiles(g, src);
    if (expandedFiles.empty()) {
        src.close();
        g.saveStatus = SaveStatus::NoSave;
        return;
    }
    std::string key;
    if (!g.keyFile.empty()) {   // encrypted save: the password is never shipped, the player provides it
        std::string kp = (g_keyDir.empty() ? std::string("keys") : g_keyDir) + "/" + g.keyFile;
        std::vector<uint8_t> kb;
        if (!g_keyDir.empty() && readFile(kp, kb)) key.assign(kb.begin(), kb.end());
        auto blank = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == 0; };
        while (!key.empty() && blank(key.back())) key.pop_back();
        size_t lead = 0;
        while (lead < key.size() && blank(key[lead])) lead++;
        key = key.substr(lead);
        if (key.empty() && !g_keyDir.empty()) key = findKeyFromGame(g, src, kp);
        if (key.empty()) {
            src.close();
            g.saveStatus = SaveStatus::NeedsKey;
            const char* gameFile = g.reader == "es3" ? "Data/resources.assets" : "Data/Managed/Metadata/global-metadata.dat";
            g.debug.push_back("Encrypted save: password file " + kp + " is missing or empty. Save skipped.");
            if (g.reader == "es3")
                g.debug.push_back("  The live module (0.16.0+) looks for it in the installed game by itself: close the game once, then reopen TrophyNX.");
            g.debug.push_back(std::string("  Else, on the Switch: dump the game's RomFS file ") + gameFile + " with nxdumptool,");
            g.debug.push_back("  then reopen TrophyNX: it finds the password in sdmc:/nxdumptool and writes the key file itself.");
            g.debug.push_back("  With a phone or PC: imp3r1us.github.io/TrophyNX/#key makes " + g.keyFile + " from that file and a save.");
            return;
        }
        g.debug.push_back("Save password: " + kp + " (" + std::to_string(key.size()) + " bytes).");
    }
    BestValues bv;
    bv.init(g.achs.size());
    std::vector<std::string> rulePaths;
    for (const Achievement& a : g.achs) if (isSaveRule(a.rule.type)) {
        rulePaths.insert(rulePaths.end(), a.rule.paths.begin(), a.rule.paths.end());
        for (const Rule::Require& c : a.rule.reqs) rulePaths.push_back(c.path);
    }
    auto use = [&](Doc& d, const std::string& f, uint64_t size) {
        g.debug.push_back("  " + f + ": " + std::to_string(size) + " bytes, " + (g.xorKey.empty() ? "" : "XOR key, ") + describeDoc(d) + " -> OK");
        bv.files.push_back(f);
        for (size_t i = 0; i < g.achs.size(); i++) {
            const Achievement& a = g.achs[i];
            if (!isSaveRule(a.rule.type)) continue;
            size_t found = 0;
            double v = treeRuleValue(a.rule, d, found);
            if (const Rule::Require* c = failedRequire(a.rule, d)) {
                if (v + 1e-9 >= a.rule.target)
                    g.debug.push_back("    " + a.id + ": not counted, requires " + c->path +
                                      (c->hasMin ? " >= " + fmtd(c->min) : "") + (c->hasBelow ? " < " + fmtd(c->below) : ""));
                v = 0;
            }
            bv.add(i, v, found);
        }
    };
    for (const std::string& f : expandedFiles) {
        if (src.streaming() && readsInPieces((const Doc*)nullptr)) {
            uint64_t size = 0;
            if (!src.fileSize(f, size)) { g.debug.push_back("  " + f + ": not present"); continue; }
            const std::string& k = g.xorKey;   // e.g. SIGNALIS: undone as the pieces are read
            ReadFn rd = [&src, &f, &k](uint64_t off, void* buf, size_t len) {
                if (!src.readAt(f, off, buf, len)) return false;
                uint8_t* b = (uint8_t*)buf;
                if (!k.empty()) for (size_t i = 0; i < len; i++) b[i] ^= (uint8_t)k[(off + i) % k.size()];
                return true;
            };
            Doc d;
            bool ok = parseInPieces(d, rd, size, rulePaths, src.memoryAvailable());
            if (!ok && d.error.find("not enough memory") != std::string::npos) {   // the rule values alone don't fit: more heap
                size_t want = std::max<size_t>(src.memoryAvailable() * 2, (size_t)4 << 20);
                if (src.reserveMemory(want)) {
                    g.debug.push_back("  " + f + ": " + d.error + " - memory grown to " + std::to_string(src.memoryAvailable() >> 10) + " KB, read again");
                    d = Doc();
                    ok = parseInPieces(d, rd, size, rulePaths, src.memoryAvailable());
                }
            }
            if (!ok) {
                g.debug.push_back("  " + f + ": " + std::to_string(size) + " bytes -> NOT RECOGNISED (" + d.error + ")");
                continue;
            }
            use(d, f, size);
            continue;
        }
        if (src.streaming()) {   // background module: don't start what can't fit in its heap
            uint64_t size = 0;
            if (!src.fileSize(f, size)) { g.debug.push_back("  " + f + ": not present"); continue; }
            uint64_t need = size * memoryFactor((const Doc*)nullptr) + size + 128 * 1024;
            size_t avail = src.memoryAvailable();
            if (need > avail && need < ((uint64_t)1 << 31) && src.reserveMemory((size_t)need)) {   // any reader: grow the heap for this file
                g.debug.push_back("  " + f + ": " + std::to_string(size) + " bytes, needs ~" + std::to_string(need >> 10) + " KB: memory grown from " +
                                  std::to_string(avail >> 10) + " to " + std::to_string(src.memoryAvailable() >> 10) + " KB");
                avail = src.memoryAvailable();
            }
            if (need > avail) {
                g.debug.push_back("  " + f + ": " + std::to_string(size) + " bytes -> SKIPPED (needs ~" + std::to_string(need >> 10) +
                                  " KB, " + std::to_string(avail >> 10) + " KB free even after trying to grow the memory; the app reads it)");
                continue;
            }
        }
        Doc d;
        size_t size = 0;
        bool ok = false, present = true;
        for (int attempt = 0; attempt < 2; attempt++) {
            std::vector<uint8_t> buf;
            if (!src.readAll(f, buf)) { present = false; break; }
            size = buf.size();
            if (!g.xorKey.empty()) {   // e.g. SIGNALIS: JSON XORed with a fixed phrase
                const std::string& k = g.xorKey;
                for (size_t i = 0; i < buf.size(); i++) buf[i] ^= (uint8_t)k[i % k.size()];
            }
            d = Doc();
            giveKey(d, key);
            if (src.streaming()) givePruning(d, rulePaths, src.memoryAvailable() > size ? src.memoryAvailable() - size : 0);
            ok = d.parse(std::move(buf));
            // the reader found it needs more memory than estimated (any reader): grow the heap once and read again
            if (ok || attempt || !src.streaming() || d.error.find("not enough memory") == std::string::npos) break;
            size_t want = std::max<size_t>(src.memoryAvailable() * 2, (size_t)4 << 20);
            if (!src.reserveMemory(want)) break;
            g.debug.push_back("  " + f + ": " + d.error + " - memory grown to " + std::to_string(src.memoryAvailable() >> 10) + " KB, read again");
        }
        if (!present) { g.debug.push_back("  " + f + ": not present"); continue; }
        if (!ok) {
            g.debug.push_back("  " + f + ": " + std::to_string(size) + " bytes -> NOT RECOGNISED (" + d.error + ")");
            continue;
        }
        use(d, f, size);
    }
    src.close();
    g.saveStatus = bv.files.empty() ? SaveStatus::Unreadable : SaveStatus::Ok;
    reportValues(g, bv, "Achievement values (best file):", "", true);
}

static void evaluateHashSave(Game& g, SaveSource& src) {
    if (!src.open(g.id)) {
        g.debug.push_back("Save " + src.lastError());
        g.saveStatus = SaveStatus::NoSave;
        return;
    }
    g.debug.push_back("Save mounted (read-only).");
    // Expand glob patterns in save_files against available files
    std::vector<std::string> expandedFiles = expandSaveFiles(g, src);
    if (expandedFiles.empty()) {
        src.close();
        g.saveStatus = SaveStatus::NoSave;
        return;
    }
    const bool stream = src.streaming();
    std::unordered_set<uint32_t> wanted;
    if (stream) for (const Achievement& a : g.achs) if (isSaveRule(a.rule.type)) wanted.insert(a.rule.hashes.begin(), a.rule.hashes.end());
    BestValues bv;
    bv.init(g.achs.size());
    for (const std::string& f : expandedFiles) {
        GamedataSave s;
        bool ok;
        uint64_t size = 0;
        if (stream) {
            if (!src.fileSize(f, size)) { g.debug.push_back("  " + f + ": not present"); continue; }
            ok = s.parseStream([&](uint64_t off, uint8_t* b, size_t len) { return src.readAt(f, off, b, len); }, size, g.reader, wanted);
        } else {
            std::vector<uint8_t> buf;
            if (!src.readAll(f, buf)) { g.debug.push_back("  " + f + ": not present"); continue; }
            size = buf.size();
            ok = s.parse(std::move(buf), g.reader);
        }
        if (!ok) {
            g.debug.push_back("  " + f + ": " + std::to_string(size) + " bytes -> NOT RECOGNISED (unknown header)");
            continue;
        }
        g.debug.push_back("  " + f + ": " + std::to_string(size) + " bytes, " + (s.littleEndian() ? "LE" : "BE") + ", " +
                          std::to_string(s.entryCount()) + (stream ? " pairs (streamed)" : " values") + "  -> OK");
        bv.files.push_back(f);
        for (size_t i = 0; i < g.achs.size(); i++) {
            const Achievement& a = g.achs[i];
            if (!isSaveRule(a.rule.type)) continue;
            size_t found = 0;
            uint32_t raw;
            for (uint32_t h : a.rule.hashes) if (s.get(h, raw)) found++;
            bv.add(i, ruleValueOnSave(a.rule, s), found);
        }
    }
    src.close();
    g.saveStatus = bv.files.empty() ? SaveStatus::Unreadable : SaveStatus::Ok;
    reportValues(g, bv, "Achievement values (best slot):", "slot ", false);
}

void evaluateSave(Game& g, SaveSource& src) {
    g.saveStatus = SaveStatus::None;
    if (g.reader.empty()) {
        g.debug.push_back(g.hasDefinition ? "Themed set based on the play log (this game's save format isn't supported yet)."
                                          : "No game-specific definition: play-time achievements only.");
        return;
    }
    g.debug.push_back("Reader: " + g.reader);
    if (g.reader == "binary_le") evaluateBinary(g, src);
    else if (g.reader == "byml") evaluateTree<BymlDoc>(g, src);
    else if (g.reader == "json") evaluateTree<JsonDoc>(g, src);
    else if (g.reader == "gvas") evaluateTree<GvasDoc>(g, src);
    else if (g.reader == "nrbf") evaluateTree<NrbfDoc>(g, src);
    else if (g.reader == "sgb") evaluateTree<SgbDoc>(g, src);
    else if (g.reader == "deltarune") evaluateTree<DeltaruneDoc>(g, src);
    else if (g.reader == "theatrhythm") evaluateTree<TheatrhythmDoc>(g, src);
    else if (g.reader == "es3") evaluateTree<Es3Doc>(g, src);
    else if (g.reader == "rpgmaker") evaluateTree<RpgMakerDoc>(g, src);
    else if (g.reader == "gamemaker") evaluateTree<GameMakerDoc>(g, src);
    else if (g.reader == "gamedata_hash" || g.reader == "totk_progress") evaluateHashSave(g, src);
    else {
        g.debug.push_back("ERROR: unknown reader");
        g.saveStatus = SaveStatus::Unreadable;
    }
}
