#pragma once
// Minimal XML property list reader (stage 11): UDIF resource-fork plists and sparsebundle
// Info.plist. Never trusts the input: depth and size limits, no recursion through references.
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "status.h"

namespace hfs {

struct PlistNode
{
    enum Type { Dict, Array, String, Data, Integer, Bool, Real, Date };
    Type type = String;
    std::string str;              // String / Date / Real text; Integer: its text
    std::vector<uint8_t> data;    // Data (decoded base64)
    uint64_t integer = 0;         // Integer (two's complement for negative values)
    bool boolean = false;
    std::vector<std::pair<std::string, std::shared_ptr<PlistNode>>> dict;
    std::vector<std::shared_ptr<PlistNode>> array;

    const PlistNode *get(const std::string &key) const; // Dict member or nullptr
    const PlistNode *at(size_t i) const { return i < array.size() ? array[i].get() : nullptr; }
    // Integer, or a String holding a decimal / 0x-hex number (UDIF and sparsebundle store
    // numbers either way).
    bool asUInt(uint64_t &v) const;
    std::string asString() const { return type == String ? str : std::string(); }
};

// Parses an XML plist (or a bare <dict>...). The root is the first value element.
// Err::Corrupt with a reason on malformed input.
Status parsePlist(const char *text, size_t len, std::shared_ptr<PlistNode> &root);

// Convenience: string member of a dict, "" if missing.
std::string plistString(const PlistNode *dict, const char *key);

// Base64 of <data> elements (whitespace and '=' are skipped; false on any other character).
bool base64Decode(const std::string &s, std::vector<uint8_t> &out);
std::string base64Encode(const uint8_t *p, size_t n, size_t lineLen = 0);

} // namespace hfs
