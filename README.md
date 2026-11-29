# libj2534_mongoose

A native **Linux** and **Windows** [SAE J2534-1](https://en.wikipedia.org/wiki/SAE_J2534) v04.04
PassThru driver for the **Drew Technologies MongoosePro GM II**
(`USB 18e1:0107`), written in plain C.

The vendor ships a Windows-only driver (`monpa432.dll`) and has no Linux
support, and current Windows blocks the vendor's kernel driver as untrusted.
This is a clean-room reimplementation of its wire protocol that makes the cable
work with J2534 applications on Linux, and on Windows through Microsoft's own
USB serial driver (see [Windows](#windows)). It has been verified talking
KWP2000 over K-line to a Saab 9-5 body module (DICE) on a bench.

- **No libusb, no kernel-driver juggling, no udev rule.** The Mongoose exposes
  a USB CDC-ACM interface that the in-tree `cdc_acm` driver binds automatically
  as `/dev/ttyACM*`. This driver just talks to that serial node.
- **One C file, pthreads, nothing else.** Builds to a single `.so`, or a
  single `.dll` with MinGW.
- **The full J2534 API, not just CAN.** HS-CAN, MS-CAN, GM single-wire CAN,
  ISO15765, ISO9141 and ISO14230, including pin-switched (`_PS`) variants,
  device-side periodic messages and K-line init.

> ⚠️ **This software talks to vehicle control modules.** Reading, writing, or
> reflashing an ECU can render it inoperable. Provided **as is, with no
> warranty**. You are solely responsible for how you use it.

## Requirements

- Linux with the `cdc_acm` module (standard on every desktop distro).
- A C compiler and pthreads.
- Permission to open the serial node. Add yourself to the `dialout` or `uucp`
  group:
  ```sh
  sudo usermod -aG uucp $USER   # or dialout, depending on your distro; log out/in
  ```
- **Power on the vehicle connector.** The device refuses to open without
  battery voltage on pin 16 (`PassThruOpen` fails with
  `no voltage on the vehicle connector`).

## Build & install

```sh
make            # -> libj2534_mongoose.so
make install    # -> ~/.passthru/libj2534_mongoose.so + ~/.passthru/mongoose.json
```

`make install` follows the de-facto Linux J2534 convention: the `.so` and a
`mongoose.json` descriptor land in `~/.passthru/`, where J2534 applications
look them up. No files are installed system-wide and no root is needed.

## Use

Point your J2534 application at the driver. Apps that scan
`~/.passthru/*.json` find it automatically via the descriptor's `FUNCTION_LIB`.
The `PassThru*` exports are plain cdecl with a 32-bit `unsigned long` ABI,
matching every other Linux J2534 driver. The Windows DLL exports them
`__stdcall` with undecorated names, like every Windows J2534 DLL.

`PassThruOpen` picks the device in this order:

1. `pName`, if it is a `/dev/...` path;
2. `$MONGOOSE_PORT`;
3. the first `/dev/serial/by-id/` entry naming Drew or Mongoose.

```sh
MONGOOSE_PORT=/dev/ttyACM1 ./your-app
```

### Windows

Windows blocks the vendor's kernel driver (`dtmonpro.sys`) as untrusted, so on
a current Windows the cable has no working driver and shows up as an unknown
device. Microsoft's own USB serial driver (`usbser.sys`) turns it into a COM
port, and this DLL talks to that port.

1. Install the serial driver once with [Zadig](https://zadig.akeo.ie): Options,
   List All Devices, pick the device with USB ID `18E1 0107`, choose
   **USB Serial (CDC)** (not WinUSB) and click Install Driver. It then shows
   under Ports as `USB Serial Device (COMn)`. This replaces the vendor driver
   on that PC.
2. Build the installer (needs `i686-w64-mingw32-gcc`, `x86_64-w64-mingw32-gcc`
   and NSIS):
   ```sh
   make dist/libj2534_mongoose-setup.exe
   ```
3. Run it on the Windows PC as administrator and pick the 32-bit driver, the
   64-bit driver or both (both by default; a silent `/S` install gets both).
   The DLLs go to `C:\Program Files\libj2534_mongoose\`, and each is registered
   as "MongoosePro GM II (libj2534_mongoose)" under
   `HKLM\SOFTWARE\PassThruSupport.04.04` in its own registry view, so 32-bit
   applications (which read `WOW6432Node`) get the 32-bit DLL and 64-bit ones
   the 64-bit DLL. Uninstall it from Settings, Apps. The installer is not
   code-signed, so SmartScreen warns the first time (More info, Run anyway).

`PassThruOpen` picks the port in this order: `pName` if it is `COMn`, then the
`MONGOOSE_PORT` environment variable (`COM5`), then the COM port of the first
connected `USB\VID_18E1&PID_0107` device. A port held by another program gives
`ERR_DEVICE_IN_USE`.

If it doesn't find the cable, `make dist/mongoose-probe.exe` builds a probe
to run on that PC: it prints every USB device with VID 18E1 and its COM port as
the DLL's lookup sees them, then the result and error text of `PassThruOpen`
through the installed DLL.

`make windows` builds just the two DLLs. `test_bench.py` runs on Windows too,
with the DLL next to it (the 64-bit one under a 64-bit Python). `test_fake.py`
needs a pty and is Linux only.

### Supported protocols

| ProtocolID | Pins (J1962) | Notes |
|---|---|---|
| `CAN`, `ISO15765` | 6 / 14 | HS-CAN |
| `CAN_PS`, `ISO15765_PS` | 6 / 14, 3 / 11, 12 / 13 | 3/11 and 12/13 are the MS-CAN controller |
| `SW_CAN_PS`, `SW_ISO15765_PS` | 1 | GM single-wire CAN, with `SW_CAN_HS` / `SW_CAN_NS` |
| `ISO9141`, `ISO14230` | 7 / 15 (K / L) | `ISO9141_K_LINE_ONLY` drops the L line |
| `ISO9141_PS`, `ISO14230_PS` | K on 3, 6, 7, 8, 9, 12 or 13 | L on 15 only together with K on 7 |
| `J1850VPW`, `J1850VPW_PS` | 2 | GM Class 2, 10400 or 41600 (4x); received frames keep the CRC as extra data |

`_PS` channels are unpinned until you `SET_CONFIG` the `J1962_PINS` parameter.

### Tests

Two standalone Python checks drive the `.so` through `ctypes`. No
application is needed.

```sh
make
python3 test_fake.py          # no hardware: a fake Mongoose on a pty
python3 test_bench.py [0x41]  # real device on a K-line bench, read-only KWP
```

- **`test_fake.py`** emulates the firmware on a pseudo-terminal and asserts the
  exact wire bytes for the paths a K-line bench cannot reach: HS-CAN, MS-CAN,
  SW-CAN, ISO15765 segmentation and reassembly, flow-control filters,
  loopback, controller sharing, and device loss.
- **`test_bench.py`** runs against a real Mongoose on a powered vehicle or
  bench with an ISO14230 module at the given address (default `0x41`, the Saab
  9-5 DICE). It covers FAST_INIT, TesterPresent, periodic messages,
  GET/SET_CONFIG, READ_VBATT and error paths. It only sends
  StartCommunication, TesterPresent and StopCommunication, and never writes to
  the module.

Both print `ok` per step and `PASS` at the end, and exit non-zero on the first
failure.

### Debugging

`PassThruGetLastError` always carries a specific reason, for example
`hardware for protocol 0x8004 is busy (MS-CAN and SW-CAN share one controller)`,
`no flow control filter matches message 0` or `device: <firmware text> (0x…)`.
If the USB link drops, every later call returns `ERR_DEVICE_NOT_CONNECTED` with
the cause (`device lost: poll: hangup`), and the driver logs it once to
stderr.

## Status

✅ verified on hardware · 🧪 verified against the fake device only ·
⚠️ implemented, untested

| J2534 call | State |
|---|---|
| `PassThruOpen` / `PassThruClose` | ✅ full vendor handshake, finds the unit via `/dev/serial/by-id` |
| `PassThruReadVersion` | ✅ real firmware version from the board-info record |
| `PassThruConnect` / `PassThruDisconnect` | ✅ ISO14230 · 🧪 CAN, CAN_PS, SW_CAN_PS, ISO15765 |
| `PassThruReadMsgs` / `PassThruWriteMsgs` | ✅ K-line · 🧪 CAN, SW-CAN, ISO15765 multi-frame |
| `PassThruStartMsgFilter` / `PassThruStopMsgFilter` | ✅ pass (K-line) · 🧪 pass/block (CAN), flow control (ISO15765) |
| `PassThruStartPeriodicMsg` / `PassThruStopPeriodicMsg` | ✅ device-side, 10 per channel |
| `PassThruIoctl`: `READ_VBATT`, `GET_CONFIG`, `SET_CONFIG`, `FAST_INIT` | ✅ |
| `SET_CONFIG` `J1962_PINS` / `LOOPBACK`, ioctl `SW_CAN_HS` / `SW_CAN_NS` | 🧪 |
| `PassThruIoctl`: `FIVE_BAUD_INIT`, `CLEAR_*`, `READ_PROG_VOLTAGE` | ⚠️ |
| `PassThruSetProgrammingVoltage` | ⚠️ pin 15 short-to-ground only (see below) |
| J1850VPW receive | ✅ 1x, frames from another VPW node arrive with their CRC at `ExtraDataIndex` |
| J1850VPW transmit, 4x | ⚠️ nothing reaches pin 2 on the bench unit, see below |
| `CAN_MIXED_FORMAT` | ⛔ honest `ERR_NOT_SUPPORTED` |
| Windows DLL | ⚠️ builds, not run on Windows yet (wine can't emulate overlapped serial I/O on a pty, so there is no fake-device test for it) |

Unimplemented calls return `ERR_NOT_SUPPORTED` rather than pretending to work.
**CAN reports from real hardware are the most useful contribution right now.**

## Hardware limits (not bugs)

- **MS-CAN and SW-CAN share one controller.** Only one of `CAN_PS` on 3/11 or
  12/13 and `SW_CAN_PS` can be open at a time. The second gets
  `ERR_CHANNEL_IN_USE`.
- **One channel per controller elsewhere too.** `CAN` and `ISO15765` on 6/14
  share the HS-CAN controller, and ISO9141 and ISO14230 share the K-line.
- **No programming voltage supply.** The GM II's only switchable pin resource
  is pin 15 short-to-ground (`SHORT_TO_GROUND` / `VOLTAGE_OFF`). Any other
  voltage returns `ERR_PIN_INVALID`.
- **No J1850 PWM.** The GM II has no PWM resource. J1850 VPW is there (resource
  0x0101 on pin 2, its own hardware unit), but on the bench unit only receive
  works so far: a write gets device code 0x118 (iMsgTimeout), then 0x103, and
  a second VPW node logging every edge on pin 2 saw the bus never move. The
  driver sends what `monpa432.dll` sends (same open, pin and outbound frames),
  so whether Drew's own stack transmits on this unit is the open question.
- **Off-table CAN bit rates transmit but do not receive.** The Windows DLL
  whitelists 33.3k to 1M; this driver passes any rate through. At 615384
  (Trionic 5) the unit transmits and gets ACKed, but the firmware forwards no
  received frames. The host cannot fix this.
- **No firmware update.** Firmware images ship encrypted and are decrypted by
  the device bootloader. A wrong write can brick the unit, so the driver does
  not implement it.

## How it works

The Mongoose speaks a little-endian binary protocol over the CDC serial link
at 115200 8N1:

```
frame = [u16 len][u16 len ^ 0x51E6] body[len]
body  = [u16 dest][u16 src][u16 cmd][u16 seq][u16 msg#][u16 0][args…]
```

Every protocol and pin combination maps to a device **resource word**:
`0x0501` HS-CAN, `0x1501` MS-CAN, `0x1701` SW-CAN, `0x0301` / `0x0401` K-line.
Commands are addressed to that word. Replies echo the sequence number with
`cmd | 0x8000` and a status code, and received frames arrive unsolicited,
routed by their source word. A reader thread demultiplexes both into
per-channel queues.

Details that took disassembly to settle:

1. **The check word is not a magic `0x51`.** It is `len ^ 0x51E6`, which only
   *looks* constant for frames under 256 bytes.
2. **The device segments ISO15765 on transmit but not on receive.** It sends
   flow control itself, then hands SF/FF/CF frames up raw. The host does the
   reassembly, as the DLL does, and an ISO15765 channel silently opens a
   companion raw-CAN resource for it.
3. **Filters and periodic messages live on the device.** They are objects
   added and removed with one command family; the driver keeps the device's
   handle for each.
4. **K-line frames arrive with their checksum.** The driver verifies and strips
   it, and sets `P2_MAX` on every K-line connect as the DLL does.

## Project layout

| File | Purpose |
|---|---|
| `mongoose.c` | Everything: serial transport, reader thread, resource mapping, the 14 J2534 exports |
| `j2534.h` | J2534 types, enums, and prototypes (32-bit ABI, plus the J2534-2 bits the GM II uses) |
| `mongoose.json` | `~/.passthru` device descriptor |
| `test_fake.py` | No-hardware test against a fake device on a pty |
| `test_bench.py` | Hardware test on a K-line bench |
| `win/libj2534_mongoose.nsi` | Windows installer (NSIS) |
| `win/probe.c` | Windows diagnostic: port lookup and `PassThruOpen` result |
| `Makefile` | Build / install / clean |

## Contributing

Bug reports and hardware test results are welcome, especially **anything on
CAN, SW-CAN or ISO15765** (the 🧪 rows above) and the calls marked ⚠️. Include
your firmware version from `PassThruReadVersion` and the
`PassThruGetLastError` text.

## License

Apache-2.0. See [LICENSE](LICENSE) and [NOTICE](NOTICE).

**Not affiliated with Drew Technologies.** This is an independent, clean-room
interoperability project. "Drew Technologies", "DrewTech" and "Mongoose" are
used only nominatively, to state which hardware the driver is compatible with.
No vendor code or binaries are included.
