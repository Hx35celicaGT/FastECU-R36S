#!/usr/bin/env python3
"""
dtc_read.py - test read of trouble codes and the freeze frame. READ ONLY: never clears codes.

Part 1, SSM (4800 baud, like logging): the Subaru DTC bits. Which address / bit is which code comes
        from the <dtcode> list in a RomRaider logger definition (logger_STD_EN_v370.xml has 592).
Part 2, generic OBD2 (5-baud wake-up, 10400 baud): mode 03 stored codes, mode 07 pending codes,
        mode 02 freeze frame. Tactrix commands copied from FastECU (dtc_operations.cpp, J2534_linux.cpp).

Use (FastECU closed, key ON, engine off or running):
  python3 dtc_read.py --port /dev/ttyACM0
  python3 dtc_read.py --port /dev/ttyACM0 --logger /path/to/logger_STD_EN_v370.xml
  python3 dtc_read.py --port /dev/ttyACM0 --ssm-only      (skip the OBD2 part)
Saves dtc/dtc_<date>.txt. Needs ram_sniffer.py in the same folder and pyserial.
"""
import argparse, datetime, glob, os, sys, time
import xml.etree.ElementTree as ET

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ram_sniffer import Tactrix, Ecu

OUT = []


def say(t=""):
    print(t)
    OUT.append(t)


# ------------------------------------------------------------------ part 1: SSM DTC bits
def find_logger(given):
    if given:
        return given
    home = os.path.expanduser("~")
    for pat in ("FastECU-Files/TuneManager/**/logger_STD_EN_v3*.xml",
                "FastECU-Files/**/logger_STD_EN_v3*.xml", "**/logger_STD_EN_v3*.xml"):
        hits = sorted(h for h in glob.glob(os.path.join(home, pat), recursive=True)
                      if "recycle" not in h.lower())
        if hits:
            return hits[0]
    return None


def load_dtcodes(path):
    codes = []
    for el in ET.parse(path).getroot().iter("dtcode"):
        try:
            codes.append((el.get("name", "?"), int(el.get("tmpaddr"), 16), int(el.get("memaddr"), 16),
                          int(el.get("bit"))))
        except (TypeError, ValueError):
            pass
    return codes


def ssm_read_bytes(link, addrs, batch=32):
    vals = {}
    for i in range(0, len(addrs), batch):
        part = addrs[i:i + batch]
        req = [0xA8, 0x00]
        for a in part:
            req += [(a >> 16) & 0xFF, (a >> 8) & 0xFF, a & 0xFF]
        r = None
        for _ in range(2):
            r = link.ssm(req)
            if r and r[0] == 0xE8 and len(r) == len(part) + 1:
                break
            r = None
        if r is None:
            return None, "no reply for addresses 0x%06X-0x%06X" % (part[0], part[-1])
        for a, v in zip(part, r[1:]):
            vals[a] = v
        print("  read %d of %d DTC bytes" % (min(i + batch, len(addrs)), len(addrs)))
    return vals, ""


def part_ssm(port, logger, verbose):
    say("== Part 1: SSM trouble codes")
    path = find_logger(logger)
    if not path or not os.path.exists(path):
        say("No logger definition found: give --logger /path/to/logger_STD_EN_v370.xml")
        return
    codes = load_dtcodes(path)
    say("Code list: %s (%d codes)" % (path, len(codes)))
    if not codes:
        say("That file has no <dtcode> list.")
        return
    link = Tactrix(port, verbose=verbose)
    try:
        eid = Ecu(link).ecu_id()
        if not eid:
            say("No reply from the ECU over SSM. Key on? FastECU closed?")
            return
        say("ECU ID %s" % eid)
        addrs = sorted({c[1] for c in codes} | {c[2] for c in codes})
        vals, err = ssm_read_bytes(link, addrs)
        if vals is None:
            say("Read failed: " + err)
            return
        def uniq(xs):
            seen = []
            for x in xs:
                if x not in seen:
                    seen.append(x)
            return seen
        # An address this ECU does not have reads back FF (seen 2026-12-12: 0x1C5-0x2B8 all FF on
        # 4E12047007, codes for diesels / CAN / 6-cyl). A real byte with all 8 codes set is not
        # believable, so FF bytes are left out and listed.
        unsup = sorted(a for a, v in vals.items() if v == 0xFF)
        def hit(addr, bit):
            v = vals.get(addr, 0)
            return v != 0xFF and v >> bit & 1
        cur = uniq(c[0] for c in codes if hit(c[1], c[3]))
        mem = uniq(c[0] for c in codes if hit(c[2], c[3]))
        say("Current codes:   %s" % ("none" if not cur else ""))
        for n in cur:
            say("  " + n)
        say("Memorized codes: %s" % ("none" if not mem else ""))
        for n in mem:
            say("  " + n)
        say("Not on this ECU (read FF, left out): %d of %d addresses, 0x%06X-0x%06X" % (
            len(unsup), len(vals), unsup[0], unsup[-1]) if unsup else "All addresses answered (no FF bytes).")
        nz = ["%06X=%02X" % (a, v) for a, v in sorted(vals.items()) if v and v != 0xFF]
        say("Raw non-zero DTC bytes: %s" % (" ".join(nz) or "none"))
    finally:
        link.close()


# ------------------------------------------------------------------ part 2: generic OBD2
class ObdTactrix(Tactrix):
    """Same Tactrix text protocol, but ISO9141 at 10400 for generic OBD2 (as FastECU's DTC window)."""

    def __init__(self, port, verbose=False, proto=3):
        import serial
        self.proto = proto
        self.s = serial.Serial(port, 115200, timeout=0.02)
        self.verbose = verbose
        self.buf = self.rx = self.raw = b""
        self.errors = []
        self.s.reset_input_buffer()
        self.cmd("ata")
        self.cmd("ato%d 512 10400 3" % proto)          # 3 = ISO9141, 4 = ISO14230; NO_CHECKSUM, 10400
        for par, val in ((3, 0), (7, 35), (10, 0), (12, 0), (22, 0), (20, 25)):   # P1_MAX 35 as FastECU
            self.cmd("ats%d %d %d" % (proto, par, val), wait=0.05)
        self.cmd("atf%d 1 0 4" % proto, bytes(8))
        self.vbatt = None
        self.pump()
        self.rx = b""

    def five_baud(self, addr=0x33, wait=4.0):
        mark = len(self.raw)
        self.rx = b""
        self.s.write(("atw%d %d 0\r\n" % (self.proto, addr)).encode())
        end = time.time() + wait
        while time.time() < end:
            self.pump()
            time.sleep(0.02)
        txt = self.raw[mark:]
        if self.verbose:
            print("> atw%d %d 0   < %r" % (self.proto, addr, txt))
        return txt

    def close(self):
        try:
            self.cmd("atc%d" % self.proto, wait=0.05)
        finally:
            self.s.close()

    def obd(self, payload, wait=0.6):
        """Send 68 6A F1 <payload> <sum>; return the list of replies (each without header / sum)."""
        if self.proto == 4:                             # ISO14230: format byte carries the length
            pkt = bytes([0xC0 | len(payload), 0x33, 0xF1] + list(payload))
        else:
            pkt = bytes([0x68, 0x6A, 0xF1] + list(payload))
        pkt += bytes([sum(pkt) & 0xFF])
        self.pump()
        self.rx = b""
        self.s.write(("att%d %d 0\r\n" % (self.proto, len(pkt))).encode() + pkt)
        if self.verbose:
            print("> OBD  " + pkt.hex(" "))
        end = time.time() + wait
        while time.time() < end:
            self.pump()
            time.sleep(0.01)
        out, b = [], self.rx
        if self.verbose:
            print("< K-line " + (b.hex(" ") or "(none)"))
        if self.proto == 4:
            i = 0
            while i + 3 < len(b):
                if b[i] & 0xC0 == 0x80 and b[i + 1] == 0xF1:
                    n = b[i] & 0x3F
                    fr = b[i:i + 3 + n + 1]
                    if len(fr) == 4 + n and sum(fr[:-1]) & 0xFF == fr[-1]:
                        out.append(fr[3:-1])
                        i += 4 + n
                        continue
                i += 1
            time.sleep(0.06)
            return out
        i = 0
        while i + 4 < len(b) + 1:
            if b[i] == 0x48 and i + 2 < len(b) and b[i + 1] == 0x6B:
                # reply length is not in the frame: take bytes up to the next 48 6B header
                j = b.find(b"\x48\x6B", i + 3)
                fr = b[i:j if j > 0 else len(b)]
                if len(fr) >= 5 and sum(fr[:-1]) & 0xFF == fr[-1]:
                    out.append(fr[3:-1])
                i = j if j > 0 else len(b)
            else:
                i += 1
        time.sleep(0.06)                                # P3_MIN between requests
        return out


class CanTactrix(Tactrix):
    """OBD2 over CAN (ISO15765, 500 kbit/s, 11-bit 7E0 -> 7E8), as FastECU's DTC window iso15765."""

    def __init__(self, port, verbose=False):
        import serial
        self.proto = 6
        self.s = serial.Serial(port, 115200, timeout=0.02)
        self.verbose = verbose
        self.buf = self.rx = self.raw = b""
        self.frames = []
        self.errors = []
        self.s.reset_input_buffer()
        self.cmd("ata")
        self.cmd("ato6 0 500000 6")
        # flow-control filter: mask FFFFFFFF, pattern 7E8 (ECU reply), flow control sent as 7E0
        self.cmd("atf6 3 64 4", bytes.fromhex("FFFFFFFF000007E8000007E0"))   # 64 = ISO15765_FRAME_PAD, as FastECU
        self.vbatt = None
        self.pump()
        self.frames = []

    def pump(self):
        n = self.s.in_waiting
        data = self.s.read(n or 1)
        if data:
            self.buf += data
            self.raw = (self.raw + data)[-4000:]
        b = self.buf
        while len(b) >= 3:
            if b.startswith(b"ar6"):
                if len(b) < 5:
                    break
                ln = b[3]
                if len(b) < 4 + ln:
                    break
                fr = b[4:4 + ln]
                if self.verbose:
                    print("< ar6 frame " + fr.hex(" "))
                # frame = type byte (10 = our send done, 40 = received, padded) + 4-byte time + ID + data
                if ln > 5 and fr[0] != 0x10:
                    self.frames.append(fr[5:])
                b = b[4 + ln:]
            elif b.startswith(b"ar") or b.startswith(b"are"):
                k = b.find(b"\n")
                if k < 0:
                    if len(b) > 200:
                        b = b[2:]
                        continue
                    break
                if b.startswith(b"are"):
                    self.errors.append(b[:k].decode(errors="replace").strip())
                b = b[k + 1:]
            else:
                k = b.find(b"ar", 1)
                b = b[k:] if k > 0 else b[-1:]
        self.buf = b

    def five_baud(self, addr=0x33, wait=0):
        return b"(CAN: no wake-up needed)"

    def obd(self, payload, wait=1.0):
        msg = bytes.fromhex("000007E0") + bytes(payload)
        self.pump()
        self.frames = []
        self.s.write(("att6 %d 64\r\n" % len(msg)).encode() + msg)   # padded to 8 bytes like FastECU
        if self.verbose:
            print("> CAN  " + msg.hex(" "))
        end = time.time() + wait
        while time.time() < end:
            self.pump()
            time.sleep(0.01)
        out = []
        for fr in self.frames:
            if fr[:4] == b"\x00\x00\x07\xe8" and len(fr) > 4:
                out.append(bytes(fr[4:]))
        if self.verbose and not out:
            print("< no 7E8 reply; Tactrix errors: %s" % self.errors)
        return out

    def close(self):
        try:
            self.cmd("atc6", wait=0.05)
        finally:
            self.s.close()


def dtc_name(hi, lo):
    return "PCBU"[hi >> 6] + "%d%X%02X" % ((hi >> 4) & 3, hi & 0xF, lo)


def dtcs_from(replies, mode_reply, can=False):
    codes = []
    for r in replies:
        if r and r[0] == mode_reply:
            d = r[2:] if can else r[1:]          # on CAN the byte after 43 / 47 is the number of codes
            for k in range(0, len(d) - 1, 2):
                if d[k] or d[k + 1]:
                    codes.append(dtc_name(d[k], d[k + 1]))
    return codes


PIDS = [  # pid, name, length, formula on bytes a, b
    (0x03, "Fuel system status", 2, lambda a, b: "%02X %02X (02 = closed loop)" % (a, b)),
    (0x04, "Calculated load", 1, lambda a, b: "%.1f %%" % (a * 100 / 255)),
    (0x05, "Coolant temp", 1, lambda a, b: "%d C" % (a - 40)),
    (0x06, "Short term fuel trim B1", 1, lambda a, b: "%+.1f %%" % ((a - 128) * 100 / 128)),
    (0x07, "Long term fuel trim B1", 1, lambda a, b: "%+.1f %%" % ((a - 128) * 100 / 128)),
    (0x0B, "Intake manifold pressure", 1, lambda a, b: "%d kPa" % a),
    (0x0C, "Engine RPM", 2, lambda a, b: "%d rpm" % ((a * 256 + b) / 4)),
    (0x0D, "Vehicle speed", 1, lambda a, b: "%d km/h" % a),
    (0x0E, "Timing advance", 1, lambda a, b: "%.1f deg" % (a / 2 - 64)),
    (0x0F, "Intake air temp", 1, lambda a, b: "%d C" % (a - 40)),
    (0x10, "MAF", 2, lambda a, b: "%.2f g/s" % ((a * 256 + b) / 100)),
    (0x11, "Throttle position", 1, lambda a, b: "%.1f %%" % (a * 100 / 255)),
]


J2534_ERR = {1: "not supported", 2: "bad channel", 3: "bad protocol", 5: "bad ioctl value",
             6: "bad flags", 7: "FAILED (no answer to the wake-up)", 8: "device not connected",
             9: "timeout", 0x0A: "bad message", 0x10: "buffer empty"}


def part_obd(port, verbose, proto):
    say("")
    if proto == 6:
        say("== Part 2: generic OBD2 over CAN (ISO15765, 500 kbit/s)")
        link = CanTactrix(port, verbose=verbose)
    else:
        say("== Part 2: generic OBD2, %s 5-baud wake-up (about 3 s)" % ("ISO14230" if proto == 4 else "ISO9141"))
        link = ObdTactrix(port, verbose=verbose, proto=proto)
    try:
        if proto != 6:
            time.sleep(3.0)                             # K-line idle after the SSM session (W0 / P3)
        txt = link.five_baud()
        say("Wake-up reply from the Tactrix: %r" % txt[-120:])
        if b"are" in txt:
            try:
                code = int(txt.split(b"are", 1)[1].split()[0])
                say("  Tactrix error %d: %s" % (code, J2534_ERR.get(code, "?")))
            except (ValueError, IndexError):
                pass
        sup = link.obd([0x01, 0x00])
        if not sup:
            say("No OBD2 reply after the wake-up. Run again with --verbose and send me the output.")
            return
        say("OBD2 answered: mode 01 PID 00 = %s" % sup[0].hex(" "))
        stored = link.obd([0x03])
        say("Stored codes (mode 03):  %s" % (" ".join(dtcs_from(stored, 0x43, proto == 6)) or "none"))
        say("   raw: %s" % " | ".join(r.hex(" ") for r in stored))
        pend = link.obd([0x07])
        say("Pending codes (mode 07): %s" % (" ".join(dtcs_from(pend, 0x47, proto == 6)) or "none"))
        say("   raw: %s" % " | ".join(r.hex(" ") for r in pend))

        say("Freeze frame (mode 02, frame 0):")
        r = link.obd([0x02, 0x02, 0x00])
        cause = None
        for x in r:
            if len(x) >= 5 and x[0] == 0x42 and x[1] == 0x02:
                cause = (x[3], x[4])
        if not cause or cause == (0, 0):
            say("  no freeze frame stored (no code has set one)")
            if not r:
                say("  (no reply to mode 02 PID 02)")
            return
        say("  stored for %s" % dtc_name(*cause))
        for pid, name, ln, f in PIDS:
            rr = [x for x in link.obd([0x02, pid, 0x00]) if len(x) >= 3 + ln and x[0] == 0x42 and x[1] == pid]
            if not rr:
                say("  %-26s (not supported)" % name)
                continue
            d = rr[0][3:]
            say("  %-26s %s" % (name, f(d[0], d[1] if len(d) > 1 else 0)))
    finally:
        link.close()


def main():
    p = argparse.ArgumentParser(description="Read trouble codes and freeze frame (read only)")
    p.add_argument("--port", default="/dev/ttyACM0")
    p.add_argument("--logger", help="RomRaider logger definition with a <dtcode> list")
    p.add_argument("--ssm-only", action="store_true")
    p.add_argument("--obd-only", action="store_true")
    p.add_argument("--proto", choices=("9141", "14230", "can"), default="9141",
                   help="OBD2 protocol: 9141 / 14230 (K-line 5-baud wake-up) or can (default 9141)")
    p.add_argument("--out", default="dtc")
    p.add_argument("--verbose", action="store_true")
    a = p.parse_args()
    say("dtc_read  %s" % datetime.datetime.now().strftime("%Y-%m-%d %H:%M:%S"))
    if not a.obd_only:
        part_ssm(a.port, a.logger, a.verbose)
    if not a.ssm_only:
        part_obd(a.port, a.verbose, {"9141": 3, "14230": 4, "can": 6}[a.proto])
    os.makedirs(a.out, exist_ok=True)
    fn = os.path.join(a.out, "dtc_%s.txt" % datetime.datetime.now().strftime("%Y-%m-%d_%Hh%Mm%Ss"))
    with open(fn, "w") as f:
        f.write("\n".join(OUT) + "\n")
    print("\nSaved " + fn)


if __name__ == "__main__":
    main()
