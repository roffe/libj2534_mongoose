#!/usr/bin/env python3
"""No-hardware check for libj2534_mongoose.so: a fake Mongoose on a pty.

    make && python3 test_fake.py

Replies the way the real firmware does (re/0N-*.md, captures in re/) and
asserts the wire bytes the driver sends for the CAN / SW-CAN / MS-CAN /
ISO15765 paths the K-line bench cannot exercise.
"""
import ctypes as C
import os
import select
import struct
import sys
import threading
import time
import tty

KEY = 0x51E6
CAN, ISO15765, CAN_PS, SW_CAN_PS = 5, 6, 0x8004, 0x8008
PASS, FLOW = 1, 3
SET_CONFIG, J1962_PINS, LOOPBACK = 2, 0x8001, 3
TX_MSG_TYPE, FIRST_FRAME, TX_DONE, PAD_ERR, B29 = 1, 2, 8, 0x10, 0x100


class Fake:
    def __init__(self):
        self.master, slave = os.openpty()
        tty.setraw(self.master)
        self.path = os.ttyname(slave)
        self.sent = []  # request bodies from the driver
        self.handle = 0x100
        self.stopped = False
        self.thread = threading.Thread(target=self.run, daemon=True)
        self.thread.start()

    def unplug(self):
        self.stopped = True
        self.thread.join()
        os.close(self.master)

    def frame(self, body):
        os.write(self.master, struct.pack("<HH", len(body), len(body) ^ KEY) + body)

    def reply(self, req, status=0, extra=b""):
        b = struct.pack("<HHHH", 0, struct.unpack_from("<H", req)[0], struct.unpack_from("<H", req, 4)[0] | 0x8000,
                        struct.unpack_from("<H", req, 6)[0]) + req[8:12] + struct.pack("<II", status, 1234) + extra
        self.frame(b + (b"\0" if not extra else b""))

    def run(self):
        buf = b""
        while not self.stopped:
            if not select.select([self.master], [], [], 0.05)[0]:
                continue
            buf += os.read(self.master, 4096)
            while len(buf) >= 4:
                n, chk = struct.unpack_from("<HH", buf)
                assert chk == n ^ KEY, "bad check word from driver"
                if len(buf) < n + 4:
                    break
                body, buf = buf[4 : n + 4], buf[n + 4 :]
                self.sent.append(body)
                self.answer(body)

    def answer(self, b):
        cmd, word = struct.unpack_from("<H", b, 4)[0], struct.unpack_from("<H", b, 0)[0]
        if cmd == 0x0100:  # echo
            self.frame(b"\0\0" + b[0:2] + struct.pack("<H", 0x8100) + b[6:12])
        elif cmd == 0x0109:  # board info: record 0 FW 1.1.8.0, BL 1.2.8.0
            rec = bytes([8, 2, 1, 1]) + b"\0" * 8 + struct.pack("<II", 0x01010800, 0x01020800)
            self.reply(b, extra=rec + b"\0" * 140)
        elif cmd == 0x0013:
            self.reply(b, extra=b"\0" * 4 + b"FAKE0001\0")
        elif cmd == 0x000C:
            self.reply(b, extra=b[12:16] + struct.pack("<I", 12000))
        elif cmd == 0x000D:
            self.handle += 1
            self.reply(b, extra=struct.pack("<I", self.handle))
        elif cmd == 0x0008:  # Tx: queued, then TxDone per message
            tid, mn = struct.unpack_from("<HH", b, 6)
            self.reply(b, status=0x100, extra=b"\0" * 4)
            self.frame(struct.pack("<HHHHHH", 0, word, 0x000A, tid, mn, 0) + struct.pack("<II", 0x106, 5000))
        else:
            self.reply(b)

    def push(self, word, data, status=0, ts=777):
        self.frame(struct.pack("<HHHH", 0, word, 0x0009, 0) + b"\0" * 4 + struct.pack("<IIHH", status, ts, len(data), len(data)) + data)

    def last(self, cmd, word=None):
        for b in reversed(self.sent):
            if struct.unpack_from("<H", b, 4)[0] == cmd and (word is None or struct.unpack_from("<H", b)[0] == word):
                return b
        raise AssertionError(f"driver never sent command {cmd:#06x} on {word}")


class Msg(C.Structure):
    _fields_ = [("ProtocolID", C.c_uint32), ("RxStatus", C.c_uint32), ("TxFlags", C.c_uint32),
                ("Timestamp", C.c_uint32), ("DataSize", C.c_uint32), ("ExtraDataIndex", C.c_uint32),
                ("Data", C.c_uint8 * 4128)]


class SConfig(C.Structure):
    _fields_ = [("Parameter", C.c_uint32), ("Value", C.c_uint32)]


class SConfigList(C.Structure):
    _fields_ = [("NumOfParams", C.c_uint32), ("ConfigPtr", C.POINTER(SConfig))]


def msg(proto, data, flags=0):
    m = Msg(ProtocolID=proto, TxFlags=flags, DataSize=len(data), ExtraDataIndex=len(data))
    m.Data[: len(data)] = list(data)
    return m


def u32s(b, off, n):
    return list(struct.unpack_from(f"<{n}I", b, off))


fake = Fake()
os.environ["MONGOOSE_PORT"] = fake.path
lib = C.CDLL(os.path.join(os.path.dirname(os.path.abspath(__file__)), "libj2534_mongoose.so"))


def ok(rc, what):
    if rc:
        b = C.create_string_buffer(80)
        lib.PassThruGetLastError(b)
        sys.exit(f"FAIL {what}: rc={rc:#x} {b.value.decode()}")


def read(ch, want=1, timeout=500):
    buf, n = (Msg * 16)(), C.c_uint32(want)
    lib.PassThruReadMsgs(ch, buf, C.byref(n), timeout)
    return [(m.RxStatus, bytes(m.Data[: m.DataSize]), m.ExtraDataIndex) for m in buf[: n.value]]


def connect(dev, proto, flags, baud, pins=None):
    ch = C.c_uint32()
    rc = lib.PassThruConnect(dev, proto, flags, baud, C.byref(ch))
    if not rc and pins is not None:
        cfg = (SConfig * 1)(SConfig(J1962_PINS, pins))
        rc = lib.PassThruIoctl(ch, SET_CONFIG, C.byref(SConfigList(1, cfg)), None)
    return rc, ch


dev = C.c_uint32()
ok(lib.PassThruOpen(None, C.byref(dev)), "open")
cmds = [struct.unpack_from("<H", b, 4)[0] for b in fake.sent]
assert cmds == [0x0100, 0x0109, 0x000C, 0x0111, 0x0103, 0x0003, 0x0109, 0x0013], [hex(c) for c in cmds]
fw = C.create_string_buffer(80)
ok(lib.PassThruReadVersion(dev, fw, C.create_string_buffer(80), C.create_string_buffer(80)), "version")
assert fw.value == b"1.1.8.0", fw.value

# --- HS-CAN: resource 0x0501, pins 6/14, CAN_ID_BOTH passed through ---
rc, hs = connect(dev, CAN, 0x800, 500000)
ok(rc, "connect CAN")
assert u32s(fake.last(0x0006, 0x0501), 12, 2) == [0x800, 500000]
assert u32s(fake.last(0x0012, 0x0501), 12, 3) == [1, 6, 14]
m = msg(CAN, [0, 0, 0, 0])
fid = C.c_uint32()
ok(lib.PassThruStartMsgFilter(hs, PASS, C.byref(m), C.byref(m), None, C.byref(fid)), "CAN pass filter")
f = fake.last(0x000D, 0x0501)
assert len(f) == 0x1C and f[18:20] == b"\x01\x04" and f[20:28] == b"\0" * 8, f.hex(" ")
cfg = (SConfig * 1)(SConfig(LOOPBACK, 1))
ok(lib.PassThruIoctl(hs, SET_CONFIG, C.byref(SConfigList(1, cfg)), None), "LOOPBACK on")
n = C.c_uint32(1)
ok(lib.PassThruWriteMsgs(hs, C.byref(msg(CAN, [0, 0, 7, 0xE0, 2, 0x10, 3])), C.byref(n), 100), "CAN write")
t = fake.last(0x0008, 0x0501)
assert struct.unpack_from("<HHIIHH", t, 8) == (1, 0, 0, 100, 7, 7) and t[24:] == bytes([0, 0, 7, 0xE0, 2, 0x10, 3]), t.hex(" ")
assert read(hs) == [(TX_MSG_TYPE, bytes([0, 0, 7, 0xE0, 2, 0x10, 3]), 7)], "loopback echo"
fake.push(0x0501, bytes([0, 0, 7, 0xE8, 2, 0x50, 3]), status=0x80000000)
assert read(hs) == [(0x80000000, bytes([0, 0, 7, 0xE8, 2, 0x50, 3]), 7)]
fake.push(0x1CFF, bytes([0, 0, 1, 1]))  # unknown source resource: dropped
assert read(hs, timeout=100) == []

# --- MS-CAN (CAN_PS 3/11 -> 0x1501) and SW-CAN share one controller ---
rc, ms = connect(dev, CAN_PS, 0, 95238, pins=0x030B)
ok(rc, "connect MS-CAN")
assert u32s(fake.last(0x0006, 0x1501), 12, 2) == [0, 95238]
assert u32s(fake.last(0x0012, 0x1501), 12, 3) == [1, 3, 11]
rc, sw = connect(dev, SW_CAN_PS, 0, 33333, pins=0x0100)
assert rc == 0x14, f"SW-CAN alongside MS-CAN should be ERR_CHANNEL_IN_USE, got {rc:#x}"
ok(lib.PassThruDisconnect(sw), "drop unpinned SW-CAN")
ok(lib.PassThruDisconnect(ms), "disconnect MS-CAN")
fake.last(0x0007, 0x1501)
rc, sw = connect(dev, SW_CAN_PS, 0, 33333, pins=0x0100)
ok(rc, "connect SW-CAN")
assert u32s(fake.last(0x0012, 0x1701), 12, 3) == [1, 1, 0]
ok(lib.PassThruIoctl(sw, 0x8000, None, None), "SW_CAN_HS")
assert u32s(fake.last(0x000B, 0x1701), 12, 2) == [0x35, 1]
fake.push(0x1701, bytes([0, 0, 0x06, 0x41, 1]), status=0x10000)
assert read(sw) == [(0x10000, bytes([0, 0, 0x06, 0x41, 1]), 5)], "SW_CAN_HV_RX kept"
ok(lib.PassThruDisconnect(sw), "disconnect SW-CAN")

# --- ISO15765 needs the HS unit: busy while CAN is open ---
rc, _ = connect(dev, ISO15765, 0, 500000)
assert rc == 0x14, f"ISO15765 alongside CAN should be busy, got {rc:#x}"
ok(lib.PassThruDisconnect(hs), "disconnect CAN")
rc, iso = connect(dev, ISO15765, 0, 500000)
ok(rc, "connect ISO15765")
assert u32s(fake.last(0x0012, 0x0601), 12, 3) == [1, 6, 14]
n = C.c_uint32(1)
big = msg(ISO15765, [0, 0, 7, 0xE0] + list(range(20)))
assert lib.PassThruWriteMsgs(iso, C.byref(big), C.byref(n), 100) == 0x17, "multi-frame without FC filter"
mask, pat, fc = msg(ISO15765, [0xFF] * 4), msg(ISO15765, [0, 0, 7, 0xE8]), msg(ISO15765, [0, 0, 7, 0xE0], 0x40)
ok(lib.PassThruStartMsgFilter(iso, FLOW, C.byref(mask), C.byref(pat), C.byref(fc), C.byref(fid)), "FC filter")
f = fake.last(0x000D, 0x0601)
assert len(f) == 0x1F and u32s(f, 12, 2) == [2, 0x40] and f[20] == 0xFF and f[21:26] == bytes([0, 0, 7, 0xE8, 0]) \
    and f[26:31] == bytes([0, 0, 7, 0xE0, 0]), f.hex(" ")
assert lib.PassThruStartMsgFilter(iso, FLOW, C.byref(mask), C.byref(pat), C.byref(fc), C.byref(C.c_uint32())) == 0x18, "ERR_NOT_UNIQUE"
n.value = 1
ok(lib.PassThruWriteMsgs(iso, C.byref(big), C.byref(n), 100), "ISO15765 multi-frame write")
assert fake.last(0x0008, 0x0601)[24:] == bytes(big.Data[:24]), "whole message in one frame"
assert read(iso) == [(TX_MSG_TYPE | TX_DONE, bytes([0, 0, 7, 0xE0]), 0)], "TX_DONE indication"
fake.push(0x0601, bytes([0, 0, 7, 0xE8, 0x03, 0x62, 0xF1, 0x90, 0, 0, 0, 0]))  # SF
assert read(iso) == [(0, bytes([0, 0, 7, 0xE8, 0x62, 0xF1, 0x90]), 7)]
payload = bytes(range(0x40, 0x40 + 20))
fake.push(0x0601, bytes([0, 0, 7, 0xE8, 0x10, 20]) + payload[:6])  # FF
fake.push(0x0601, bytes([0, 0, 7, 0xE8, 0x21]) + payload[6:13])  # CF 1
fake.push(0x0601, bytes([0, 0, 7, 0xE8, 0x22]) + payload[13:20])  # CF 2, DLC 8
got = read(iso, want=2)
assert got == [(FIRST_FRAME, bytes([0, 0, 7, 0xE8]), 0), (0, bytes([0, 0, 7, 0xE8]) + payload, 24)], got
fake.push(0x0601, bytes([0, 0, 7, 0xE8, 0x10, 20]) + payload[:6])
fake.push(0x0601, bytes([0, 0, 7, 0xE8, 0x23]) + payload[6:13])  # wrong SN: reassembly dropped
fake.push(0x0601, bytes([0, 0, 7, 0xE8, 0x02, 0x7E, 0x00]))  # short SF: padding error
got = read(iso, want=2)
assert got == [(FIRST_FRAME, bytes([0, 0, 7, 0xE8]), 0), (PAD_ERR, bytes([0, 0, 7, 0xE8, 0x7E, 0]), 6)], got
ok(lib.PassThruDisconnect(iso), "disconnect ISO15765")
ok(lib.PassThruClose(dev), "close")
assert struct.unpack_from("<H", fake.sent[-1], 4)[0] == 0x0005

# --- a lost device keeps saying why, on every later call ---
fake = Fake()
os.environ["MONGOOSE_PORT"] = fake.path
ok(lib.PassThruOpen(None, C.byref(dev)), "reopen")
rc, kl = connect(dev, 4, 0, 10400)  # ISO14230
ok(rc, "connect ISO14230")
fake.unplug()  # the driver's tty hangs up
time.sleep(0.3)
for _ in range(2):
    buf, n = (Msg * 1)(), C.c_uint32(1)
    rc = lib.PassThruReadMsgs(kl, buf, C.byref(n), 0)
    err = C.create_string_buffer(80)
    lib.PassThruGetLastError(err)
    assert (rc, err.value) == (0x08, b"device lost: poll: hangup"), (rc, err.value)
ok(lib.PassThruClose(dev), "close a lost device")
print("PASS")
