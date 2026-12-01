#include "clipboard_text.hpp"

#include "host_ipc.hpp"

#include <cstring>

#include <windows.h>

namespace nn::win {

namespace {

std::wstring Utf8ToWide(const std::string& utf8) {
    if (utf8.empty()) return {};
    const int len = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    std::wstring wide(static_cast<size_t>(len > 0 ? len : 0), L'\0');
    if (len > 0) {
        MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), wide.data(), len);
    }
    return wide;
}

std::string WideToUtf8(const std::wstring& wide) {
    if (wide.empty()) return {};
    const int len = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    std::string utf8(static_cast<size_t>(len > 0 ? len : 0), '\0');
    if (len > 0) {
        WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), utf8.data(), len, nullptr, nullptr);
    }
    return utf8;
}

// Every clipboard access happens on a thread attached to the interactive desktop; a worker
// service started before logon would otherwise talk to the service desktop's (empty) clipboard.
bool EnsureInputDesktopForThread() {
    // Same helper the stream loop uses (host_ipc).
    return SyncThreadToInputDesktop();
}

} // namespace

uint32_t GetClipboardSequence() {
    return GetClipboardSequenceNumber();
}

bool SetClipboardTextUtf8(const std::string& utf8, std::string& out_error) {
    if (!EnsureInputDesktopForThread()) {
        out_error = "无法附加到交互桌面";
        return false;
    }
    const std::wstring wide = Utf8ToWide(utf8);
    const size_t bytes = (wide.size() + 1) * sizeof(wchar_t);
    if (!OpenClipboard(nullptr)) {
        out_error = "OpenClipboard 失败 " + std::to_string(GetLastError());
        return false;
    }
    bool ok = false;
    if (EmptyClipboard()) {
        HGLOBAL handle = GlobalAlloc(GMEM_MOVEABLE, bytes);
        if (handle) {
            void* mem = GlobalLock(handle);
            if (mem) {
                std::memcpy(mem, wide.c_str(), bytes);
                GlobalUnlock(handle);
                if (SetClipboardData(CF_UNICODETEXT, handle) != nullptr) {
                    ok = true; // ownership transferred to the clipboard on success
                } else {
                    GlobalFree(handle);
                }
            } else {
                GlobalFree(handle);
            }
        }
        if (!ok) out_error = "SetClipboardData 失败";
    } else {
        out_error = "EmptyClipboard 失败 " + std::to_string(GetLastError());
    }
    CloseClipboard();
    return ok;
}

bool GetClipboardTextUtf8(std::string& out_utf8, std::string& out_error) {
    if (!EnsureInputDesktopForThread()) {
        out_error = "无法附加到交互桌面";
        return false;
    }
    if (!OpenClipboard(nullptr)) {
        out_error = "OpenClipboard 失败 " + std::to_string(GetLastError());
        return false;
    }
    bool ok = false;
    HANDLE handle = GetClipboardData(CF_UNICODETEXT);
    if (handle) {
        const wchar_t* wide = static_cast<const wchar_t*>(GlobalLock(handle));
        if (wide) {
            out_utf8 = WideToUtf8(wide);
            GlobalUnlock(handle);
            ok = true;
        } else {
            out_error = "GlobalLock 失败";
        }
    } else {
        out_error = "剪贴板没有文本内容";
    }
    CloseClipboard();
    return ok;
}

} // namespace nn::win
