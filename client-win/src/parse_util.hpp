#pragma once

#include <string>
#include <string_view>

namespace nn::client {

// A non-negative decimal number: one or more digits with an optional '.' followed by one or
// more digits ("50", "30.5"). No sign, no whitespace, no trailing garbage — callers trim first.
// Returns false for anything else, including values that overflow.
bool ParseNonNegativeDecimal(std::wstring_view text, double& out);

// Strips spaces, tabs and line breaks from both ends.
std::wstring_view Trim(std::wstring_view text);

// UTF-8 → UTF-16 (empty input yields empty output).
std::string WideToUtf8(std::wstring_view wide);
std::wstring Utf8ToWide(std::string_view utf8);

} // namespace nn::client
