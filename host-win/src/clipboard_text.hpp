#pragma once

#include <string>

namespace nn::win {

// Clipboard text sync helpers (CF_UNICODETEXT only). The worker runs as SYSTEM in the user
// session: every access re-attaches the calling thread to the active input desktop first, the
// same way the injection path does, so a service started before logon still works.

// Returns false when the clipboard cannot be opened (rare: another app holding it open).
bool SetClipboardTextUtf8(const std::string& utf8, std::string& out_error);

// Returns false when there is no CF_UNICODETEXT on the clipboard.
bool GetClipboardTextUtf8(std::string& out_utf8, std::string& out_error);

// Cheap change detector without opening the clipboard: compare sequence numbers.
uint32_t GetClipboardSequence();

} // namespace nn::win
