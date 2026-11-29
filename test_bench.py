#!/usr/bin/env python3
"""Hardware check for the driver on a K-line bench (read-only KWP).

    make && python3 test_bench.py [target=0x41]

Needs a Mongoose on a powered vehicle/bench with an ISO14230 module at
`target` (Saab 9-5 DICE = 0x41). Exits non-zero on the first failure.
On Windows it loads libj2534_mongoose.dll from this folder, or
libj2534_mongoose64.dll under a 64-bit Python.
"""
import ctypes as C
import os
import sys
import time

TGT = int(sys.argv[1], 0) if len(sys.argv) > 1 else 0x41
here = os.path.dirname(os.path.abspath(__file__))
if os.name == "nt":
    lib = C.WinDLL(os.path.join(here, "libj2534_mongoose64.dll" if C.sizeof(C.c_void_p) == 8 else "libj2534_mongoose.dll"))
else:
    lib = C.CDLL(os.path.join(here, "libj2534_mongoose.so"))


class Msg(C.Structure):
    _fields_ = [("ProtocolID", C.c_uint32), ("RxStatus", C.c_uint32), ("TxFlags", C.c_uint32),
                ("Timestamp", C.c_uint32), ("DataSize", C.c_uint32), ("ExtraDataIndex", C.c_uint32),
                ("Data", C.c_uint8 * 4128)]

    def bytes(self):
        return bytes(self.Data[: self.DataSize])


class SConfig(C.Structure):
    _fields_ = [("Parameter", C.c_uint32), ("Value", C.c_uint32)]


class SConfigList(C.Structure):
    _fields_ = [("NumOfParams", C.c_uint32), ("ConfigPtr", C.POINTER(SConfig))]


ISO14230, K_LINE_ONLY, PASS = 4, 0x1000, 1
GET_CONFIG, SET_CONFIG, READ_VBATT, FAST_INIT = 1, 2, 3, 5
TIDLE, P4_MIN, DATA_RATE = 0x13, 0x0C, 0x01
ERR_BUFFER_EMPTY, ERR_TIMEOUT, ERR_INVALID_CHANNEL_ID, ERR_INVALID_MSG = 0x10, 0x09, 0x02, 0x0A


def last_error():
    b = C.create_string_buffer(80)
    lib.PassThruGetLastError(b)
    return b.value.decode()


def ok(rc, what):
    if rc:
        sys.exit(f"FAIL {what}: rc={rc:#x} {last_error()}")
    print(f"ok   {what}")


def expect(rc, want, what):
    if rc != want:
        sys.exit(f"FAIL {what}: rc={rc:#x} want {want:#x} {last_error()}")
    print(f"ok   {what} -> {rc:#x} ({last_error()})")


def msg(data, proto=ISO14230, flags=0):
    m = Msg(ProtocolID=proto, TxFlags=flags, DataSize=len(data), ExtraDataIndex=len(data))
    m.Data[: len(data)] = list(data)
    return m


def config(ch, ioctl, pairs):
    arr = (SConfig * len(pairs))(*[SConfig(p, v) for p, v in pairs])
    rc = lib.PassThruIoctl(ch, ioctl, C.byref(SConfigList(len(pairs), arr)), None)
    return rc, [c.Value for c in arr]


def read_until(ch, want, timeout=1.0):
    """Read messages until one whose data starts with `want`; returns (msg, others)."""
    buf, n, seen = (Msg * 8)(), C.c_uint32(), []
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        n.value = 8
        rc = lib.PassThruReadMsgs(ch, buf, C.byref(n), 50)
        if rc not in (0, ERR_BUFFER_EMPTY, ERR_TIMEOUT):
            sys.exit(f"FAIL read: rc={rc:#x} {last_error()}")
        for m in buf[: n.value]:
            if m.bytes().startswith(bytes(want)):
                return m, seen
            seen.append((hex(m.RxStatus), m.bytes().hex(" "), m.Timestamp))  # copy: buf is reused
    sys.exit(f"FAIL no reply starting {bytes(want).hex(' ')} (saw {seen})")


dev = C.c_uint32()
ok(lib.PassThruOpen(None, C.byref(dev)), "PassThruOpen")
try:
    fw, dll, api = (C.create_string_buffer(80) for _ in range(3))
    ok(lib.PassThruReadVersion(dev, fw, dll, api), f"ReadVersion fw={fw.value.decode()} dll={dll.value.decode()} api={api.value.decode()}")
    v = C.c_uint32()
    ok(lib.PassThruIoctl(dev, READ_VBATT, None, C.byref(v)), f"READ_VBATT {v.value} mV")
    expect(lib.PassThruOpen(None, C.byref(C.c_uint32())), 0x0E, "second PassThruOpen is ERR_DEVICE_IN_USE")

    ch = C.c_uint32()
    ok(lib.PassThruConnect(dev, ISO14230, K_LINE_ONLY, 10400, C.byref(ch)), f"Connect ISO14230 K-only 10400 (ch {ch.value:#x})")
    expect(lib.PassThruConnect(dev, ISO14230, 0, 10400, C.byref(C.c_uint32())), 0x14, "second ISO14230 is ERR_CHANNEL_IN_USE")
    m0 = msg([0])
    fid = C.c_uint32()
    ok(lib.PassThruStartMsgFilter(ch, PASS, C.byref(m0), C.byref(m0), None, C.byref(fid)), f"pass-all filter id {fid.value}")

    rc, vals = config(ch, GET_CONFIG, [(DATA_RATE, 0), (TIDLE, 0), (P4_MIN, 0)])
    ok(rc, f"GET_CONFIG DATA_RATE/TIDLE/P4_MIN = {vals}")
    ok(config(ch, SET_CONFIG, [(TIDLE, 0), (P4_MIN, 0)])[0], "SET_CONFIG TIDLE=0 P4_MIN=0")
    rc, vals = config(ch, GET_CONFIG, [(TIDLE, 0), (P4_MIN, 0)])
    ok(rc or (vals != [0, 0]), f"read back TIDLE/P4_MIN = {vals}")

    req, resp = msg([0x81, TGT, 0xF1, 0x81]), Msg()
    t0 = time.monotonic()
    ok(lib.PassThruIoctl(ch, FAST_INIT, C.byref(req), C.byref(resp)),
       f"FAST_INIT -> {resp.bytes().hex(' ')} in {1000 * (time.monotonic() - t0):.0f} ms")
    if resp.bytes()[3:4] != b"\xc1":
        sys.exit("FAIL StartCommunication was not answered positively")

    n = C.c_uint32(1)
    ok(lib.PassThruWriteMsgs(ch, C.byref(msg([0x81, TGT, 0xF1, 0x3E])), C.byref(n), 1000), f"WriteMsgs TesterPresent (sent {n.value})")
    r, other = read_until(ch, [0x81, 0xF1, TGT, 0x7E])
    print(f"ok   reply {r.bytes().hex(' ')} ts={r.Timestamp} status={r.RxStatus:#x}; before it: {other}")

    n.value = 1
    expect(lib.PassThruWriteMsgs(ch, C.byref(msg([0x82, TGT, 0xF1, 0x3E])), C.byref(n), 1000), ERR_INVALID_MSG, "bad KWP length rejected")
    n.value = 1
    expect(lib.PassThruWriteMsgs(0x55, C.byref(msg([0x81, TGT, 0xF1, 0x3E])), C.byref(n), 1000), ERR_INVALID_CHANNEL_ID, "bad channel rejected")

    pid = C.c_uint32()
    ok(lib.PassThruStartPeriodicMsg(ch, C.byref(msg([0x81, TGT, 0xF1, 0x3E])), C.byref(pid), 300), f"periodic TesterPresent every 300 ms (id {pid.value})")
    t0 = time.monotonic()
    for i in range(3):
        read_until(ch, [0x81, 0xF1, TGT, 0x7E], 1.0)
    print(f"ok   3 periodic replies in {1000 * (time.monotonic() - t0):.0f} ms")
    ok(lib.PassThruStopPeriodicMsg(ch, pid), "StopPeriodicMsg")

    n.value = 1
    ok(lib.PassThruWriteMsgs(ch, C.byref(msg([0x81, TGT, 0xF1, 0x82])), C.byref(n), 1000), "WriteMsgs StopCommunication")
    read_until(ch, [0x81, 0xF1, TGT, 0xC2])
    print("ok   StopCommunication acknowledged")
    ok(lib.PassThruStopMsgFilter(ch, fid), "StopMsgFilter")
    ok(lib.PassThruDisconnect(ch), "Disconnect")
finally:
    ok(lib.PassThruClose(dev), "PassThruClose")
print("PASS")
