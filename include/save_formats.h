#pragma once
// Binary save formats decoded into a JSON tree, then queried with the JSON reader's path language
// (see json_doc.h / byml.h). The trees are identical to the Save Lab's (tools/savelab/formats.js):
//   "gvas" reader: Unreal Engine 4 / 5 SaveGame files (5.4+ complete type names too) (.sav starting with "GVAS")
//   "nrbf" reader: .NET BinaryFormatter streams (Unity games)
//   "sgb" reader: Supergiant Games saves (Hades: "SGB1" header + LZ4 block + luabins Lua state)
//   "deltarune" reader: DELTARUNE deltarune.sav (JSON of GameMaker text files; see deltaruneToJson below)
//   "theatrhythm" reader: THEATRHYTHM FINAL BAR LINE (AES + raw DEFLATE + MessagePack; see theatrhythmToJson below)
// Mapping, in short: properties / class members -> object keys; arrays, sets, List<T>, HashSet<T> -> lists;
// maps and Dictionary<K,V> -> lists of {"Key","Value"}; enums -> number (NRBF) or name (GVAS);
// GUIDs -> 32 hex digits; dates -> ticks; values that cannot be decoded -> null.
#include "json_doc.h"
#include "gamefile.h"
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

struct cJSON;

struct SaveFormatInfo {
    std::string summary;   // e.g. "UE 4.27.2, class /Script/Game.MySave" / "root class SaveData, 37 objects"
    int skipped = 0;       // GVAS: values that could not be decoded (null in the tree)
};

// Repeating XOR keys of known games (same list as KNOWN_XOR_KEYS in tools/savelab/formats.js).
const std::vector<std::string>& knownXorKeys();

bool isGvas(const uint8_t* data, size_t size);
bool isNrbf(const uint8_t* data, size_t size);
// Return a new tree (caller frees with cJSON_Delete) or nullptr with `error` set.
cJSON* gvasToJson(const uint8_t* data, size_t size, std::string& error, SaveFormatInfo* info = nullptr);
cJSON* nrbfToJson(const uint8_t* data, size_t size, std::string& error, SaveFormatInfo* info = nullptr);
// "decode_strings" (any tree reader): a string value holding JSON text or base64 .NET BinaryFormatter data, as a
// tree (caller frees); nullptr when it is just text. Used with JsonDoc::decodeStrings.
cJSON* decodeTreeString(const char* s);
// Hades (Supergiant) "SGB1" saves, version 15/16. Tree = the saved Lua globals (GameState, CurrentRun,
// TextLinesRecord, CodexStatus...), every Lua table as an object (number keys written "1", "2"...),
// plus "_header": {version, location, runs, meta_points, shrine_points, god_mode, hell_mode, map}.
bool isSgb(const uint8_t* data, size_t size);
cJSON* sgbToJson(const uint8_t* data, size_t size, std::string& error, SaveFormatInfo* info = nullptr);
// Live module (small heap): the same tree, read in pieces through `read` (file offset, length) and built only
// where `keepPaths` (rule paths) reach; "_header" is always built. Memory: a 64 KB LZ4 window + 16 KB of file +
// the pruned tree, whatever the save's size. `memoryBudget` > 0: gives up cleanly ("not enough memory") when the
// pruned tree would need more. A node where a path ends, or reached by an index / [Field=value] selector, is kept whole.
typedef std::function<bool(uint64_t offset, void* buf, size_t len)> ReadAtFn;
cJSON* sgbToJsonStream(const ReadAtFn& read, uint64_t size, const std::vector<std::string>& keepPaths, size_t memoryBudget,
                       std::string& error, SaveFormatInfo* info = nullptr);
// DELTARUNE (Switch) "deltarune.sav": a JSON object {file name: file text} written by GameMaker. Tree:
//   files[*]: one object per "filechN_S" text (chapter N, slot S; S >= 3 = the completion save of slot S - 3):
//     name, chapter, slot, completion (0/1), route (chapter 5 "_b" files), truename, char[3], gold, xp, lv, darkzone,
//     hp, maxhp, at, df, mag, guts, charweapon, chararmor1, chararmor2, weaponstyle (party lists, index = character),
//     item, keyitem, weapon, armor, pocketitem (ch2+), lweapon, larmor, lxp, llv, lgold, litem, phone,
//     flags: {"<index>": value} (global.flag, non-zero values only), plot, room, time.
//     Console layout of scr_saveprocess: arrays are GameMaker ds_list_write hex strings.
//   ini: {"dr.ini": {"<section>": {"<key>": value}}, ...} (every *.ini text of the save; numbers as numbers)
//   completed[0..5]: 1 when a completion file of that chapter exists (index = chapter)
//   patch[0..29]: global.flag[2400 + trophy id] in any file (set by tools/deltarune/TrophyNX_trophies.csx)
//   trophy[0..29]: patch[i], or for a few trophies a condition the save shows without the patch (chapter ends:
//     completed[N]; 9 moss eaten (flag 106); 14 armor equipped in a chapter 1 file; 18 flag 325 = 1; 22 flag 1220;
//     27 ThornRing/FreezeRing owned); trophy[0] = all of trophy[1..29].
bool isDeltarune(const uint8_t* data, size_t size);
cJSON* deltaruneToJson(const uint8_t* data, size_t size, std::string& error, SaveFormatInfo* info = nullptr);
// LZ4 block format (no frame). false if the input is malformed or the output would exceed maxOut.
bool lz4BlockDecompress(const uint8_t* in, size_t inSize, std::vector<uint8_t>& out, size_t maxOut);
// Raw DEFLATE (RFC 1951, no zlib header). false (+ error) if malformed or the output would exceed maxOut.
bool inflateRaw(const uint8_t* in, size_t inSize, std::vector<uint8_t>& out, size_t maxOut, std::string* error = nullptr);
// Generic MessagePack -> tree, reusable by any game (same tree as parseMsgpack in tools/savelab/formats.js):
// nil -> null, bool, integers -> number, float32 -> number rounded to 6 decimals, float64, str (cut at NUL),
// bin -> uppercase hex, array -> list, map -> object (integer keys in decimal; nil/true/false keys by name;
// other keys "<float>" "<bin>" "<array>" "<map>" "<ext>"; a repeated key keeps its first place and its last value;
// integer-like keys 0..2^32-2 first in ascending order, like a JavaScript object), ext -1 (timestamp) -> whole
// seconds since 1970, other ext -> "ext:<type>:<HEX>". `used` = bytes read (data may have trailing bytes).
// keepPaths (live module, small heap): only the values these rule paths can reach are built, the rest is skipped
// (array elements become null so indexes stay right; a node where a path ends is kept whole).
cJSON* msgpackToJson(const uint8_t* data, size_t size, std::string& error, size_t* used = nullptr,
                     const std::vector<std::string>* keepPaths = nullptr);
// THEATRHYTHM FINAL BAR LINE backup.inf / musicBackup.inf / proficaBackup.inf:
// [u32 LE length, PS4 only] + 32-byte header q0..q3 + AES-128-CBC (salt q0||q3, iv q2||q1,
// key = PBKDF2-HMAC-SHA1(password, salt, 1000, 16)) of raw DEFLATE of MessagePack. The password is never
// built in: the app reads it from sdmc:/switch/TrophyNX/keys/theatrhythm.txt ("key_file" of the definition).
// Tree = msgpackToJson, with the [Key(n)] records labelled: MusicInfo/MusicRecordDictionary/<id>/
// DifficultyRecordDictionary/<d>/PlayStyleRecordDictionary/<s>/{Highscore, ..., TotalPlayCount, TotalClearCount,
// TotalFullChainClearCount, MaxDamage}, ProficaInfo/MyProfica, ProficaInfo/RivalProficaList[*].
// RPG Maker MV / MZ saves (fileN.rpgsave: LZString base64; fileN.rmmzsave: zlib; plain JSON accepted).
// Tree = the save contents with JsonEx markers removed ({"@a": [..]} -> list, "@"/"@c" dropped, {"@r"} -> null),
// e.g. switches/_data[12], variables/_data[5], party/_gold, party/_items/7, actors/_data[1]/_level,
// system/_battleCount; plus "_header": {encoding: "lzstring"|"zlib"|"json"}.
bool isRpgMaker(const uint8_t* data, size_t size);
cJSON* rpgMakerToJson(const uint8_t* data, size_t size, std::string& error, SaveFormatInfo* info = nullptr);
// GameMaker text saves: INI ({section: {key: value}}, also base64-wrapped) or {"lines": [...]}; quoted values unquoted,
// numbers as numbers, ds_list_write / ds_map_write hex decoded to lists / objects; plus "_header": {format, encoding}.
// isGameMaker: an INI text, a base64 INI, or a text with at least one ds_list / ds_map hex line.
bool isGameMaker(const uint8_t* data, size_t size);
cJSON* gameMakerToJson(const uint8_t* data, size_t size, std::string& error, SaveFormatInfo* info = nullptr);
bool isTheatrhythm(const uint8_t* data, size_t size);   // size check only (the content needs the password)
// Finds the password in the game's own global-metadata.dat (romfs Data/Managed/Metadata, e.g. dumped with nxdumptool):
// tries its string literals against one save file. false if none decrypts it.
bool theatrhythmFindPassword(const uint8_t* meta, size_t metaSize, const uint8_t* save, size_t saveSize, std::string& password, int* index = nullptr);
// Same, reading global-metadata.dat in pieces (header, string literal table, then each string): ~8 bytes per literal in memory.
bool theatrhythmFindPasswordIn(const ByteReader& meta, uint64_t metaSize, const uint8_t* save, size_t saveSize, std::string& password,
                               int* index = nullptr);
cJSON* theatrhythmToJson(const uint8_t* data, size_t size, const std::string& password, std::string& error, SaveFormatInfo* info = nullptr,
                         const std::vector<std::string>* keepPaths = nullptr, size_t memoryBudget = 0);

// Easy Save 3 (Unity asset) with encryption on: 16-byte IV + AES-128-CBC, key = PBKDF2-HMAC-SHA1(password, IV, 100, 16),
// plaintext = ES3 JSON (optionally gzip). Tree = that JSON (like the json reader). The password is the game's ES3
// setting, never built in: the app reads it from sdmc:/switch/TrophyNX/keys/<key_file>.
cJSON* es3ToJson(const uint8_t* data, size_t size, const std::string& password, std::string& error, SaveFormatInfo* info = nullptr);
// Finds the password in the game's resources.assets (romfs Data/, e.g. dumped with nxdumptool): the strings right after
// "ES3Defaults" are tried on one save file. false if none decrypts it.
bool es3FindPassword(const uint8_t* asset, size_t assetSize, const uint8_t* save, size_t saveSize, std::string& password);
// Same, reading resources.assets in pieces (256 KB at a time): the live module can search a file of any size.
bool es3FindPasswordIn(const ByteReader& asset, uint64_t assetSize, const uint8_t* save, size_t saveSize, std::string& password);

class Es3Doc : public JsonDoc {
public:
    bool parse(std::vector<uint8_t>&& data);   // needs `password` set first
    std::string password;
    SaveFormatInfo info;
};

class GvasDoc : public JsonDoc {
public:
    bool parse(std::vector<uint8_t>&& data);
    SaveFormatInfo info;
};

class NrbfDoc : public JsonDoc {
public:
    bool parse(std::vector<uint8_t>&& data);
    SaveFormatInfo info;
};

class SgbDoc : public JsonDoc {
public:
    bool parse(std::vector<uint8_t>&& data);
    bool parseStream(const ReadAtFn& read, uint64_t size, const std::vector<std::string>& keepPaths, size_t memoryBudget);
    SaveFormatInfo info;
};

class DeltaruneDoc : public JsonDoc {
public:
    bool parse(std::vector<uint8_t>&& data);
    SaveFormatInfo info;
};

class RpgMakerDoc : public JsonDoc {
public:
    bool parse(std::vector<uint8_t>&& data);
    SaveFormatInfo info;
};

class GameMakerDoc : public JsonDoc {
public:
    bool parse(std::vector<uint8_t>&& data);
    SaveFormatInfo info;
};

class TheatrhythmDoc : public JsonDoc {
public:
    bool parse(std::vector<uint8_t>&& data);   // needs `password` set first
    std::string password;
    std::vector<std::string> keepPaths;   // non-empty: build only what these paths reach (live module)
    size_t memoryBudget = 0;              // > 0: give up cleanly (error) if decoding would need more bytes than this
    SaveFormatInfo info;
};
