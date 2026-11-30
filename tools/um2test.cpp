// um2test: stress / latency test for the UM2 WinUSB engine, without a DAW.
//   um2test --info
//   um2test [--seconds 600] [--buffer 64] [--safety 2] [--inq 16] [--rate 48000] [--loopback]
// --loopback: plays a click every 500 ms; connect an output to an input with a cable
//             and it prints the measured round-trip latency.
#include "../src/engine.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <atomic>
#include <algorithm>

class Tester : public AudioProcessor {
public:
    bool loopback = false;
    unsigned rate = 48000;
    std::atomic<long long> lastRtt{-1};
    std::atomic<int> peak{0};
    void process(const short* in, short* out, unsigned frames, long long pos) override {
        int pk = peak;
        for (unsigned f = 0; f < frames; ++f) {
            long long t = pos + f;
            short l = in[f * 2], r = in[f * 2 + 1];
            int a = std::max(abs((int)l), abs((int)r));
            if (a > pk) pk = a;
            if (loopback && clickAt_ >= 0 && !detected_ && t > clickAt_ && a > 8000) {
                lastRtt = t - clickAt_;
                detected_ = true;
            }
            short o = 0;
            if (loopback && (t % (rate / 2)) == 0) { clickAt_ = t; detected_ = false; }
            if (loopback && clickAt_ >= 0 && t - clickAt_ < 4) o = 20000;
            out[f * 2] = out[f * 2 + 1] = o;
        }
        peak = pk;
    }
    void onFatal(const wchar_t* why) override { fwprintf(stderr, L"FATAL: %s\n", why); fatal = true; }
    std::atomic<bool> fatal{false};
private:
    long long clickAt_ = -1;
    bool detected_ = true;
};

int wmain(int argc, wchar_t** argv) {
    EngineConfig c;
    unsigned seconds = 600;
    bool info = false;
    Tester t;
    for (int i = 1; i < argc; ++i) {
        auto num = [&]() { return i + 1 < argc ? (unsigned)_wtoi(argv[++i]) : 0u; };
        if (!wcscmp(argv[i], L"--info")) info = true;
        else if (!wcscmp(argv[i], L"--seconds")) seconds = num();
        else if (!wcscmp(argv[i], L"--buffer")) c.bufferFrames = num();
        else if (!wcscmp(argv[i], L"--safety")) c.outSafetyMs = num();
        else if (!wcscmp(argv[i], L"--inq")) c.inSlots = num();
        else if (!wcscmp(argv[i], L"--rate")) c.rate = num();
        else if (!wcscmp(argv[i], L"--loopback")) t.loopback = true;
        else { fwprintf(stderr, L"unknown option %s\n", argv[i]); return 2; }
    }
    UsbDevice dev;
    std::wstring err;
    if (!dev.open(err)) { fwprintf(stderr, L"%s\n", err.c_str()); return 1; }
    wprintf(L"%s", dev.describe().c_str());
    if (info) return 0;

    t.rate = c.rate;
    Engine e;
    if (!e.start(dev, c, &t, err)) { fwprintf(stderr, L"start: %s\n", err.c_str()); return 1; }
    wprintf(L"Streaming %u Hz, buffer %u, safety %u ms, input queue %u. Expected latency: in %u, out %u frames\n",
            c.rate, c.bufferFrames, c.outSafetyMs, c.inSlots, e.inputLatency(), e.outputLatency());
    for (unsigned s = 0; s < seconds && !t.fatal; ++s) {
        Sleep(1000);
        if ((s + 1) % 5) continue;
        auto& st = e.stats;
        wprintf(L"[%4us] pkts %llu cb %llu | in err %u resync %u | out drop %u err %u | late %u ms, minQ %u, peak %d",
                s + 1, st.packetsIn.load(), st.callbacks.load(), st.inErrors.load(), st.inResync.load(),
                st.outResync.load(), st.outErrors.load(), st.maxBacklog.load(), st.minOutQueue.load(), t.peak.load());
        if (t.loopback) {
            long long r = t.lastRtt;
            if (r >= 0) wprintf(L" | round trip %lld frames = %.2f ms", r, r * 1000.0 / c.rate);
            else wprintf(L" | no click detected");
        }
        wprintf(L"\n");
        t.peak = 0;
    }
    e.stop();
    return 0;
}
