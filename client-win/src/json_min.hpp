#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace nn::json {

// The tiny JSON subset the client settings file needs: a top-level object whose values are
// strings, numbers, booleans, null, or arrays of strings. Anything else (nested objects, arrays
// of other element types) makes Parse reject the document as malformed instead of being stored in
// a generic tree, so a hand-edited or corrupted file can never smuggle in a shape we don't handle.
class Value {
public:
    // The whole document must be exactly one object (surrounding whitespace allowed).
    static std::optional<Value> Parse(std::string_view text);

    // A key whose value is null counts as missing. A Get* for the wrong type yields the fallback.
    bool Has(std::string_view key) const;
    std::string GetString(std::string_view key, std::string_view fallback) const;
    double GetNumber(std::string_view key, double fallback) const;
    bool GetBool(std::string_view key, bool fallback) const;
    std::vector<std::string> GetStringArray(std::string_view key) const; // missing or wrong type → empty

    // Set* replaces an existing key in place, so Dump() keeps a stable field order across saves.
    void SetString(std::string key, std::string value);
    void SetNumber(std::string key, double value);
    void SetBool(std::string key, bool value);
    void SetStringArray(std::string key, std::vector<std::string> value);

    // Compact (no whitespace). Only quotes, backslashes and control bytes are escaped; UTF-8
    // text such as Chinese host names is emitted verbatim so the file stays human-readable.
    std::string Dump() const;

private:
    enum class Type { kNull, kBool, kNumber, kString, kStringArray };

    struct Entry {
        std::string key;
        Type type = Type::kNull;
        std::string text;
        double number = 0.0;
        bool flag = false;
        std::vector<std::string> array;
    };

    const Entry* Find(std::string_view key) const;
    Entry& Upsert(std::string_view key);

    std::vector<Entry> entries_;
};

} // namespace nn::json
