// UM2 ASIO: COM in-process ASIO driver on top of the WinUSB engine.
#include "asio.h"
#include "engine.h"
#include "settings.h"
#include "resource.h"
#include <commctrl.h>
#include <olectl.h>
#include <cstdio>
#include <cstring>
#include <string>

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "comctl32.lib")

// {8C5A3B71-2902-4E1D-9B4F-55D2A7E0C1A9}
static const CLSID CLSID_UM2ASIO = {0x8C5A3B71, 0x2902, 0x4E1D, {0x9B, 0x4F, 0x55, 0xD2, 0xA7, 0xE0, 0xC1, 0xA9}};
static const char* kDriverName = "UM2 ASIO";
static HINSTANCE g_inst = nullptr;
static LONG g_objects = 0, g_locks = 0;

static std::string narrow(const std::wstring& w) {
    char b[512];
    int n = WideCharToMultiByte(CP_ACP, 0, w.c_str(), -1, b, sizeof(b), nullptr, nullptr);
    return n > 0 ? std::string(b) : std::string();
}

static void toTimeStamp(long long v, unsigned long* hi, unsigned long* lo) {
    *hi = (unsigned long)((unsigned long long)v >> 32);
    *lo = (unsigned long)((unsigned long long)v & 0xFFFFFFFFull);
}

static long long nowNs() {
    LARGE_INTEGER c, f;
    QueryPerformanceCounter(&c); QueryPerformanceFrequency(&f);
    return (long long)((double)c.QuadPart * 1e9 / (double)f.QuadPart);
}

class Um2Asio : public IASIO, public AudioProcessor {
public:
    Um2Asio() { InterlockedIncrement(&g_objects); InitializeSRWLock(&posLock_); }
    virtual ~Um2Asio() {
        engine_.stop();
        freeBuffers();
        stopMonitor();
        dev_.close();
        InterlockedDecrement(&g_objects);
    }

    // IUnknown
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (riid == IID_IUnknown || riid == CLSID_UM2ASIO) { *ppv = static_cast<IASIO*>(this); AddRef(); return S_OK; }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&refs_); }
    STDMETHODIMP_(ULONG) Release() override {
        ULONG r = InterlockedDecrement(&refs_);
        if (!r) delete this;
        return r;
    }

    // IASIO
    ASIOBool init(void* sysHandle) override {
        hwnd_ = (HWND)sysHandle;
        settings_.load();
        if (dev_.isOpen()) return ASIOTrue;
        std::wstring err;
        if (!dev_.open(err)) {
            setError(err);
            LogLine(L"init failed: %s", err.c_str());
            return ASIOFalse;
        }
        if (!dev_.in.supports(settings_.rate) || !dev_.out.supports(settings_.rate)) settings_.rate = 48000;
        LogLine(L"init ok\n%s", dev_.describe().c_str());
        return ASIOTrue;
    }
    void getDriverName(char* name) override { strcpy_s(name, 32, kDriverName); }
    long getDriverVersion() override { return 1; }
    void getErrorMessage(char* s) override { strcpy_s(s, 124, error_.c_str()); }

    ASIOError start() override {
        if (!buffersReady_) return ASE_InvalidMode;
        if (engine_.running()) return ASE_OK;
        EngineConfig c;
        c.rate = settings_.rate; c.bufferFrames = bufSize_;
        c.outSafetyMs = settings_.outSafetyMs; c.inSlots = settings_.inSlots;
        bufIndex_ = 0;
        fatal_ = false;
        {
            AcquireSRWLockExclusive(&posLock_);
            lastPos_ = 0; lastTime_ = nowNs();
            ReleaseSRWLockExclusive(&posLock_);
        }
        std::wstring err;
        if (!engine_.start(dev_, c, this, err)) {
            setError(err);
            LogLine(L"start failed: %s", err.c_str());
            return ASE_HWMalfunction;
        }
        LogLine(L"start: %u Hz, buffer %u, out safety %u ms, in queue %u ms, latency in %u out %u frames",
                c.rate, c.bufferFrames, c.outSafetyMs, c.inSlots, engine_.inputLatency(), engine_.outputLatency());
        startMonitor();
        return ASE_OK;
    }
    ASIOError stop() override {
        stopMonitor();
        if (engine_.running()) {
            engine_.stop();
            logStats(L"stop");
        }
        return ASE_OK;
    }
    ASIOError getChannels(long* in, long* out) override {
        if (!dev_.isOpen()) return ASE_NotPresent;
        *in = 2; *out = 2;
        return ASE_OK;
    }
    ASIOError getLatencies(long* in, long* out) override {
        unsigned fpp = settings_.rate / 1000;
        unsigned B = buffersReady_ ? bufSize_ : settings_.bufferFrames;
        *in = (long)(B + fpp);
        *out = (long)(Engine::prefillFrames(B, settings_.rate) + (settings_.outSafetyMs + 1) * fpp);
        return ASE_OK;
    }
    ASIOError getBufferSize(long* mn, long* mx, long* pref, long* gran) override {
        *mn = 16; *mx = 2048; *pref = (long)settings_.bufferFrames; *gran = 16;
        return ASE_OK;
    }
    ASIOError canSampleRate(ASIOSampleRate r) override {
        unsigned ri = (unsigned)(r + 0.5);
        if (ri != 32000 && ri != 44100 && ri != 48000) return ASE_NoClock;
        return (dev_.in.supports(ri) && dev_.out.supports(ri)) ? ASE_OK : ASE_NoClock;
    }
    ASIOError getSampleRate(ASIOSampleRate* r) override { *r = settings_.rate; return ASE_OK; }
    ASIOError setSampleRate(ASIOSampleRate r) override {
        if (r == 0) return ASE_OK;   // "external clock" query: we only have the internal one
        if (canSampleRate(r) != ASE_OK) return ASE_NoClock;
        unsigned ri = (unsigned)(r + 0.5);
        if (ri == settings_.rate) return ASE_OK;
        bool wasRunning = engine_.running();
        if (wasRunning) stop();
        settings_.rate = ri;
        settings_.save();
        if (wasRunning) start();
        return ASE_OK;
    }
    ASIOError getClockSources(ASIOClockSource* c, long* n) override {
        if (!c || !n) return ASE_InvalidParameter;
        memset(c, 0, sizeof(*c));
        c->index = 0; c->associatedChannel = -1; c->associatedGroup = -1; c->isCurrentSource = ASIOTrue;
        strcpy_s(c->name, "Internal (USB)");
        *n = 1;
        return ASE_OK;
    }
    ASIOError setClockSource(long ref) override { return ref == 0 ? ASE_OK : ASE_InvalidParameter; }
    ASIOError getSamplePosition(ASIOSamples* sPos, ASIOTimeStamp* tStamp) override {
        AcquireSRWLockShared(&posLock_);
        long long p = lastPos_, t = lastTime_;
        ReleaseSRWLockShared(&posLock_);
        toTimeStamp(p, &sPos->hi, &sPos->lo);
        toTimeStamp(t, &tStamp->hi, &tStamp->lo);
        return ASE_OK;
    }
    ASIOError getChannelInfo(ASIOChannelInfo* info) override {
        if (info->channel < 0 || info->channel > 1) return ASE_InvalidParameter;
        bool isIn = info->isInput != ASIOFalse;
        info->isActive = (isIn ? inBuf_[info->channel][0] : outBuf_[info->channel][0]) ? ASIOTrue : ASIOFalse;
        info->channelGroup = 0;
        info->type = ASIOSTInt32LSB;
        sprintf_s(info->name, "%s %s", isIn ? "In" : "Out", info->channel ? "R" : "L");
        return ASE_OK;
    }
    ASIOError createBuffers(ASIOBufferInfo* infos, long num, long size, ASIOCallbacks* cb) override {
        if (!dev_.isOpen()) return ASE_NotPresent;
        if (buffersReady_) disposeBuffers();
        if (!cb || size < 16 || size > 2048 || num < 1) return ASE_InvalidParameter;
        for (long i = 0; i < num; ++i)
            if (infos[i].channelNum < 0 || infos[i].channelNum > 1) return ASE_InvalidParameter;
        bufSize_ = (unsigned)size;
        for (long i = 0; i < num; ++i) {
            long ch = infos[i].channelNum;
            int*(&slot)[2] = infos[i].isInput ? inBuf_[ch] : outBuf_[ch];
            for (int b = 0; b < 2; ++b) {
                if (!slot[b]) slot[b] = (int*)VirtualAlloc(nullptr, size * sizeof(int), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
                if (!slot[b]) { freeBuffers(); return ASE_NoMemory; }
                infos[i].buffers[b] = slot[b];
            }
        }
        cb_ = *cb;
        useTimeInfo_ = cb_.asioMessage && cb_.bufferSwitchTimeInfo &&
                       cb_.asioMessage(kAsioSupportsTimeInfo, 0, nullptr, nullptr) == 1;
        buffersReady_ = true;
        if ((unsigned)size != settings_.bufferFrames) { settings_.bufferFrames = size; settings_.save(); }
        return ASE_OK;
    }
    ASIOError disposeBuffers() override {
        stop();
        freeBuffers();
        buffersReady_ = false;
        memset(&cb_, 0, sizeof(cb_));
        return ASE_OK;
    }
    ASIOError controlPanel() override;
    ASIOError future(long selector, void*) override {
        const long kAsioCanTimeInfo = 10;
        return selector == kAsioCanTimeInfo ? ASE_SUCCESS : ASE_NotPresent;
    }
    ASIOError outputReady() override { return ASE_NotPresent; }

    // AudioProcessor (engine thread)
    void process(const short* in, short* out, unsigned frames, long long samplePos) override {
        long idx = bufIndex_;
        for (int ch = 0; ch < 2; ++ch) {
            int* d = inBuf_[ch][idx];
            if (!d) continue;
            for (unsigned f = 0; f < frames; ++f) d[f] = (int)in[f * 2 + ch] * 65536;
        }
        long long t = nowNs();
        AcquireSRWLockExclusive(&posLock_);
        lastPos_ = samplePos; lastTime_ = t;
        ReleaseSRWLockExclusive(&posLock_);
        if (useTimeInfo_) {
            ASIOTime tm = {};
            tm.timeInfo.speed = 1.0;
            tm.timeInfo.sampleRate = settings_.rate;
            tm.timeInfo.flags = kSystemTimeValid | kSamplePositionValid | kSampleRateValid;
            toTimeStamp(t, &tm.timeInfo.systemTime.hi, &tm.timeInfo.systemTime.lo);
            toTimeStamp(samplePos, &tm.timeInfo.samplePosition.hi, &tm.timeInfo.samplePosition.lo);
            cb_.bufferSwitchTimeInfo(&tm, idx, ASIOTrue);
        } else if (cb_.bufferSwitch) {
            cb_.bufferSwitch(idx, ASIOTrue);
        }
        for (int ch = 0; ch < 2; ++ch) {
            const int* s = outBuf_[ch][idx];
            if (!s) { for (unsigned f = 0; f < frames; ++f) out[f * 2 + ch] = 0; continue; }
            for (unsigned f = 0; f < frames; ++f) {
                int v = s[f];
                // round to 16 bit with saturation
                long long r = ((long long)v + 0x8000) >> 16;
                if (r > 32767) r = 32767; else if (r < -32768) r = -32768;
                out[f * 2 + ch] = (short)r;
            }
        }
        bufIndex_ = idx ^ 1;
    }
    void onFatal(const wchar_t* why) override {
        setError(why);
        LogLine(L"FATAL: %s", why);
        fatal_ = true;
        if (cb_.asioMessage) cb_.asioMessage(kAsioResetRequest, 0, nullptr, nullptr);
    }

    // used by the control panel
    Settings settings_;
    Engine engine_;
    UsbDevice dev_;
    bool buffersReady_ = false;
    ASIOCallbacks cb_ = {};
    void requestReset() { if (cb_.asioMessage) cb_.asioMessage(kAsioResetRequest, 0, nullptr, nullptr); }

private:
    void setError(const std::wstring& w) { error_ = narrow(w); if (error_.size() > 120) error_.resize(120); }
    void freeBuffers() {
        for (int ch = 0; ch < 2; ++ch)
            for (int b = 0; b < 2; ++b) {
                if (inBuf_[ch][b]) VirtualFree(inBuf_[ch][b], 0, MEM_RELEASE);
                if (outBuf_[ch][b]) VirtualFree(outBuf_[ch][b], 0, MEM_RELEASE);
                inBuf_[ch][b] = outBuf_[ch][b] = nullptr;
            }
    }
    void logStats(const wchar_t* tag) {
        auto& s = engine_.stats;
        LogLine(L"%s: packets %llu callbacks %llu | in errors %u, in resync %u | out resync %u, out errors %u | "
                L"max backlog %u ms, min out queue %u, slowest callback %u us",
                tag, s.packetsIn.load(), s.callbacks.load(), s.inErrors.load(), s.inResync.load(),
                s.outResync.load(), s.outErrors.load(), s.maxBacklog.load(), s.minOutQueue.load(), s.maxCallbackUs.load());
    }
    // low-priority thread that writes stats to the log when something goes wrong
    static DWORD WINAPI monitorEntry(void* p) { ((Um2Asio*)p)->monitorMain(); return 0; }
    void monitorMain() {
        unsigned last = 0;
        while (WaitForSingleObject(monStop_, 5000) == WAIT_TIMEOUT) {
            auto& s = engine_.stats;
            unsigned bad = s.inErrors + s.inResync + s.outResync + s.outErrors;
            if (bad != last) { logStats(L"glitch"); last = bad; }
        }
    }
    void startMonitor() {
        stopMonitor();
        monStop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        monThread_ = CreateThread(nullptr, 0, monitorEntry, this, 0, nullptr);
    }
    void stopMonitor() {
        if (monThread_) { SetEvent(monStop_); WaitForSingleObject(monThread_, 6000); CloseHandle(monThread_); monThread_ = nullptr; }
        if (monStop_) { CloseHandle(monStop_); monStop_ = nullptr; }
    }

    LONG refs_ = 1;
    HWND hwnd_ = nullptr;
    std::string error_ = "No error";
    unsigned bufSize_ = 64;
    int* inBuf_[2][2] = {};
    int* outBuf_[2][2] = {};
    long bufIndex_ = 0;
    bool useTimeInfo_ = false;
    volatile bool fatal_ = false;
    SRWLOCK posLock_;
    long long lastPos_ = 0, lastTime_ = 0;
    HANDLE monThread_ = nullptr, monStop_ = nullptr;
};

// ---------------------------------------------------------------- control panel

static const unsigned kBufSizes[] = {16, 32, 48, 64, 96, 128, 192, 256, 384, 512, 1024};

static void fillCombo(HWND dlg, int id, const unsigned* vals, int n, unsigned cur, const wchar_t* fmt, unsigned rate) {
    HWND c = GetDlgItem(dlg, id);
    SendMessageW(c, CB_RESETCONTENT, 0, 0);
    int sel = 0;
    for (int i = 0; i < n; ++i) {
        wchar_t b[64];
        if (rate) swprintf_s(b, fmt, vals[i], vals[i] * 1000.0 / rate);
        else swprintf_s(b, fmt, vals[i]);
        int idx = (int)SendMessageW(c, CB_ADDSTRING, 0, (LPARAM)b);
        SendMessageW(c, CB_SETITEMDATA, idx, vals[i]);
        if (vals[i] == cur) sel = idx;
    }
    SendMessageW(c, CB_SETCURSEL, sel, 0);
}

static unsigned comboValue(HWND dlg, int id) {
    HWND c = GetDlgItem(dlg, id);
    LRESULT i = SendMessageW(c, CB_GETCURSEL, 0, 0);
    return i < 0 ? 0 : (unsigned)SendMessageW(c, CB_GETITEMDATA, i, 0);
}

static void updateStats(HWND dlg, Um2Asio* d) {
    wchar_t b[512];
    if (!d->engine_.running()) {
        swprintf_s(b, L"Not streaming.\nLog: %s", LogPath().c_str());
    } else {
        auto& s = d->engine_.stats;
        swprintf_s(b, L"Streaming %u Hz.  Packets: %llu\n"
                      L"Input errors: %u   Input resync: %u\n"
                      L"Output dropouts: %u   Output errors: %u\n"
                      L"Max lateness: %u ms   Min output queue: %u   Slowest callback: %u us",
                   d->settings_.rate, s.packetsIn.load(), s.inErrors.load(), s.inResync.load(),
                   s.outResync.load(), s.outErrors.load(), s.maxBacklog.load(), s.minOutQueue.load(),
                   s.maxCallbackUs.load());
    }
    SetDlgItemTextW(dlg, IDC_STATS, b);
}

static INT_PTR CALLBACK PanelProc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp) {
    Um2Asio* d = (Um2Asio*)GetWindowLongPtrW(dlg, DWLP_USER);
    switch (msg) {
    case WM_INITDIALOG: {
        d = (Um2Asio*)lp;
        SetWindowLongPtrW(dlg, DWLP_USER, (LONG_PTR)d);
        unsigned r = d->settings_.rate;
        fillCombo(dlg, IDC_BUFSIZE, kBufSizes, _countof(kBufSizes), d->settings_.bufferFrames, L"%u samples (%.2f ms)", r);
        unsigned safety[] = {1, 2, 3, 4, 5, 6, 8, 10, 12, 16};
        fillCombo(dlg, IDC_SAFETY, safety, _countof(safety), d->settings_.outSafetyMs, L"%u ms", 0);
        unsigned inq[] = {8, 16, 32, 64};
        fillCombo(dlg, IDC_INQUEUE, inq, _countof(inq), d->settings_.inSlots, L"%u ms", 0);
        updateStats(dlg, d);
        SetTimer(dlg, 1, 500, nullptr);
        return TRUE;
    }
    case WM_TIMER: updateStats(dlg, d); return TRUE;
    case WM_COMMAND:
        if (LOWORD(wp) == IDC_RESETSTATS) { d->engine_.stats.reset(); updateStats(dlg, d); return TRUE; }
        if (LOWORD(wp) == IDOK) {
            Settings n = d->settings_;
            n.bufferFrames = comboValue(dlg, IDC_BUFSIZE);
            n.outSafetyMs = comboValue(dlg, IDC_SAFETY);
            n.inSlots = comboValue(dlg, IDC_INQUEUE);
            bool changed = n.bufferFrames != d->settings_.bufferFrames || n.outSafetyMs != d->settings_.outSafetyMs ||
                           n.inSlots != d->settings_.inSlots;
            d->settings_ = n;
            n.save();
            KillTimer(dlg, 1);
            EndDialog(dlg, changed ? 2 : 1);
            return TRUE;
        }
        if (LOWORD(wp) == IDCANCEL) { KillTimer(dlg, 1); EndDialog(dlg, 0); return TRUE; }
        break;
    }
    return FALSE;
}

ASIOError Um2Asio::controlPanel() {
    INT_PTR r = DialogBoxParamW(g_inst, MAKEINTRESOURCEW(IDD_PANEL), hwnd_, PanelProc, (LPARAM)this);
    if (r == 2) {
        if (buffersReady_) requestReset();   // host re-reads buffer size and latencies
        else settings_.load();
    }
    return ASE_OK;
}

// ---------------------------------------------------------------- COM plumbing

class Factory : public IClassFactory {
public:
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (riid == IID_IUnknown || riid == IID_IClassFactory) { *ppv = this; return S_OK; }
        *ppv = nullptr; return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return 2; }
    STDMETHODIMP_(ULONG) Release() override { return 1; }
    STDMETHODIMP CreateInstance(IUnknown* outer, REFIID riid, void** ppv) override {
        if (outer) return CLASS_E_NOAGGREGATION;
        Um2Asio* p = new (std::nothrow) Um2Asio();
        if (!p) return E_OUTOFMEMORY;
        HRESULT hr = p->QueryInterface(riid, ppv);
        p->Release();
        return hr;
    }
    STDMETHODIMP LockServer(BOOL lock) override {
        if (lock) InterlockedIncrement(&g_locks); else InterlockedDecrement(&g_locks);
        return S_OK;
    }
};
static Factory g_factory;

extern "C" BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) { g_inst = h; DisableThreadLibraryCalls(h); }
    return TRUE;
}

STDAPI DllGetClassObject(REFCLSID clsid, REFIID riid, void** ppv) {
    if (clsid != CLSID_UM2ASIO) return CLASS_E_CLASSNOTAVAILABLE;
    return g_factory.QueryInterface(riid, ppv);
}

STDAPI DllCanUnloadNow() { return (g_objects == 0 && g_locks == 0) ? S_OK : S_FALSE; }

static bool setKey(HKEY root, const std::wstring& path, const wchar_t* name, const std::wstring& val) {
    HKEY k;
    if (RegCreateKeyExW(root, path.c_str(), 0, nullptr, 0, KEY_WRITE, nullptr, &k, nullptr) != ERROR_SUCCESS) return false;
    LONG r = RegSetValueExW(k, name, 0, REG_SZ, (const BYTE*)val.c_str(), (DWORD)((val.size() + 1) * 2));
    RegCloseKey(k);
    return r == ERROR_SUCCESS;
}

static std::wstring clsidString() {
    wchar_t b[64];
    StringFromGUID2(CLSID_UM2ASIO, b, 64);
    return b;
}

STDAPI DllRegisterServer() {
    wchar_t path[MAX_PATH];
    GetModuleFileNameW(g_inst, path, MAX_PATH);
    std::wstring clsid = clsidString();
    std::wstring ck = L"CLSID\\" + clsid;
    bool ok = setKey(HKEY_CLASSES_ROOT, ck, nullptr, L"UM2 ASIO") &&
              setKey(HKEY_CLASSES_ROOT, ck + L"\\InprocServer32", nullptr, path) &&
              setKey(HKEY_CLASSES_ROOT, ck + L"\\InprocServer32", L"ThreadingModel", L"Apartment") &&
              setKey(HKEY_LOCAL_MACHINE, L"SOFTWARE\\ASIO\\UM2 ASIO", L"CLSID", clsid) &&
              setKey(HKEY_LOCAL_MACHINE, L"SOFTWARE\\ASIO\\UM2 ASIO", L"Description", L"UM2 ASIO");
    return ok ? S_OK : SELFREG_E_CLASS;
}

STDAPI DllUnregisterServer() {
    std::wstring ck = L"CLSID\\" + clsidString();
    RegDeleteTreeW(HKEY_CLASSES_ROOT, ck.c_str());
    RegDeleteTreeW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\ASIO\\UM2 ASIO");
    return S_OK;
}
