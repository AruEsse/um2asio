// UM2 / PCM2902 access through WinUSB (user mode).
#pragma once
#include <windows.h>
#include <winusb.h>
#include <string>
#include <vector>

struct StreamAlt {
    bool valid = false;
    int ifNum = -1;          // bInterfaceNumber
    int alt = -1;            // bAlternateSetting
    UCHAR ep = 0;            // bEndpointAddress
    USHORT maxPacket = 0;    // wMaxPacketSize
    UCHAR epAttr = 0;        // bmAttributes (sync type bits 3..2)
    bool freqControl = false;// CS endpoint: sampling frequency control supported
    int channels = 0;
    int subframe = 0;        // bytes per sample
    int bits = 0;
    bool continuous = false;
    unsigned minRate = 0, maxRate = 0;
    std::vector<unsigned> rates;
    bool supports(unsigned rate) const;
};

class UsbDevice {
public:
    ~UsbDevice() { close(); }
    bool open(std::wstring& err);
    void close();
    bool isOpen() const { return dev_ != INVALID_HANDLE_VALUE; }

    // Select streaming alt settings and program the sample rate.
    bool configure(unsigned rate, std::wstring& err);
    // Back to zero-bandwidth alt settings.
    void deconfigure();

    WINUSB_INTERFACE_HANDLE handleFor(int ifNum) const;
    std::wstring describe() const;   // human-readable descriptor summary

    StreamAlt out, in;
    USHORT vid = 0, pid = 0;
    std::wstring path;

private:
    bool parseConfig(std::wstring& err);
    bool setRate(const StreamAlt& s, unsigned rate, std::wstring& err);
    void unmuteFeatureUnits();

    HANDLE dev_ = INVALID_HANDLE_VALUE;
    WINUSB_INTERFACE_HANDLE first_ = nullptr;
    int firstIf_ = 0;
    std::vector<WINUSB_INTERFACE_HANDLE> assoc_;   // index i -> interface firstIf_+1+i
    std::vector<int> featureUnits_;
    int controlIf_ = 0;
    std::vector<UCHAR> config_;
};

bool FindUm2DevicePath(std::wstring& path, std::wstring& err);
