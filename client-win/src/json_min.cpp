#include "json_min.hpp"

#include <charconv>
#include <cmath>
#include <cstring>

namespace nn::json {
namespace {

bool IsDigit(char c) {
    return c >= '0' && c <= '9';
}

bool IsWhitespace(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

void AppendUtf8(std::string& out, uint32_t code_point) {
    const auto lead = static_cast<char>(0xC0 | (code_point >> 6));
    if (code_point < 0x80) {
        out += static_cast<char>(code_point);
    } else if (code_point < 0x800) {
        out += lead;
        out += static_cast<char>(0x80 | (code_point & 0x3F));
    } else if (code_point < 0x10000) {
        out += static_cast<char>(0xE0 | (code_point >> 12));
        out += static_cast<char>(0x80 | ((code_point >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (code_point & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (code_point >> 18));
        out += static_cast<char>(0x80 | ((code_point >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((code_point >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (code_point & 0x3F));
    }
}

void AppendEscaped(std::string& out, std::string_view text) {
    out += '"';
    for (const unsigned char c : text) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                    out += buf;
                } else {
                    out += static_cast<char>(c);
                }
        }
    }
    out += '"';
}

void AppendNumber(std::string& out, double value) {
    if (!std::isfinite(value)) {
        out += '0'; // Never emit NaN/Infinity: they are not valid JSON and no setting needs them.
        return;
    }
    // Shortest form that round-trips: 60.0 becomes "60", 3.5 stays "3.5".
    char buf[64];
    const auto [end, ec] = std::to_chars(buf, buf + sizeof(buf), value);
    if (ec != std::errc()) {
        out += '0';
        return;
    }
    out.append(buf, static_cast<size_t>(end - buf));
}

class Parser {
public:
    explicit Parser(std::string_view text) : text_(text) {}

    bool Parse(Value& out) {
        SkipWhitespace();
        if (!Consume('{')) return false;
        SkipWhitespace();
        if (Consume('}')) return OnlyWhitespaceLeft();
        for (;;) {
            SkipWhitespace();
            std::string key;
            if (!ParseString(key)) return false;
            SkipWhitespace();
            if (!Consume(':')) return false;
            SkipWhitespace();
            if (!ParseValueInto(out, key)) return false;
            SkipWhitespace();
            if (Consume(',')) continue;
            if (Consume('}')) break;
            return false; // A trailing comma lands here too: ParseString fails on the next loop.
        }
        return OnlyWhitespaceLeft();
    }

private:
    char Peek() const { return pos_ < text_.size() ? text_[pos_] : '\0'; }

    bool Consume(char c) {
        if (Peek() != c) return false;
        ++pos_;
        return true;
    }

    void SkipWhitespace() {
        while (pos_ < text_.size() && IsWhitespace(text_[pos_])) ++pos_;
    }

    bool OnlyWhitespaceLeft() {
        SkipWhitespace();
        return pos_ == text_.size();
    }

    bool Match(const char* literal) {
        const size_t len = std::strlen(literal);
        if (text_.compare(pos_, len, literal) != 0) return false;
        pos_ += len;
        return true;
    }

    bool ParseHex4(uint32_t& out) {
        if (pos_ + 4 > text_.size()) return false;
        uint32_t value = 0;
        for (size_t i = 0; i < 4; ++i) {
            const char c = text_[pos_ + i];
            uint32_t digit = 0;
            if (c >= '0' && c <= '9') {
                digit = static_cast<uint32_t>(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                digit = static_cast<uint32_t>(c - 'a' + 10);
            } else if (c >= 'A' && c <= 'F') {
                digit = static_cast<uint32_t>(c - 'A' + 10);
            } else {
                return false;
            }
            value = value * 16 + digit;
        }
        pos_ += 4;
        out = value;
        return true;
    }

    bool ParseString(std::string& out) {
        if (!Consume('"')) return false;
        for (;;) {
            if (pos_ >= text_.size()) return false; // unterminated string
            const unsigned char c = static_cast<unsigned char>(text_[pos_++]);
            if (c == '"') return true;
            if (c < 0x20) return false; // unescaped control character
            if (c != '\\') {
                out += static_cast<char>(c);
                continue;
            }
            if (pos_ >= text_.size()) return false;
            const char esc = text_[pos_++];
            switch (esc) {
                case '"': out += '"'; break;
                case '\\': out += '\\'; break;
                case '/': out += '/'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'n': out += '\n'; break;
                case 'r': out += '\r'; break;
                case 't': out += '\t'; break;
                case 'u': {
                    uint32_t code_point = 0;
                    if (!ParseHex4(code_point)) return false;
                    if (code_point >= 0xD800 && code_point <= 0xDBFF) {
                        // High surrogate: must be immediately followed by an escaped low surrogate.
                        if (pos_ + 2 > text_.size() || text_[pos_] != '\\' || text_[pos_ + 1] != 'u') return false;
                        pos_ += 2;
                        uint32_t low = 0;
                        if (!ParseHex4(low) || low < 0xDC00 || low > 0xDFFF) return false;
                        code_point = 0x10000 + ((code_point - 0xD800) << 10) + (low - 0xDC00);
                    } else if (code_point >= 0xDC00 && code_point <= 0xDFFF) {
                        return false; // lone low surrogate
                    }
                    AppendUtf8(out, code_point);
                    break;
                }
                default:
                    return false; // unknown escape
            }
        }
    }

    bool ParseNumber(double& out) {
        const size_t start = pos_;
        if (Peek() == '-') ++pos_;
        size_t digits = 0;
        while (IsDigit(Peek())) {
            ++pos_;
            ++digits;
        }
        if (digits == 0) return false;
        if (Peek() == '.') {
            ++pos_;
            size_t fraction = 0;
            while (IsDigit(Peek())) {
                ++pos_;
                ++fraction;
            }
            if (fraction == 0) return false;
        }
        if (Peek() == 'e' || Peek() == 'E') {
            ++pos_;
            if (Peek() == '+' || Peek() == '-') ++pos_;
            size_t exponent = 0;
            while (IsDigit(Peek())) {
                ++pos_;
                ++exponent;
            }
            if (exponent == 0) return false;
        }
        const char* begin = text_.data() + start;
        const char* end = text_.data() + pos_;
        double value = 0.0;
        const auto [ptr, ec] = std::from_chars(begin, end, value);
        if (ec != std::errc() || ptr != end) return false;
        out = value;
        return true;
    }

    bool ParseStringArray(std::vector<std::string>& out) {
        if (!Consume('[')) return false;
        SkipWhitespace();
        if (Consume(']')) return true;
        for (;;) {
            SkipWhitespace();
            std::string element;
            if (!ParseString(element)) return false;
            out.push_back(std::move(element));
            SkipWhitespace();
            if (Consume(',')) continue;
            if (Consume(']')) return true;
            return false;
        }
    }

    bool ParseValueInto(Value& out, const std::string& key) {
        const char c = Peek();
        if (c == '"') {
            std::string text;
            if (!ParseString(text)) return false;
            out.SetString(key, std::move(text));
            return true;
        }
        if (c == '[') {
            std::vector<std::string> array;
            if (!ParseStringArray(array)) return false;
            out.SetStringArray(key, std::move(array));
            return true;
        }
        if (c == 't') {
            if (!Match("true")) return false;
            out.SetBool(key, true);
            return true;
        }
        if (c == 'f') {
            if (!Match("false")) return false;
            out.SetBool(key, false);
            return true;
        }
        if (c == 'n') return Match("null"); // stored as absent
        if (c == '-' || IsDigit(c)) {
            double value = 0.0;
            if (!ParseNumber(value)) return false;
            out.SetNumber(key, value);
            return true;
        }
        return false; // nested object, or some other value this subset does not support
    }

    std::string_view text_;
    size_t pos_ = 0;
};

} // namespace

const Value::Entry* Value::Find(std::string_view key) const {
    for (const Entry& entry : entries_) {
        if (entry.key == key) return &entry;
    }
    return nullptr;
}

Value::Entry& Value::Upsert(std::string_view key) {
    for (Entry& entry : entries_) {
        if (entry.key == key) return entry;
    }
    Entry fresh;
    fresh.key = std::string(key);
    entries_.push_back(std::move(fresh));
    return entries_.back();
}

std::optional<Value> Value::Parse(std::string_view text) {
    Value value;
    if (!Parser(text).Parse(value)) return std::nullopt;
    return value;
}

bool Value::Has(std::string_view key) const {
    const Entry* entry = Find(key);
    return entry != nullptr && entry->type != Type::kNull;
}

std::string Value::GetString(std::string_view key, std::string_view fallback) const {
    const Entry* entry = Find(key);
    return (entry != nullptr && entry->type == Type::kString) ? entry->text : std::string(fallback);
}

double Value::GetNumber(std::string_view key, double fallback) const {
    const Entry* entry = Find(key);
    return (entry != nullptr && entry->type == Type::kNumber) ? entry->number : fallback;
}

bool Value::GetBool(std::string_view key, bool fallback) const {
    const Entry* entry = Find(key);
    return (entry != nullptr && entry->type == Type::kBool) ? entry->flag : fallback;
}

std::vector<std::string> Value::GetStringArray(std::string_view key) const {
    const Entry* entry = Find(key);
    return (entry != nullptr && entry->type == Type::kStringArray) ? entry->array : std::vector<std::string>();
}

void Value::SetString(std::string key, std::string value) {
    Entry& entry = Upsert(key);
    entry.type = Type::kString;
    entry.text = std::move(value);
}

void Value::SetNumber(std::string key, double value) {
    Entry& entry = Upsert(key);
    entry.type = Type::kNumber;
    entry.number = value;
}

void Value::SetBool(std::string key, bool value) {
    Entry& entry = Upsert(key);
    entry.type = Type::kBool;
    entry.flag = value;
}

void Value::SetStringArray(std::string key, std::vector<std::string> value) {
    Entry& entry = Upsert(key);
    entry.type = Type::kStringArray;
    entry.array = std::move(value);
}

std::string Value::Dump() const {
    std::string out = "{";
    bool first = true;
    for (const Entry& entry : entries_) {
        if (entry.type == Type::kNull) continue;
        if (!first) out += ',';
        first = false;
        AppendEscaped(out, entry.key);
        out += ':';
        switch (entry.type) {
            case Type::kString:
                AppendEscaped(out, entry.text);
                break;
            case Type::kNumber:
                AppendNumber(out, entry.number);
                break;
            case Type::kBool:
                out += entry.flag ? "true" : "false";
                break;
            case Type::kStringArray: {
                out += '[';
                bool first_element = true;
                for (const std::string& element : entry.array) {
                    if (!first_element) out += ',';
                    first_element = false;
                    AppendEscaped(out, element);
                }
                out += ']';
                break;
            }
            case Type::kNull:
                break;
        }
    }
    out += '}';
    return out;
}

} // namespace nn::json
