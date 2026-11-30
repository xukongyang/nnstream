#pragma once

#include <string_view>

namespace nn::client {

// Appends one line to %TEMP%\nnstream-client.log and flushes immediately: the process may
// crash (as opposed to exit cleanly), and stderr is invisible for a GUI-subsystem binary.
// Never throws, never blocks for long; logging failures are silently ignored.
void AppendLog(std::string_view line);

} // namespace nn::client
