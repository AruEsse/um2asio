#include "engine.h"
#include <avrt.h>
#include <algorithm>
#include <cstring>

#pragma comment(lib, "avrt.lib")

static const unsigned kBpf = 4;   // 16-bit stereo

void EngineStats::reset() {
    packetsIn = 0; callbacks = 0; inErrors = 0; inResync = 0; outResync = 0; outErrors = 0;
    maxBacklog = 0; minOutQueue = 0xFFFF; maxCallbackUs = 0;
}

static unsigned gcdU(unsigned a, unsigned b) { while (b) { unsigned t = a % b; a = b; b = t; } return a; }

// Output frames that must be pre-queued so the 1 ms packet stream never starves
// between two ASIO callbacks: max over k of (fpp*k mod B) = B - gcd(B, fpp).
unsigned Engine::prefillFrames(unsigned B, unsigned rate) {
    if (rate % 1000 == 0) return B - gcdU(B, rate / 1000);
    return B;   // 44.1 kHz: packet sizes vary (44/45), use the safe bound
}

unsigned Engine::inputLatency() const {
    return cfg_.bufferFrames + cfg_.rate / 1000;
}

unsigned Engine::outputLatency() const {
    unsigned fpp = cfg_.rate / 1000;
    return prefillFrames(cfg_.bufferFrames, cfg_.rate) + (cfg_.outSafetyMs + 1) * fpp;
}

static ULONG bytesPerInterval(WINUSB_INTERFACE_HANDLE h, int alt, UCHAR ep, USHORT fallback) {
    for (UCHAR i = 0; i < 8; ++i) {
        WINUSB_PIPE_INFORMATION_EX pi = {};
        if (!WinUsb_QueryPipeEx(h, (UCHAR)alt, i, &pi)) break;
        if (pi.PipeId == ep) return pi.MaximumBytesPerInterval ? pi.MaximumBytesPerInterval : pi.MaximumPacketSize;
    }
    return fallback;
}

static bool registerBuf(WINUSB_INTERFACE_HANDLE h, UCHAR ep, BYTE* buf, ULONG len, WINUSB_ISOCH_BUFFER_HANDLE* out) {
    if (WinUsb_RegisterIsochBuffer(h, ep, buf, len, out)) return true;
    // the docs describe PipeID as bits 3..0 of bEndpointAddress; try that form too
    return (ep & 0x80) && WinUsb_RegisterIsochBuffer(h, (UCHAR)(ep & 0x0F), buf, len, out);
}

bool Engine::start(UsbDevice& dev, const EngineConfig& cfg, AudioProcessor* proc, std::wstring& err) {
    stop();
    dev_ = &dev; cfg_ = cfg; proc_ = proc;
    cfg_.inSlots = std::max(4u, std::min(cfg_.inSlots, 64u));
    cfg_.outSafetyMs = std::max(1u, std::min(cfg_.outSafetyMs, 32u));
    stats.reset();
    if (!dev.configure(cfg_.rate, err)) return false;

    hIn_ = dev.handleFor(dev.in.ifNum);
    hOut_ = dev.handleFor(dev.out.ifNum);
    epIn_ = dev.in.ep; epOut_ = dev.out.ep;
    inPkt_ = bytesPerInterval(hIn_, dev.in.alt, epIn_, dev.in.maxPacket);
    outPkt_ = bytesPerInterval(hOut_, dev.out.alt, epOut_, dev.out.maxPacket);
    if (inPkt_ < kBpf || outPkt_ < kBpf) { err = L"Invalid packet size"; dev.deconfigure(); return false; }

    unsigned slots = cfg_.inSlots;
    rbuf_ = (BYTE*)VirtualAlloc(nullptr, slots * inPkt_, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    wbuf_ = (BYTE*)VirtualAlloc(nullptr, kWSlots * outPkt_, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!rbuf_ || !wbuf_) { err = L"Out of memory"; freeAll(); return false; }
    if (!registerBuf(hIn_, epIn_, rbuf_, slots * inPkt_, &rreg_) ||
        !registerBuf(hOut_, epOut_, wbuf_, kWSlots * outPkt_, &wreg_)) {
        err = L"WinUsb_RegisterIsochBuffer failed, error " + std::to_wstring(GetLastError());
        freeAll();
        return false;
    }
    rov_.assign(slots, OVERLAPPED{});
    rdesc_.assign(slots, USBD_ISO_PACKET_DESCRIPTOR{});
    rPending_.assign(slots, false);
    for (auto& o : rov_) o.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    for (auto& o : wov_) { o = OVERLAPPED{}; o.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr); }
    wHead_ = wTail_ = 0;

    unsigned B = cfg_.bufferFrames;
    unsigned maxPktFrames = std::max(inPkt_, outPkt_) / kBpf;
    inAcc_.assign((B + 64 * maxPktFrames) * 2, 0);
    inCount_ = 0;
    outFifo_.assign((2 * B + 64 * maxPktFrames + 4096) * 2, 0);
    outR_ = 0;
    outCount_ = prefillFrames(B, cfg_.rate);     // silence already in the (zeroed) fifo
    procOut_.assign(B * 2, 0);
    nominalFrac_ = 0;
    samplePos_ = 0;

    stop_ = false;
    thread_ = CreateThread(nullptr, 0, threadEntry, this, 0, nullptr);
    if (!thread_) { err = L"Cannot create audio thread"; freeAll(); dev.deconfigure(); return false; }
    return true;
}

void Engine::stop() {
    if (!thread_) return;
    stop_ = true;
    WaitForSingleObject(thread_, 5000);
    CloseHandle(thread_);
    thread_ = nullptr;
    freeAll();
    if (dev_) dev_->deconfigure();
}

void Engine::freeAll() {
    if (rreg_) { WinUsb_UnregisterIsochBuffer(rreg_); rreg_ = nullptr; }
    if (wreg_) { WinUsb_UnregisterIsochBuffer(wreg_); wreg_ = nullptr; }
    if (rbuf_) { VirtualFree(rbuf_, 0, MEM_RELEASE); rbuf_ = nullptr; }
    if (wbuf_) { VirtualFree(wbuf_, 0, MEM_RELEASE); wbuf_ = nullptr; }
    for (auto& o : rov_) if (o.hEvent) CloseHandle(o.hEvent);
    rov_.clear();
    for (auto& o : wov_) { if (o.hEvent) CloseHandle(o.hEvent); o.hEvent = nullptr; }
}

bool Engine::submitRead(unsigned slot, bool cont) {
    ResetEvent(rov_[slot].hEvent);
    rdesc_[slot] = USBD_ISO_PACKET_DESCRIPTOR{};
    if (!WinUsb_ReadIsochPipeAsap(rreg_, slot * inPkt_, inPkt_, cont, 1, &rdesc_[slot], &rov_[slot]) &&
        GetLastError() != ERROR_IO_PENDING)
        return false;
    rPending_[slot] = true;
    return true;
}

void Engine::reapWrites(bool wait) {
    while (wTail_ != wHead_) {
        OVERLAPPED* o = &wov_[wTail_];
        if (!wait && !HasOverlappedIoCompleted(o)) break;
        DWORD got = 0;
        if (!WinUsb_GetOverlappedResult(hOut_, o, &got, TRUE) && GetLastError() != ERROR_OPERATION_ABORTED)
            stats.outErrors++;
        wTail_ = (wTail_ + 1) % kWSlots;
    }
}

// data == nullptr -> silence
static bool writePacket(WINUSB_ISOCH_BUFFER_HANDLE reg, BYTE* wbuf, ULONG outPkt, unsigned slot,
                        const BYTE* data, ULONG len, bool cont, OVERLAPPED* o) {
    BYTE* dst = wbuf + slot * outPkt;
    if (data) memcpy(dst, data, len); else memset(dst, 0, len);
    ResetEvent(o->hEvent);
    return WinUsb_WriteIsochPipeAsap(reg, slot * outPkt, len, cont, o) || GetLastError() == ERROR_IO_PENDING;
}

static bool deviceGone(DWORD e) {
    return e == ERROR_DEVICE_NOT_CONNECTED || e == ERROR_BAD_COMMAND || e == ERROR_INVALID_HANDLE ||
           e == ERROR_FILE_NOT_FOUND || e == ERROR_NO_SUCH_DEVICE;
}

void Engine::threadMain() {
    DWORD taskIdx = 0;
    HANDLE av = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIdx);
    if (av) AvSetMmThreadPriority(av, AVRT_PRIORITY_CRITICAL);
    else SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);

    LARGE_INTEGER qf; QueryPerformanceFrequency(&qf);
    const unsigned slots = cfg_.inSlots;
    const unsigned B = cfg_.bufferFrames;
    const unsigned S = cfg_.outSafetyMs;
    const unsigned outMaxFrames = outPkt_ / kBpf;
    const unsigned cap = (unsigned)outFifo_.size() / 2;
    auto nominal = [&]() { nominalFrac_ += cfg_.rate; unsigned n = nominalFrac_ / 1000; nominalFrac_ %= 1000; return n; };
    std::vector<short> pkt(outMaxFrames * 2);
    const wchar_t* fatal = nullptr;

    auto submitOut = [&](const short* data, unsigned frames, bool cont) -> bool {
        if ((wHead_ + 1) % kWSlots == wTail_) {   // ring full: wait for the oldest
            DWORD got; WinUsb_GetOverlappedResult(hOut_, &wov_[wTail_], &got, TRUE);
            wTail_ = (wTail_ + 1) % kWSlots;
        }
        if (!writePacket(wreg_, wbuf_, outPkt_, wHead_, (const BYTE*)data, frames * kBpf, cont, &wov_[wHead_]))
            return false;
        wHead_ = (wHead_ + 1) % kWSlots;
        return true;
    };
    auto rebuildOutput = [&]() -> bool {    // restart the output stream with S packets of margin
        bool ok = true;
        for (unsigned j = 0; j < S && ok; ++j) ok = submitOut(nullptr, std::min(nominal(), outMaxFrames), j > 0);
        return ok;
    };

    // start streams
    for (unsigned i = 0; i < slots; ++i)
        if (!submitRead(i, i > 0)) { fatal = L"Cannot start input stream"; break; }
    if (!fatal && !rebuildOutput()) fatal = L"Cannot start output stream";

    unsigned ri = 0, consecFail = 0;
    while (!fatal && !stop_) {
        DWORD w = WaitForSingleObject(rov_[ri].hEvent, 500);
        if (stop_) break;
        if (w != WAIT_OBJECT_0) { fatal = L"No data from the device (timeout)"; break; }

        unsigned backlog = 0;
        for (unsigned k = 1; k < slots; ++k) {
            unsigned s = (ri + k) % slots;
            if (rPending_[s] && HasOverlappedIoCompleted(&rov_[s])) ++backlog; else break;
        }
        if (backlog > stats.maxBacklog) stats.maxBacklog = backlog;

        DWORD got = 0;
        BOOL ok = WinUsb_GetOverlappedResult(hIn_, &rov_[ri], &got, FALSE);
        DWORD e = ok ? 0 : GetLastError();
        rPending_[ri] = false;
        const USBD_ISO_PACKET_DESCRIPTOR& d = rdesc_[ri];
        unsigned n;
        short* dst = &inAcc_[inCount_ * 2];
        if (ok && USBD_SUCCESS(d.Status) && d.Length >= kBpf && d.Length <= inPkt_) {
            n = d.Length / kBpf;
            memcpy(dst, rbuf_ + ri * inPkt_ + d.Offset, n * kBpf);
            consecFail = 0;
        } else {
            if (!ok && e == ERROR_OPERATION_ABORTED && stop_) break;
            n = nominal();
            memset(dst, 0, n * kBpf);
            stats.inErrors++;
            if (!ok && (deviceGone(e) || ++consecFail > 100)) { fatal = L"USB input failed (device disconnected?)"; break; }
        }
        inCount_ += n;
        stats.packetsIn++;

        if (!submitRead(ri, true)) {
            stats.inResync++;
            if (!submitRead(ri, false)) { fatal = L"Cannot restart input stream"; break; }
        }
        ri = (ri + 1) % slots;

        // ASIO callbacks
        while (inCount_ >= B) {
            LARGE_INTEGER t0, t1;
            QueryPerformanceCounter(&t0);
            proc_->process(inAcc_.data(), procOut_.data(), B, samplePos_);
            QueryPerformanceCounter(&t1);
            unsigned us = (unsigned)((t1.QuadPart - t0.QuadPart) * 1000000 / qf.QuadPart);
            if (us > stats.maxCallbackUs) stats.maxCallbackUs = us;
            samplePos_ += B;
            stats.callbacks++;
            inCount_ -= B;
            memmove(inAcc_.data(), inAcc_.data() + B * 2, inCount_ * kBpf);
            for (unsigned f = 0; f < B; ++f) {
                if (outCount_ >= cap) break;
                unsigned wpos = (outR_ + outCount_) % cap;
                outFifo_[wpos * 2] = procOut_[f * 2];
                outFifo_[wpos * 2 + 1] = procOut_[f * 2 + 1];
                ++outCount_;
            }
        }

        // one output packet per input packet, same size (rates are locked to the bus clock)
        unsigned on = std::min(n, outMaxFrames);
        for (unsigned f = 0; f < on; ++f) {
            if (outCount_) {
                pkt[f * 2] = outFifo_[outR_ * 2];
                pkt[f * 2 + 1] = outFifo_[outR_ * 2 + 1];
                outR_ = (outR_ + 1) % cap; --outCount_;
            } else {
                pkt[f * 2] = pkt[f * 2 + 1] = 0;
                if (f == 0) stats.outErrors++;
            }
        }
        reapWrites(false);
        unsigned q = writesPending();
        if (q < stats.minOutQueue) stats.minOutQueue = q;
        bool sent = q > 0 && submitOut(pkt.data(), on, true);
        if (!sent) {
            stats.outResync++;
            if (!rebuildOutput() || !submitOut(pkt.data(), on, true)) stats.outErrors++;
        }
    }

    WinUsb_AbortPipe(hIn_, epIn_);
    WinUsb_AbortPipe(hOut_, epOut_);
    for (unsigned s = 0; s < slots; ++s)
        if (rPending_[s]) { DWORD got; WinUsb_GetOverlappedResult(hIn_, &rov_[s], &got, TRUE); rPending_[s] = false; }
    reapWrites(true);
    if (av) AvRevertMmThreadCharacteristics(av);
    if (fatal && proc_) proc_->onFatal(fatal);
}
