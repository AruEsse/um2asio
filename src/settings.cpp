#include "settings.h"
#include <shlobj.h>
#include <knownfolders.h>
#include <cstdio>
#include <cstdarg>

#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "uuid.lib")

static const wchar_t* kKey = L"Software\\UM2ASIO";

static unsigned getDw(HKEY k, const wchar_t* name, unsigned def) {
    DWORD v = 0, sz = sizeof(v), type = 0;
    if (RegQueryValueExW(k, name, nullptr, &type, (BYTE*)&v, &sz) == ERROR_SUCCESS && type == REG_DWORD) return v;
    return def;
}

void Settings::load() {
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kKey, 0, KEY_READ, &k) != ERROR_SUCCESS) return;
    rate = getDw(k, L"SampleRate", rate);
    bufferFrames = getDw(k, L"BufferSize", bufferFrames);
    outSafetyMs = getDw(k, L"OutputSafetyMs", outSafetyMs);
    inSlots = getDw(k, L"InputQueueMs", inSlots);
    RegCloseKey(k);
    if (bufferFrames < 16 || bufferFrames > 2048) bufferFrames = 64;
    if (outSafetyMs < 1 || outSafetyMs > 32) outSafetyMs = 4;
    if (inSlots < 4 || inSlots > 64) inSlots = 16;
}

void Settings::save() const {
    HKEY k;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kKey, 0, nullptr, 0, KEY_WRITE, nullptr, &k, nullptr) != ERROR_SUCCESS) return;
    auto put = [&](const wchar_t* n, unsigned v) { DWORD d = v; RegSetValueExW(k, n, 0, REG_DWORD, (BYTE*)&d, sizeof(d)); };
    put(L"SampleRate", rate);
    put(L"BufferSize", bufferFrames);
    put(L"OutputSafetyMs", outSafetyMs);
    put(L"InputQueueMs", inSlots);
    RegCloseKey(k);
}

std::wstring LogPath() {
    wchar_t* base = nullptr;
    std::wstring p;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &base))) {
        p = base;
        CoTaskMemFree(base);
        p += L"\\UM2ASIO";
        CreateDirectoryW(p.c_str(), nullptr);
        p += L"\\um2asio.log";
    }
    return p;
}

void LogLine(const wchar_t* fmt, ...) {
    static std::wstring path = LogPath();
    if (path.empty()) return;
    wchar_t msg[1024];
    va_list ap; va_start(ap, fmt);
    _vsnwprintf_s(msg, _countof(msg), _TRUNCATE, fmt, ap);
    va_end(ap);
    SYSTEMTIME st; GetLocalTime(&st);
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"a, ccs=UTF-8") != 0 || !f) return;
    fwprintf(f, L"%04u-%02u-%02u %02u:%02u:%02u.%03u  %s\n", st.wYear, st.wMonth, st.wDay,
             st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, msg);
    fclose(f);
}
