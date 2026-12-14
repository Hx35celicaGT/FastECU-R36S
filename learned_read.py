#!/usr/bin/env python3
"""
learned_read.py - read the learned values from the Forester ECU (E2UE101I, ECU ID 4E12047007).
READ ONLY: it never writes to the ECU.

What it reads (addresses found in the ROM code, same in every E2UE101I version in roms/):
  Fine learning knock table  0xFFFF2D8C, 64 cells x 8 bytes (float + 2 check words)
                             8 RPM rows x 8 load columns, cell = row*8 + col
  A/F Learning #1 A-D        0xFFFF2CF0 / 2CF8 / 2D00 / 2D08 (float, x100 = %), 4 cells only:
                             the ECU's whole learned fuel correction, one per MAF airflow range
  IAM                        0xFFFF2D78 (float) and the SSM value at 0x0000F9 (x/16)
  Current cell               0xFFFF8016 (row 0xFFFF8014, column 0xFFFF8015)

Note: the car's logger file calls 0xFF2D8C "Fine Learning Table Offset". It is not an offset:
it is cell 0 of the fine learning table (RPM < 1800, load < 0.85 g/rev).

Use (FastECU closed, key ON; engine running is best for --watch):
  python3 learned_read.py --port /dev/ttyACM0
  python3 learned_read.py --port /dev/ttyACM0 --watch 120
Saves learned/learned_<date>.txt, .csv and the raw bytes (.bin).
Needs ram_sniffer.py in the same folder (its Tactrix code is used) and pyserial.
"""
import argparse, datetime, os, struct, sys, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from ram_sniffer import Tactrix, Ecu

KNOWN_IDS = ("4E12047007", "4E12087007")
BLOCK_START = 0xFFFF2CF0          # A/F learning A .. end of the knock table
TABLE = 0xFFFF2D8C
CELLS, STRIDE = 64, 8
BLOCK_LEN = TABLE + CELLS * STRIDE - BLOCK_START
AF = (("A", 0xFFFF2CF0), ("B", 0xFFFF2CF8), ("C", 0xFFFF2D00), ("D", 0xFFFF2D08))
# Airflow ranges from the ROM (A/F Learning #1 Airflow Ranges, 0xC6C98) and the MAF voltage they
# are at with the MAF Sensor Scaling in V21 (0xCFD94/0xCFE54). The tuner fixes MAF scaling there.
AF_RANGE = {"A": "below 4.5 g/s   (MAF below 1.40 V)",
            "B": "4.5-10 g/s      (MAF 1.40-1.82 V)",
            "C": "10-22 g/s       (MAF 1.82-2.33 V)",
            "D": "above 22 g/s    (MAF above 2.33 V)"}
IAM_RAM = 0xFFFF2D78
# From the ROM (0xCBA50 / 0xCBA34): row/column edges, same in all your E2UE101I versions
RPM_EDGES = (1800, 2400, 3200, 4000, 4800, 5600, 6400)
LOAD_EDGES = (0.85, 1.00, 1.20, 1.50, 1.80, 2.20, 2.60)


def ranges(edges, fmt):
    out = ["<" + fmt % edges[0]]
    out += [(fmt + "-" + fmt) % (edges[i], edges[i + 1]) for i in range(len(edges) - 1)]
    return out + [">" + fmt % edges[-1]]


ROW_NAMES = ranges(RPM_EDGES, "%d")
COL_NAMES = ranges(LOAD_EDGES, "%.2f")


def cell(buf, addr):
    """(value, check_ok) of one stored learned value: float, then ~(hi+lo) in both check words."""
    o = addr - BLOCK_START
    raw = buf[o:o + 8]
    val = struct.unpack(">f", raw[:4])[0]
    hi, lo, c1, c2 = struct.unpack(">HHHH", raw)
    want = (~(hi + lo)) & 0xFFFF
    return val, (c1 == want and c2 == want)


def ssm_bytes(link, addrs):
    """Read single bytes with the A8 list read (what loggers use). Returns list or None."""
    req = [0xA8, 0x00]
    for a in addrs:
        req += [(a >> 16) & 0xFF, (a >> 8) & 0xFF, a & 0xFF]
    r = link.ssm(req)
    if r and r[0] == 0xE8 and len(r) == len(addrs) + 1:
        return list(r[1:])
    return None


def ram_float(ecu, addr):
    d, ok = ecu.read(addr, 4, 4)
    return struct.unpack(">f", bytes(d))[0] if all(ok) else None


def snapshot(ecu, link):
    buf, ok = ecu.read(BLOCK_START, BLOCK_LEN, 64)
    if not all(ok):
        sys.exit("Could not read the learned RAM (%d of %d bytes read). Key on? Run again with --verbose."
                 % (sum(ok), BLOCK_LEN))
    s = ssm_bytes(link, [0x0000F9, 0x000199])
    return bytes(buf), s


def report_lines(buf, ssm, eid):
    now = datetime.datetime.now().strftime("%Y-%m-%d %H:%M:%S")
    L = ["Learned values  %s  ECU ID %s" % (now, eid), ""]
    iam = cell(buf, IAM_RAM)[0]          # may have no check words: not checked
    L.append("IAM (RAM 0xFFFF2D78)   %.4f" % iam)
    if ssm:
        L.append("IAM (SSM 0x0000F9)     %.4f   (x/16; 16 = 1.0)" % (ssm[0] / 16.0))
    L.append("")
    L.append("A/F Learning #1 (stored long-term fuel trim per airflow range; used in open loop too)")
    for name, a in AF:
        v, okc = cell(buf, a)
        L.append("  %s  %+7.2f %%   %s%s" % (name, v * 100, AF_RANGE[name],
                                             "" if okc else "   (check words do not match)"))
    L.append("")
    L.append("Fine learning knock correction (degrees; negative = timing pulled)")
    L.append("rows = RPM, columns = load g/rev")
    L.append("%-11s" % "RPM \\ load" + "".join("%10s" % c for c in COL_NAMES))
    bad, nonzero = 0, 0
    for r in range(8):
        line = "%-11s" % ROW_NAMES[r]
        for c in range(8):
            v, okc = cell(buf, TABLE + (r * 8 + c) * STRIDE)
            bad += not okc
            nonzero += abs(v) > 0.001
            line += "%9.2f%s" % (v, " " if okc else "!")
        L.append(line)
    L.append("")
    L.append("%d of 64 cells not zero.%s" % (nonzero, "" if not bad else
             "  %d cells marked ! have check words that do not match: the address may be wrong." % bad))
    if ssm:
        L.append("FLKC now (SSM 0x000199): %.2f deg (the cell the ECU is using right now)" % (ssm[1] * 0.25 - 32))
    return L


def save(outdir, buf, lines):
    os.makedirs(outdir, exist_ok=True)
    tag = datetime.datetime.now().strftime("%Y-%m-%d_%Hh%Mm%Ss")
    base = os.path.join(outdir, "learned_" + tag)
    with open(base + ".txt", "w") as f:
        f.write("\n".join(lines) + "\n")
    with open(base + ".csv", "w") as f:
        f.write("RPM/load," + ",".join(COL_NAMES) + "\n")
        for r in range(8):
            f.write(ROW_NAMES[r] + "," + ",".join("%.2f" % cell(buf, TABLE + (r * 8 + c) * STRIDE)[0]
                                                  for c in range(8)) + "\n")
    with open(base + ".bin", "wb") as f:
        f.write(buf)
    return base


def watch(ecu, link, buf, secs):
    """Live check: the ECU's current cell in our table must equal the SSM FLKC value."""
    print("\nLive check for %d s: drive or rev so the RPM / load move through a few cells." % secs)
    print("  time   RPM   load  cell(row,col)  table   SSM-FLKC  match")
    end = time.time() + secs
    seen, match, total = set(), 0, 0
    while time.time() < end:
        idx = ssm_bytes(link, [0xFF8014, 0xFF8015, 0xFF8016, 0x000199, 0x00000E, 0x00000F])
        load = ram_float(ecu, 0xFFFF6840)
        if not idx or load is None:
            print("  (no reply)")
            time.sleep(0.5)
            continue
        row, col, i, flkc_raw, r_hi, r_lo = idx
        rpm = ((r_hi << 8) | r_lo) / 4.0
        flkc = flkc_raw * 0.25 - 32
        if i >= CELLS:
            print("  cell index %d is outside the table: stopping, the layout is not what this script expects" % i)
            return
        # re-read this one cell live (it can change while driving)
        d, ok = ecu.read(TABLE + i * STRIDE, 4, 4)
        tv = struct.unpack(">f", bytes(d))[0] if all(ok) else float("nan")
        same = abs(round(tv * 4) / 4 - flkc) < 0.26
        layout_ok = (i == row * 8 + col)
        total += 1
        match += same
        seen.add(i)
        print("  %5.1f %5.0f  %5.2f  %2d (%d,%d)%s  %6.2f   %6.2f    %s" % (
            secs - (end - time.time()), rpm, load, i, row, col, "" if layout_ok else "?", tv, flkc,
            "yes" if same else "NO"))
        time.sleep(0.5)
    print("\n%d of %d readings matched, %d different cells seen." % (match, total, len(seen)))
    if total and match == total and len(seen) >= 3:
        print("Table address confirmed: 0xFFFF2D8C, 8x8, cell = RPM row * 8 + load column.")
    elif total and match == total:
        print("All matched, but only %d cell(s) seen: drive a bit more to be sure." % len(seen))
    else:
        print("Some did not match: send me this output.")


def main():
    p = argparse.ArgumentParser(description="Read learned values (read only) - E2UE101I / 4E12047007")
    p.add_argument("--port", default="/dev/ttyACM0")
    p.add_argument("--watch", type=int, default=0, help="seconds of live check after the snapshot")
    p.add_argument("--out", default="learned")
    p.add_argument("--any-ecu", action="store_true", help="run on another ECU ID (addresses may be wrong)")
    p.add_argument("--verbose", action="store_true")
    a = p.parse_args()

    link = Tactrix(a.port, verbose=a.verbose)
    ecu = Ecu(link, "a0")
    try:
        if link.vbatt is not None:
            print("OBD battery %.2f V" % link.vbatt)
        eid = ecu.ecu_id()
        if not eid:
            sys.exit("No reply from the ECU. Key on? FastECU closed? Right --port?")
        print("ECU ID " + eid)
        if eid not in KNOWN_IDS and not a.any_ecu:
            sys.exit("This script's addresses are for %s. Stopped (nothing was read)." % " / ".join(KNOWN_IDS))
        buf, ssm = snapshot(ecu, link)
        lines = report_lines(buf, ssm, eid)
        print("\n".join(lines))
        base = save(a.out, buf, lines)
        print("\nSaved %s.txt / .csv / .bin" % base)
        if a.watch > 0:
            watch(ecu, link, buf, a.watch)
    finally:
        link.close()


if __name__ == "__main__":
    main()
