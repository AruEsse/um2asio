# UM2 ASIO

**A low-latency, open-source ASIO driver for the Behringer UM2 and other TI PCM2902 USB audio interfaces, for Windows 10/11.**

*[Versione italiana](README.it.md)*

The official Behringer/Ploytec ASIO driver dates from 2009. At low latency on modern PCs (xHCI USB 3 controllers) it
starts dropping packets after a couple of minutes, with crackles that do not go away. ASIO4ALL is stable, but its
latency is much higher. UM2 ASIO is a small user-mode driver built on Microsoft's in-box WinUSB isochronous API. It
needs no kernel driver, no test-signing, and no third-party services.

- **2 ms input / 5 ms output** at a 48-sample buffer (48 kHz), plus about 1 ms of converter delay
- **10 minutes of stress testing with zero errors** on the machine where the old driver failed after 2 minutes
- Recovers automatically: a late PC causes at most a 1 ms gap, never a stuck stream
- Control panel with live dropout counters, plus a log file

![Control panel](docs/panel.png)

## Supported devices

| Device | Status |
|---|---|
| Behringer UM2 (USB ID `08BB:2902`) | Tested |
| Other PCM2902-based interfaces with ID `08BB:2902`, e.g. Behringer UCA202 / UCA222 | Should work, untested. Reports welcome |

## Why the old driver crackles

Reverse engineering of `busb2902.sys` (Ploytec 2.8.40) shows the cause. In the 1 ms modes ("highspeed", "rapid") the
driver keeps only **3–4 isochronous transfers** scheduled ahead, with explicit frame numbers. On the Microsoft xHCI
stack, a DPC-latency spike of a few milliseconds makes it miss its frames. The driver then resyncs, drops data, and
zero-fills packets. Over a couple of minutes such a spike is almost certain.

UM2 ASIO keeps two queues apart:

- **Input queue (16 ms deep).** Every 1 ms packet is delivered the moment it completes, so a deep queue adds **no
  latency** and absorbs long stalls.
- **Output margin (4 ms by default, adjustable).** This is the only part of the design where safety costs latency, and
  it is a knob you control.

Output packet sizes mirror the input packets, which follow the device's own clock (asynchronous capture, adaptive
playback). This keeps the two directions locked without resampling. The audio thread runs under MMCSS "Pro Audio".

## Limitations

- **ASIO only.** With WinUSB bound, the device no longer shows up as a Windows sound device.
- **One application at a time.**
- **48 kHz only for now.** The selected capture alt setting is 48 kHz-only.

## Installation

1. Download the latest [release](../../releases) and unzip it.
2. Bind **WinUSB** to the device with [Zadig](https://zadig.akeo.ie/):
   1. Choose *Options → List All Devices*.
   2. Select the entry with USB ID `08BB 2902`. It may be called "USB Audio CODEC", or carry the Ploytec driver name.
      If you see a "Composite Parent", pick that one, not an "Interface" entry.
   3. Choose **WinUSB**, then click *Replace Driver*.
3. Check the binding: `bin\um2test.exe --info` should print the playback and record descriptors.
4. In an **administrator** PowerShell, run:
   ```powershell
   powershell -ExecutionPolicy Bypass -File .\install.ps1
   ```
5. Select **UM2 ASIO** in your DAW and set the project to 48 kHz.

To uninstall, run `.\install.ps1 -Uninstall`. Then, in Device Manager, uninstall the device with *Attempt to remove the
driver* ticked, and re-plug it. Windows goes back to its own driver, or you can reinstall the Behringer one.

## Testing without a DAW

```powershell
bin\um2test.exe --seconds 600 --buffer 48 --safety 4      # stress test, prints counters every 5 s
bin\um2test.exe --seconds 20 --loopback                    # round-trip latency (cable from OUT to IN)
bin\asiohost.exe --seconds 60 --buffer 48 --thru           # full ASIO path, input routed to output
powershell -ExecutionPolicy Bypass -File .\test-um2.ps1    # all of the above, results saved to .\results
```

Test results on an AMD xHCI USB 3.1 controller, 48-sample buffer, 10 minutes each:

| Output margin | Input errors | Output dropouts | Log |
|---|---|---|---|
| 3 ms | 0 | 1 | [stress-600s-3ms.txt](docs/tests/stress-600s-3ms.txt) |
| 4 ms | 0 | 0 | [stress-600s-4ms.txt](docs/tests/stress-600s-4ms.txt) |

## Building

You need Visual Studio 2022 Build Tools (MSVC and the Windows SDK). Run `build.bat`. It produces `bin\um2asio64.dll`,
`bin\um2asio32.dll`, `bin\um2test.exe` and `bin\asiohost.exe`. The ASIO interface is declared in `src/asio.h`, so the
Steinberg SDK is not required.

| File | Contents |
|---|---|
| `src/usbdev.cpp` | Device discovery, descriptor parsing, alt settings |
| `src/engine.cpp` | Isochronous streaming engine |
| `src/driver.cpp` | ASIO COM object and control panel |

## License

[MIT](LICENSE). ASIO is a trademark of Steinberg Media Technologies GmbH. This project is not affiliated with Behringer,
Ploytec or Steinberg.
