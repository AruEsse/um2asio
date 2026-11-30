#include "usbdev.h"
#include <setupapi.h>
#include <cfgmgr32.h>
#include <objbase.h>
#include <algorithm>
#include <cwchar>
#include <cstdio>

#pragma comment(lib, "winusb.lib")
#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "advapi32.lib")

// Fixed interface GUID used by our own INF (Zadig generates its own; we read it from the registry).
static const GUID kUm2InterfaceGuid =
    {0xB5E5C1A2, 0x7F3D, 0x4C1E, {0x9A, 0x62, 0x29, 0x02, 0xA5, 0xB0, 0xC0, 0xDE}};

static const wchar_t* kIds[] = {L"VID_08BB&PID_2902", L"VID_08BB&PID_2900"};

bool StreamAlt::supports(unsigned rate) const {
    if (!valid) return false;
    if (continuous) return rate >= minRate && rate <= maxRate;
    return std::find(rates.begin(), rates.end(), rate) != rates.end();
}

static std::wstring upper(std::wstring s) {
    for (auto& c : s) c = (wchar_t)towupper(c);
    return s;
}

static bool matchesUm2(const std::wstring& id) {
    std::wstring u = upper(id);
    for (auto k : kIds) if (u.find(k) != std::wstring::npos) return true;
    return false;
}

// Collect interface GUIDs registered for a device node (WinUSB "DeviceInterfaceGUIDs").
static std::vector<GUID> readInterfaceGuids(HDEVINFO di, SP_DEVINFO_DATA* dd) {
    std::vector<GUID> out;
    HKEY k = SetupDiOpenDevRegKey(di, dd, DICS_FLAG_GLOBAL, 0, DIREG_DEV, KEY_READ);
    if (k == INVALID_HANDLE_VALUE) return out;
    const wchar_t* names[] = {L"DeviceInterfaceGUIDs", L"DeviceInterfaceGUID"};
    for (auto name : names) {
        wchar_t buf[1024];
        DWORD type = 0, sz = sizeof(buf) - 4;
        if (RegQueryValueExW(k, name, nullptr, &type, (BYTE*)buf, &sz) != ERROR_SUCCESS) continue;
        buf[sz / 2] = 0; buf[sz / 2 + 1] = 0;
        for (wchar_t* p = buf; *p; p += wcslen(p) + 1) {
            GUID g;
            if (SUCCEEDED(CLSIDFromString(p, &g))) out.push_back(g);
        }
    }
    RegCloseKey(k);
    return out;
}

static bool interfacePathFor(const GUID& g, const wchar_t* instanceId, std::wstring& path) {
    HDEVINFO di = SetupDiGetClassDevsW(&g, instanceId, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (di == INVALID_HANDLE_VALUE) return false;
    bool ok = false;
    SP_DEVICE_INTERFACE_DATA ifd = {sizeof(ifd)};
    if (SetupDiEnumDeviceInterfaces(di, nullptr, &g, 0, &ifd)) {
        DWORD need = 0;
        SetupDiGetDeviceInterfaceDetailW(di, &ifd, nullptr, 0, &need, nullptr);
        std::vector<BYTE> mem(need + 16);
        auto det = (SP_DEVICE_INTERFACE_DETAIL_DATA_W*)mem.data();
        det->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if (SetupDiGetDeviceInterfaceDetailW(di, &ifd, det, need, nullptr, nullptr)) {
            path = det->DevicePath;
            ok = true;
        }
    }
    SetupDiDestroyDeviceInfoList(di);
    return ok;
}

bool FindUm2DevicePath(std::wstring& path, std::wstring& err) {
    HDEVINFO di = SetupDiGetClassDevsW(nullptr, L"USB", nullptr, DIGCF_ALLCLASSES | DIGCF_PRESENT);
    if (di == INVALID_HANDLE_VALUE) { err = L"SetupDiGetClassDevs failed"; return false; }
    std::wstring otherService;
    bool found = false;
    SP_DEVINFO_DATA dd = {sizeof(dd)};
    for (DWORD i = 0; !found && SetupDiEnumDeviceInfo(di, i, &dd); ++i) {
        wchar_t inst[512];
        if (!SetupDiGetDeviceInstanceIdW(di, &dd, inst, 512, nullptr)) continue;
        if (!matchesUm2(inst)) continue;
        wchar_t svc[128] = {};
        SetupDiGetDeviceRegistryPropertyW(di, &dd, SPDRP_SERVICE, nullptr, (BYTE*)svc, sizeof(svc) - 2, nullptr);
        if (_wcsicmp(svc, L"WinUSB") != 0) {
            // composite parent (usbccgp) or the old driver: remember for the error message
            if (_wcsicmp(svc, L"usbccgp") != 0 && svc[0]) otherService = svc;
            continue;
        }
        auto guids = readInterfaceGuids(di, &dd);
        guids.push_back(kUm2InterfaceGuid);
        for (auto& g : guids)
            if (interfacePathFor(g, inst, path)) { found = true; break; }
    }
    SetupDiDestroyDeviceInfoList(di);
    if (!found) {
        if (!otherService.empty())
            err = L"UM2 found, but it uses driver '" + otherService +
                  L"'. Bind WinUSB to it (see README, Zadig).";
        else
            err = L"UM2 (VID 08BB PID 2902) with WinUSB driver not found.";
    }
    return found;
}

bool UsbDevice::open(std::wstring& err) {
    close();
    if (!FindUm2DevicePath(path, err)) return false;
    dev_ = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                       nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr);
    if (dev_ == INVALID_HANDLE_VALUE) {
        err = L"Cannot open UM2 (in use by another program?) error " + std::to_wstring(GetLastError());
        return false;
    }
    if (!WinUsb_Initialize(dev_, &first_)) {
        err = L"WinUsb_Initialize failed, error " + std::to_wstring(GetLastError());
        close();
        return false;
    }
    USB_INTERFACE_DESCRIPTOR id;
    if (WinUsb_QueryInterfaceSettings(first_, 0, &id)) firstIf_ = id.bInterfaceNumber;
    for (UCHAR i = 0; i < 16; ++i) {
        WINUSB_INTERFACE_HANDLE h;
        if (!WinUsb_GetAssociatedInterface(first_, i, &h)) break;
        assoc_.push_back(h);
    }
    USB_DEVICE_DESCRIPTOR dd;
    ULONG got = 0;
    if (WinUsb_GetDescriptor(first_, USB_DEVICE_DESCRIPTOR_TYPE, 0, 0, (PUCHAR)&dd, sizeof(dd), &got)) {
        vid = dd.idVendor; pid = dd.idProduct;
    }
    if (!parseConfig(err)) { close(); return false; }
    return true;
}

void UsbDevice::close() {
    for (auto h : assoc_) WinUsb_Free(h);
    assoc_.clear();
    if (first_) { WinUsb_Free(first_); first_ = nullptr; }
    if (dev_ != INVALID_HANDLE_VALUE) { CloseHandle(dev_); dev_ = INVALID_HANDLE_VALUE; }
    out = StreamAlt(); in = StreamAlt();
    featureUnits_.clear();
    config_.clear();
}

WINUSB_INTERFACE_HANDLE UsbDevice::handleFor(int ifNum) const {
    if (ifNum == firstIf_) return first_;
    int idx = ifNum - firstIf_ - 1;
    if (idx >= 0 && idx < (int)assoc_.size()) return assoc_[idx];
    return nullptr;
}

static unsigned rd24(const UCHAR* p) { return p[0] | (p[1] << 8) | (p[2] << 16); }

// Score an alt setting: prefer 16-bit stereo PCM.
static int score(const StreamAlt& a) {
    if (!a.valid || a.ep == 0) return -1;
    int s = 0;
    if (a.channels == 2) s += 10;
    if (a.subframe == 2 && a.bits == 16) s += 5;
    return s;
}

bool UsbDevice::parseConfig(std::wstring& err) {
    USB_CONFIGURATION_DESCRIPTOR cd;
    ULONG got = 0;
    if (!WinUsb_GetDescriptor(first_, USB_CONFIGURATION_DESCRIPTOR_TYPE, 0, 0, (PUCHAR)&cd, sizeof(cd), &got)) {
        err = L"Cannot read configuration descriptor";
        return false;
    }
    config_.resize(cd.wTotalLength);
    if (!WinUsb_GetDescriptor(first_, USB_CONFIGURATION_DESCRIPTOR_TYPE, 0, 0, config_.data(),
                              (ULONG)config_.size(), &got)) {
        err = L"Cannot read full configuration descriptor";
        return false;
    }
    config_.resize(got);

    StreamAlt cur;
    int curClass = -1, curSub = -1;
    auto commit = [&]() {
        if (curClass == 1 && curSub == 2 && cur.valid && cur.ep) {
            StreamAlt& dst = (cur.ep & 0x80) ? in : out;
            if (score(cur) > score(dst)) dst = cur;
        }
    };
    size_t i = 0;
    while (i + 2 <= config_.size()) {
        const UCHAR* d = &config_[i];
        UCHAR len = d[0], type = d[1];
        if (len < 2 || i + len > config_.size()) break;
        if (type == USB_INTERFACE_DESCRIPTOR_TYPE && len >= 9) {
            commit();
            cur = StreamAlt();
            cur.ifNum = d[2]; cur.alt = d[3];
            curClass = d[5]; curSub = d[6];
            if (curClass == 1 && curSub == 1) controlIf_ = d[2];
        } else if (type == 0x24 && curClass == 1) {      // CS_INTERFACE
            UCHAR sub = d[2];
            if (curSub == 1 && sub == 0x06 && len >= 4) {           // FEATURE_UNIT
                featureUnits_.push_back(d[3]);
            } else if (curSub == 2 && sub == 0x02 && len >= 8 && d[3] == 1) { // FORMAT_TYPE I
                cur.valid = true;
                cur.channels = d[4]; cur.subframe = d[5]; cur.bits = d[6];
                UCHAR n = d[7];
                if (n == 0 && len >= 14) { cur.continuous = true; cur.minRate = rd24(d + 8); cur.maxRate = rd24(d + 11); }
                for (UCHAR k = 0; k < n && 8 + 3 * k + 3 <= len; ++k) cur.rates.push_back(rd24(d + 8 + 3 * k));
            }
        } else if (type == USB_ENDPOINT_DESCRIPTOR_TYPE && len >= 7) {
            if (curClass == 1 && curSub == 2 && (d[3] & 3) == 1) { // isochronous data endpoint
                cur.ep = d[2]; cur.epAttr = d[3]; cur.maxPacket = d[4] | (d[5] << 8);
            }
        } else if (type == 0x25 && len >= 4) {                   // CS_ENDPOINT
            cur.freqControl = (d[3] & 1) != 0;
        }
        i += len;
    }
    commit();
    if (!out.valid || !in.valid) {
        err = L"UM2 descriptors: missing playback or record stream";
        return false;
    }
    if (out.subframe != 2 || in.subframe != 2) {
        err = L"Only 16-bit streams are supported";
        return false;
    }
    if (!handleFor(out.ifNum) || !handleFor(in.ifNum)) {
        err = L"WinUSB does not expose the audio streaming interfaces (bind WinUSB to the whole device)";
        return false;
    }
    return true;
}

bool UsbDevice::setRate(const StreamAlt& s, unsigned rate, std::wstring& err) {
    if (!s.freqControl) return true;
    UCHAR data[3] = {(UCHAR)rate, (UCHAR)(rate >> 8), (UCHAR)(rate >> 16)};
    WINUSB_SETUP_PACKET sp = {};
    sp.RequestType = 0x22;   // host->device, class, endpoint
    sp.Request = 0x01;       // SET_CUR
    sp.Value = 0x0100;       // SAMPLING_FREQ_CONTROL
    sp.Index = s.ep;
    sp.Length = 3;
    ULONG got = 0;
    if (!WinUsb_ControlTransfer(handleFor(s.ifNum), sp, data, 3, &got, nullptr)) {
        err = L"SET_CUR sample rate failed, error " + std::to_wstring(GetLastError());
        return false;
    }
    return true;
}

void UsbDevice::unmuteFeatureUnits() {
    // Best effort: mute off, volume 0 dB on master and both channels.
    for (int unit : featureUnits_) {
        for (UCHAR ch = 0; ch <= 2; ++ch) {
            WINUSB_SETUP_PACKET sp = {};
            sp.RequestType = 0x21; sp.Request = 0x01;
            sp.Index = (USHORT)((unit << 8) | controlIf_);
            ULONG got;
            UCHAR mute = 0;
            sp.Value = (USHORT)((0x01 << 8) | ch); sp.Length = 1;
            WinUsb_ControlTransfer(first_, sp, &mute, 1, &got, nullptr);
            UCHAR vol[2] = {0, 0};
            sp.Value = (USHORT)((0x02 << 8) | ch); sp.Length = 2;
            WinUsb_ControlTransfer(first_, sp, vol, 2, &got, nullptr);
        }
    }
}

bool UsbDevice::configure(unsigned rate, std::wstring& err) {
    if (!in.supports(rate) || !out.supports(rate)) {
        err = L"Sample rate " + std::to_wstring(rate) + L" not supported by the device";
        return false;
    }
    if (!WinUsb_SetCurrentAlternateSetting(handleFor(out.ifNum), (UCHAR)out.alt) ||
        !WinUsb_SetCurrentAlternateSetting(handleFor(in.ifNum), (UCHAR)in.alt)) {
        err = L"Cannot select streaming alternate setting, error " + std::to_wstring(GetLastError());
        return false;
    }
    if (!setRate(out, rate, err) || !setRate(in, rate, err)) return false;
    unmuteFeatureUnits();
    return true;
}

void UsbDevice::deconfigure() {
    if (!isOpen()) return;
    if (auto h = handleFor(out.ifNum)) WinUsb_SetCurrentAlternateSetting(h, 0);
    if (auto h = handleFor(in.ifNum)) WinUsb_SetCurrentAlternateSetting(h, 0);
}

std::wstring UsbDevice::describe() const {
    wchar_t b[1024];
    auto one = [&](const wchar_t* name, const StreamAlt& s) {
        std::wstring r;
        swprintf(b, 1024, L"%s: if %d alt %d ep 0x%02X maxPacket %u sync %u, %d ch %d-bit, freqCtl %d, rates:",
                 name, s.ifNum, s.alt, s.ep, s.maxPacket, (s.epAttr >> 2) & 3, s.channels, s.bits, s.freqControl);
        r = b;
        if (s.continuous) { swprintf(b, 1024, L" %u-%u", s.minRate, s.maxRate); r += b; }
        for (auto x : s.rates) { swprintf(b, 1024, L" %u", x); r += b; }
        return r + L"\n";
    };
    swprintf(b, 1024, L"Device %04X:%04X, first interface %d, %zu associated\n", vid, pid, firstIf_, assoc_.size());
    std::wstring head = b;
    std::wstring p = one(L"Playback", out);
    std::wstring r = one(L"Record", in);
    return head + p + r;
}
