#pragma once

#include <string>

#include "session.hpp"

namespace nn::client {

// User-facing Chinese text for a failed Connect(). `host` is the address the user typed;
// `detail` is extra context that only kConnectFailed appends (e.g. "WSA 10061"). The result is
// ready to display; kNone yields an empty string.
std::wstring ConnectErrorText(ConnectError error, const std::wstring& host, const std::wstring& detail);

} // namespace nn::client
