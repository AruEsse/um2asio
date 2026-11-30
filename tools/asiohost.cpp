// asiohost: minimal ASIO host that loads um2asio64.dll directly (no registration needed)
// and exercises the full ASIO path the way a DAW does.
//   asiohost [--dll path] [--seconds 60] [--buffer 64] [--rate 48000] [--thru] [--panel]
// --thru : input L+R mixed to both outputs (plug the guitar in and listen)
// --panel: only open the driver's control panel
#include "../src/asio.h"
#include <cstdio>
#include <cstring>
#include <atomic>
#include <string>

static const CLSID CLSID_UM2ASIO = {0x8C5A3B71, 0x2902, 0x4E1D, {0x9B, 0x4F, 0x55, 0xD2, 0xA7, 0xE0, 0xC1, 0xA9}};

static ASIOBufferInfo g_bufs[4];
static long g_size = 0;
static bool g_thru = false;
static std::atomic<long long> g_switches{0};
static std::atomic<int> g_peak{0};
static std::atomic<bool> g_reset{false};

static void process(long idx) {
    int* inL = (int*)g_bufs[0].buffers[idx];
    int* inR = (int*)g_bufs[1].buffers[idx];
    int* outL = (int*)g_bufs[2].buffers[idx];
    int* outR = (int*)g_bufs[3].buffers[idx];
    int pk = g_peak;
    for (long i = 0; i < g_size; ++i) {
        int a = abs(inL[i] >> 16), b = abs(inR[i] >> 16);
        if (a > pk) pk = a;
        if (b > pk) pk = b;
        int v = g_thru ? (inL[i] / 2 + inR[i] / 2) : 0;
        outL[i] = outR[i] = v;
    }
    g_peak = pk;
    ++g_switches;
}
static void bufferSwitch(long idx, ASIOBool) { process(idx); }
static ASIOTime* bufferSwitchTimeInfo(ASIOTime* t, long idx, ASIOBool) { process(idx); return t; }
static void sampleRateChanged(ASIOSampleRate) {}
static long asioMessage(long sel, long value, void*, double*) {
    switch (sel) {
    case kAsioSelectorSupported:
        return value == kAsioResetRequest || value == kAsioSupportsTimeInfo || value == kAsioEngineVersion;
    case kAsioEngineVersion: return 2;
    case kAsioSupportsTimeInfo: return 1;
    case kAsioResetRequest: g_reset = true; return 1;
    }
    return 0;
}

#define CHECK(x) do { ASIOError e_ = (x); if (e_ != ASE_OK) { char m[128] = ""; drv->getErrorMessage(m); \
    printf("%s -> %ld (%s)\n", #x, e_, m); return 1; } } while (0)

int wmain(int argc, wchar_t** argv) {
    std::wstring dll;
    {
        wchar_t self[MAX_PATH];
        GetModuleFileNameW(nullptr, self, MAX_PATH);
        dll = self;
        dll = dll.substr(0, dll.find_last_of(L'\\') + 1) + L"um2asio64.dll";
    }
    unsigned seconds = 60, buffer = 0, rate = 48000;
    bool panel = false;
    for (int i = 1; i < argc; ++i) {
        auto next = [&]() { return i + 1 < argc ? argv[++i] : L"0"; };
        if (!wcscmp(argv[i], L"--dll")) dll = next();
        else if (!wcscmp(argv[i], L"--seconds")) seconds = _wtoi(next());
        else if (!wcscmp(argv[i], L"--buffer")) buffer = _wtoi(next());
        else if (!wcscmp(argv[i], L"--rate")) rate = _wtoi(next());
        else if (!wcscmp(argv[i], L"--thru")) g_thru = true;
        else if (!wcscmp(argv[i], L"--panel")) panel = true;
        else { fwprintf(stderr, L"unknown option %s\n", argv[i]); return 2; }
    }
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    HMODULE mod = LoadLibraryW(dll.c_str());
    if (!mod) { fwprintf(stderr, L"cannot load %s (%lu)\n", dll.c_str(), GetLastError()); return 1; }
    auto getCO = (HRESULT(__stdcall*)(REFCLSID, REFIID, void**))GetProcAddress(mod, "DllGetClassObject");
    IClassFactory* cf = nullptr;
    if (!getCO || FAILED(getCO(CLSID_UM2ASIO, IID_IClassFactory, (void**)&cf))) { puts("no class factory"); return 1; }
    IASIO* drv = nullptr;
    if (FAILED(cf->CreateInstance(nullptr, CLSID_UM2ASIO, (void**)&drv))) { puts("CreateInstance failed"); return 1; }
    cf->Release();

    char name[64] = "";
    drv->getDriverName(name);
    printf("Driver: %s v%ld\n", name, drv->getDriverVersion());
    HWND hwnd = GetConsoleWindow();
    if (!drv->init(hwnd)) {
        char msg[128] = "";
        drv->getErrorMessage(msg);
        printf("init failed: %s\n", msg);
        if (panel) drv->controlPanel();
        drv->Release();
        return panel ? 0 : 1;
    }
    if (panel) { drv->controlPanel(); drv->Release(); return 0; }

    long nin, nout, mn, mx, pref, gran;
    CHECK(drv->getChannels(&nin, &nout));
    CHECK(drv->getBufferSize(&mn, &mx, &pref, &gran));
    printf("Channels in %ld out %ld | buffer min %ld max %ld pref %ld gran %ld\n", nin, nout, mn, mx, pref, gran);
    for (double r : {32000.0, 44100.0, 48000.0})
        printf("  %.0f Hz: %s\n", r, drv->canSampleRate(r) == ASE_OK ? "yes" : "no");
    CHECK(drv->setSampleRate(rate));
    g_size = buffer ? (long)buffer : pref;

    for (int i = 0; i < 4; ++i) {
        g_bufs[i].isInput = i < 2 ? ASIOTrue : ASIOFalse;
        g_bufs[i].channelNum = i % 2;
    }
    ASIOCallbacks cb = {bufferSwitch, sampleRateChanged, asioMessage, bufferSwitchTimeInfo};
    CHECK(drv->createBuffers(g_bufs, 4, g_size, &cb));
    long lin, lout;
    CHECK(drv->getLatencies(&lin, &lout));
    printf("Buffer %ld, latency in %ld (%.2f ms) out %ld (%.2f ms)\n", g_size, lin, lin * 1000.0 / rate,
           lout, lout * 1000.0 / rate);
    CHECK(drv->start());
    long long expected = 0;
    for (unsigned s = 1; s <= seconds && !g_reset; ++s) {
        Sleep(1000);
        ASIOSamples pos; ASIOTimeStamp ts;
        drv->getSamplePosition(&pos, &ts);
        expected = (long long)s * rate / g_size;
        if (s % 5 == 0)
            printf("[%4us] switches %lld (expected ~%lld), position %llu, input peak %d\n", s, g_switches.load(),
                   expected, ((unsigned long long)pos.hi << 32) | pos.lo, g_peak.exchange(0));
    }
    if (g_reset) puts("driver requested a reset (see um2asio.log)");
    drv->stop();
    drv->disposeBuffers();
    drv->Release();
    puts("done");
    return 0;
}
