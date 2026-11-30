#pragma once
#include "engine.h"

// Stored in HKCU\Software\UM2ASIO
struct Settings {
    unsigned rate = 48000;
    unsigned bufferFrames = 64;
    unsigned outSafetyMs = 4;
    unsigned inSlots = 16;
    void load();
    void save() const;
};

void LogLine(const wchar_t* fmt, ...);      // %LOCALAPPDATA%\UM2ASIO\um2asio.log
std::wstring LogPath();
