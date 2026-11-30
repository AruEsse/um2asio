// Isochronous streaming engine: 1 ms packets in both directions, deep input queue,
// configurable output margin, MMCSS "Pro Audio" thread that also runs the ASIO callback.
#pragma once
#include "usbdev.h"
#include <atomic>
#include <vector>

struct EngineConfig {
    unsigned rate = 48000;
    unsigned bufferFrames = 64;   // ASIO buffer size
    unsigned outSafetyMs = 4;     // output packets kept queued ahead on the bus
    unsigned inSlots = 16;        // input packets kept queued on the bus
};

struct EngineStats {
    std::atomic<unsigned long long> packetsIn{0};
    std::atomic<unsigned long long> callbacks{0};
    std::atomic<unsigned> inErrors{0};      // failed / bad input packets (replaced by silence)
    std::atomic<unsigned> inResync{0};      // input stream had to be restarted (frames lost)
    std::atomic<unsigned> outResync{0};     // output queue ran dry on the bus (audible gap)
    std::atomic<unsigned> outErrors{0};     // failed output packets
    std::atomic<unsigned> maxBacklog{0};    // max input packets found already complete on wake-up (~ms late)
    std::atomic<unsigned> minOutQueue{0};   // min output packets still queued when submitting
    std::atomic<unsigned> maxCallbackUs{0}; // slowest ASIO callback
    void reset();
};

class AudioProcessor {
public:
    virtual ~AudioProcessor() {}
    // in/out: interleaved stereo int16, 'frames' frames. Called on the engine thread.
    virtual void process(const short* in, short* out, unsigned frames, long long samplePos) = 0;
    virtual void onFatal(const wchar_t* /*why*/) {}
};

class Engine {
public:
    ~Engine() { stop(); }
    bool start(UsbDevice& dev, const EngineConfig& cfg, AudioProcessor* proc, std::wstring& err);
    void stop();
    bool running() const { return thread_ != nullptr; }

    // Latencies in frames, as reported to the host.
    unsigned inputLatency() const;
    unsigned outputLatency() const;
    static unsigned prefillFrames(unsigned bufferFrames, unsigned rate);

    EngineStats stats;

private:
    static DWORD WINAPI threadEntry(void* p) { ((Engine*)p)->threadMain(); return 0; }
    void threadMain();
    bool submitRead(unsigned slot, bool cont);
    bool submitWrite(unsigned frames, bool cont);   // takes frames from outFifo_
    void reapWrites(bool wait);
    unsigned writesPending() const { return (wHead_ - wTail_ + kWSlots) % kWSlots; }
    void freeAll();

    static const unsigned kWSlots = 64;
    UsbDevice* dev_ = nullptr;
    AudioProcessor* proc_ = nullptr;
    EngineConfig cfg_;
    HANDLE thread_ = nullptr;
    std::atomic<bool> stop_{false};

    WINUSB_INTERFACE_HANDLE hIn_ = nullptr, hOut_ = nullptr;
    UCHAR epIn_ = 0, epOut_ = 0;
    ULONG inPkt_ = 0, outPkt_ = 0;       // bytes per 1 ms interval
    BYTE* rbuf_ = nullptr; BYTE* wbuf_ = nullptr;
    WINUSB_ISOCH_BUFFER_HANDLE rreg_ = nullptr, wreg_ = nullptr;
    std::vector<OVERLAPPED> rov_;
    std::vector<USBD_ISO_PACKET_DESCRIPTOR> rdesc_;
    std::vector<bool> rPending_;
    OVERLAPPED wov_[kWSlots] = {};
    unsigned wHead_ = 0, wTail_ = 0;

    // audio FIFOs (engine thread only), interleaved stereo int16
    std::vector<short> inAcc_; unsigned inCount_ = 0;
    std::vector<short> outFifo_; unsigned outR_ = 0, outCount_ = 0;
    std::vector<short> procOut_;
    unsigned nominalFrac_ = 0;
    long long samplePos_ = 0;
};
