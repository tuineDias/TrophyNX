#pragma once
// Read-only JSON save reader ("json" reader): plain-text JSON saves, as written by many Unity games
// on Switch (Hollow Knight user1.dat...). Uses the same path language as BymlDoc (see byml.h):
//   playerData/grubsCollected               nested keys
//   playerData/bossDoorStateTier1/completed nested object field
//   sceneData/persistentBoolItems[*]/activated   ([*] on an object: every value of it)
//   sceneData/persistentBoolItems[id=Battle Scene]/activated
//   Decisions[Key.TagName=Outro.ClockTower]/Value/Decision   (nested field in a selector)
//   m_Entries[@m_Keys=Level_3]/m_JSON    (the m_Entries element at the index where the sibling list m_Keys holds Level_3)
// Leaves are reported as BymlValue: true/false -> Bool 1/0, numbers -> Int/Float, strings -> String,
// objects/arrays -> Container (num = number of children), null -> Null.
#include "byml.h"
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

struct cJSON;

class JsonDoc {
public:
    JsonDoc() = default;
    ~JsonDoc();
    JsonDoc(const JsonDoc&) = delete;
    JsonDoc& operator=(const JsonDoc&) = delete;
    JsonDoc(JsonDoc&& o) noexcept : error(std::move(o.error)), m_root(o.m_root), m_textValues(o.m_textValues), m_decoded(std::move(o.m_decoded)) {
        o.m_root = nullptr;
        o.m_decoded.clear();
    }
    JsonDoc& operator=(JsonDoc&& o) noexcept;

    // Accepts an optional UTF-8 BOM and trailing NULs/whitespace; the document must start with '{' or '['.
    bool parse(std::vector<uint8_t>&& data);
    // Live module (small heap): the same tree, read 16 KB at a time through `read` (offset, buffer, length) and
    // built only where `keepPaths` (rule paths) reach, so memory doesn't grow with the file. `memoryBudget` > 0:
    // gives up cleanly (error "not enough memory...") if the kept values would need more.
    bool parseStream(const std::function<bool(uint64_t, void*, size_t)>& read, uint64_t size,
                     const std::vector<std::string>& keepPaths, size_t memoryBudget);
    bool query(const std::string& path, std::vector<BymlValue>& out) const;
    // A path that continues past a string value reads that string as a tree of its own, through this decoder
    // (save_formats.cpp registers decodeTreeString: JSON text, base64 .NET data). No decoder: such paths find nothing.
    static void setStringDecoder(cJSON* (*decode)(const char*));
    size_t topLevelCount() const;
    std::string error;

protected:
    // Takes ownership of a tree built by another reader (GVAS, NRBF). textValues = false: strings stay
    // strings (only JSON text saves store numbers and booleans as text).
    void adopt(cJSON* root, bool textValues);

private:
    cJSON* m_root = nullptr;
    bool m_textValues = true;
    mutable std::vector<std::pair<const cJSON*, cJSON*>> m_decoded;   // string node -> its decoded tree (nullptr: not one)
    mutable bool m_inDecoded = false;   // walking a decoded string: text values read as numbers / booleans
    const cJSON* decoded(const cJSON* n) const;
    void clearDecoded();
    void walk(const cJSON* n, const std::vector<std::string>& atoms, size_t i, std::vector<BymlValue>& out, int depth) const;
};
