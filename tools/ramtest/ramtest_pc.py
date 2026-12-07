#!/usr/bin/env python3
"""
ramtest_pc.py - PC side of the RAM test kit (design: ram-test-kit-design-2026-12-06.md)

  analyze ROM.bin --out DIR [--rom-id X] [--ecu-id Y] [--used RANGE ...]
      Static scan of the ROM (ramscan_core = Victor's ramscan.py), then writes to DIR:
        ramscan.json     same format as ramscan.py
        ram_usage.csv    used-address map (like E2UE102I_ram_usage.csv)
        analysis.json    used ranges + scan facts (build reads it)
        gaps.txt         every free gap, why it is ranked the way it is
        profile.json     DRAFT setup: review it, edit it, set "reviewed": true

  build DIR/profile.json [--out FOLDER]
      Checks the profile, then writes RAMTEST_<romid>_<date>.zip for the owner's R36S:
        ramtest/setup.json, ramtest/README-owner.txt, ramtest/manifest.txt
      Nothing from the ROM itself goes in the zip (only its sha256).

Addresses can be written FFFF50B0, 0xFFFF50B0 or FF50B0 (SSM style). Ranges: START-END,
end inclusive. Only reads the ROM file; never talks to an ECU.
"""
import argparse, csv, datetime, hashlib, json, os, re, sys, zipfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ramscan_core

VERSION = "1.1"
CPUS = {  # rom size -> cpu, RAM start, RAM end (inclusive)
    0x100000: ("SH7058", 0xFFFF0000, 0xFFFFBFFF),
}
MIN_CANDIDATE = 64        # bytes; smaller gaps are listed but not offered
ARRAY_NEAR = 32           # an array base this close below a gap may run into it
BOOT_SP_NEAR = 0x40       # a gap ending this close below the reset SP is the boot stack
AUTO_FILL_MIN = 128       # smallest zone switched on for filling by default
FILL_BUDGET = 12288       # bytes switched on by default (each check pass reads them all over K-line)


# ---------------------------------------------------------------- helpers
def h32(a):
    return "0x%08X" % a


def parse_addr(t):
    v = int(str(t).strip().lower().replace("0x", ""), 16)
    if v <= 0xFFFFFF:          # SSM 24-bit style FF50B0
        v |= 0xFF000000
    return v


def parse_range(t):
    if "-" not in t:
        a = parse_addr(t)
        return a, a
    a, b = (parse_addr(x) for x in t.split("-", 1))
    return (a, b) if a <= b else (b, a)


def runs(flags, lo):
    """(start, end_inclusive) of each run of True in a list indexed from lo."""
    out, i, n = [], 0, len(flags)
    while i < n:
        if flags[i]:
            s = i
            while i < n and flags[i]:
                i += 1
            out.append((lo + s, lo + i - 1))
        else:
            i += 1
    return out


def sha256_file(p):
    h = hashlib.sha256()
    with open(p, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def die(msg):
    sys.exit("ERROR: " + msg)


# ---------------------------------------------------------------- analyze
def default_plan():
    return [
        {"step": "check_ecu",
         "prompt": "Plug in the cable, key ON, engine OFF. The R36S checks this is the right ECU."},
        {"step": "probe",
         "prompt": "Finding which RAM the ECU lets us read. Key ON, engine OFF."},
        {"step": "sweep", "label": "keyon", "passes": 3,
         "prompt": "Reading RAM with the key ON and the engine OFF. Leave everything as it is."},
        {"step": "key_cycle",
         "prompt": "Key OFF, wait 10 seconds. Then start the engine and let it idle."},
        {"step": "sweep", "label": "idle", "passes": 5,
         "prompt": "Engine idling. During this step: A/C on and off, fan on and off, rev a few times."},
        {"step": "sweep", "label": "drive", "secs": 900, "optional": True,
         "prompt": "Optional, only reads: start it, then drive normally. Don't touch the R36S while driving."},
        {"step": "key_cycle", "cold": True,
         "prompt": "Key OFF. Do the next step with a COLD engine (best: next morning)."},
        {"step": "fill_check", "pattern": "A5", "max_secs": 2700,
         "phases": ["keyon", "start", "idle", "drive"],
         "prompt": "Key ON, engine OFF and COLD. The R36S writes a test pattern into free RAM, then "
                   "keeps checking it. Press Y (Enter) when you start the engine, and again when you start driving. "
                   "Keep the key ON until the R36S says the test is done."},
        {"step": "finish",
         "prompt": "Key OFF for 10 seconds: that clears the test pattern."},
        {"step": "clear_check",
         "prompt": "Key ON (engine off). The R36S checks the test pattern is gone. If any is left, it puts "
                   "back what was there before and says so. Then the results zip is saved."},
    ]


def guess_rom_id(rom, path):
    for tok in re.findall(r"[A-Z0-9]{8}", os.path.basename(path).upper()):
        if tok.encode() in rom:
            return tok
    return ""


def cmd_analyze(a):
    rom = open(a.rom, "rb").read()
    size = len(rom)
    if a.ram:
        ram_lo, ram_hi = parse_range(a.ram)
        cpu = a.cpu or "custom"
    elif size in CPUS:
        cpu, ram_lo, ram_hi = CPUS[size]
    else:
        die("ROM is %d bytes. Only 1 MB (SH7058) has a built-in RAM range; give --ram START-END "
            "and --cpu for this ROM (check the CPU's hardware manual)." % size)
    if a.cpu and not a.ram and a.cpu != cpu:
        die("--cpu %s but a %d KB ROM is %s here; give --ram too." % (a.cpu, size // 1024, cpu))

    print("Scanning %s (%d KB, %s, RAM %s-%s)..." % (os.path.basename(a.rom), size // 1024, cpu, h32(ram_lo), h32(ram_hi)))
    res, extra = ramscan_core.scan(rom, ram_lo=ram_lo, ram_hi=ram_hi + 1,
                                   code_hi=min(a.code_hi, size), code_end=min(a.code_end, size),
                                   vbr_table=a.vbr)
    os.makedirs(a.out, exist_ok=True)
    with open(os.path.join(a.out, "ramscan.json"), "w") as f:
        json.dump(res, f, indent=1)

    acc = {int(k, 16): v for k, v in res["accesses"].items()}
    raw = {int(k, 16): [int(x, 16) for x in v] for k, v in res["raw_rom_ptrs"].items()}
    arr = {int(k, 16) for k in res["array_bases"]}
    lit = {int(k, 16) for k in res["literal_ram"]}
    initial_sp = int(res["initial_sp"], 16)

    # ---- byte use map, same rules as gaps.py: 0 free, 1 exact access, 2 ptr/base (size unknown)
    n = ram_hi - ram_lo + 1
    used = bytearray(n)
    for ad, kinds in acc.items():
        if not ram_lo <= ad <= ram_hi:
            continue
        for kind in kinds:
            if kind == "ptr":
                if not used[ad - ram_lo]:
                    used[ad - ram_lo] = 2
            else:
                for sz in kind[1:].split("/"):
                    for i in range(int(sz)):
                        if ad + i <= ram_hi:
                            used[ad + i - ram_lo] = 1
    for ad in raw:
        if ram_lo <= ad <= ram_hi and not used[ad - ram_lo]:
            used[ad - ram_lo] = 2
    manual_used = [parse_range(t) for t in (a.used or [])]
    for s, e in manual_used:
        for ad in range(max(s, ram_lo), min(e, ram_hi) + 1):
            used[ad - ram_lo] = 1

    # ROM words that hold a RAM address no code uses, with no other RAM pointer next to them:
    # most likely a constant (e.g. 0xFFFFAAAA), not a buffer pointer. They don't split a gap,
    # but each one is named on the candidate so it gets checked.
    raw_locs = {loc for locs in raw.values() for loc in locs}
    def isolated_word(ad):
        if ad in acc or ad in lit or ad not in raw:
            return False
        return all(not any(loc + d in raw_locs for d in (-8, -4, 4, 8)) for loc in raw[ad])
    soft = {ad for ad in raw if ram_lo <= ad <= ram_hi and used[ad - ram_lo] == 2 and isolated_word(ad)}

    # RAM addresses on 4 KB edges named in ROM data (boot bounds tables): stack / keep-alive /
    # cleared-area limits live in tables like this.
    bounds = sorted((ad, locs[0]) for ad, locs in raw.items()
                    if ram_lo <= ad <= ram_hi and (ad & 0xFFF) in (0x000, 0xFFF))

    # RAM layout tables: runs of >= 4 back-to-back ROM words holding ascending RAM addresses with
    # at least two 4 KB edges, read as (start, end) pairs. E2UE102I, ROM 0x11CD4:
    # 0000-1FFF (stack + OS), 2000-3FFF (keep-alive / learned), 4000-BFBB (cleared at boot).
    by_loc = {}
    for ad, locs in raw.items():
        if ram_lo <= ad <= ram_hi:
            for loc in locs:
                if loc % 4 == 0:
                    by_loc[loc] = ad
    layout = []
    seen_locs = set()
    for loc in sorted(by_loc):
        if loc in seen_locs:
            continue
        run = [loc]
        while run[-1] + 4 in by_loc and by_loc[run[-1] + 4] > by_loc[run[-1]]:
            run.append(run[-1] + 4)
        seen_locs.update(run)
        vals = [by_loc[x] for x in run]
        edges = sum(1 for v in vals if (v & 0xFFF) in (0x000, 0xFFF))
        if len(run) >= 4 and edges >= 2:
            if len(vals) % 2:
                vals = vals[:-1] if (vals[-1] & 0xFFF) not in (0x000, 0xFFF) else vals[1:]
            segs = [(vals[i], vals[i + 1]) for i in range(0, len(vals) - 1, 2)]
            if all(s < e for s, e in segs):
                layout.append((run[0], segs))
    segments = [sg for _, segs in layout for sg in segs]
    main_seg = max(segments, key=lambda sg: sg[1] - sg[0]) if segments else None

    def segment_of(s, e):
        for sg in segments:
            if sg[0] <= s and e <= sg[1]:
                return sg
        return None

    # ---- gaps (strict, like gaps.py) then merged over isolated constant words
    strict = runs([u == 0 for u in used], ram_lo)
    merged = []
    for s, e in strict:
        if merged and all((x in soft) for x in range(merged[-1][1] + 1, s)) and s - merged[-1][1] - 1 <= 4:
            merged[-1] = (merged[-1][0], e, merged[-1][2] + [x for x in range(merged[-1][1] + 1, s)])
        else:
            merged.append((s, e, []))

    first_code = min((ad for ad in acc if ram_lo <= ad <= ram_hi), default=ram_hi + 1)

    def prev_used(s):
        p = s - 1
        while p >= ram_lo and used[p - ram_lo] == 0:
            p -= 1
        return p if p >= ram_lo else None

    zones, gap_lines, warnings = [], [], []
    # Stack guess: everything below the first address code uses (ROM tables may name addresses
    # down there, e.g. task stack tops and boot bounds; those are not variables).
    stack_end = first_code - 1
    if stack_end >= ram_lo:
        zones.append(dict(name="STACK", start=h32(ram_lo), end=h32(stack_end),
                          role="protected", fill=False, confidence="guess", source="auto",
                          note="Bottom of RAM up to the first address code uses: usual place of the "
                               "OSEK runtime stack (grows down). Check the boot code's SP; widen if needed."))
        if stack_end - ram_lo + 1 > 0x3000:
            warnings.append("Stack guess is %d bytes (below the first code-used address %s): check it."
                            % (stack_end - ram_lo + 1, h32(first_code)))
    cand_no = 0
    for s, e, soft_in in merged:
        size_b = e - s + 1
        p = prev_used(s)
        why = []
        if e <= stack_end:
            gap_lines.append((s, e, size_b, "inside the STACK guess"))
            continue
        # alignment: whole 32-bit words
        cs = (s + 3) & ~3
        ce = ((e + 1) & ~3) - 1
        if ce - cs + 1 < MIN_CANDIDATE:
            gap_lines.append((s, e, size_b, "too small for a candidate"))
            continue
        conf = "high"
        if p is not None and (used[p - ram_lo] == 2 or p in arr):
            conf = "low"; why.append("starts right after an array/pointer base %s: may be the tail of a buffer" % h32(p))
        near_arr = [b for b in arr if s - ARRAY_NEAR <= b < s]
        if near_arr and conf == "high":
            conf = "medium"; why.append("array base %s just below: check its size" % h32(max(near_arr)))
        if soft_in:
            if conf == "high":
                conf = "medium"
            for x in soft_in:
                why.append("ROM word at %s holds %s (no code uses it; probably a constant): check" %
                           (", ".join(hex(l) for l in raw[x][:3]), h32(x)))
        for bd, loc in bounds:
            if s - 1 <= bd <= e + 1:
                why.append("ROM table at %s names RAM edge %s: stack, keep-alive or cleared-area limit? check boot code"
                           % (hex(loc), h32(bd)))
                if conf == "high":
                    conf = "medium"
        no_fill = False
        if segments:
            sg = segment_of(cs, ce)
            if sg is None:
                no_fill = True
                why.append("crosses a RAM segment edge from the ROM layout table: check")
            elif sg != main_seg and not sg[0] <= stack_end <= sg[1]:
                no_fill = True; conf = "low"
                why.append("inside RAM segment %s-%s (ROM layout table), not the main one: may be keep-alive / "
                           "learned RAM (kept at key-off, maybe checked at boot). Don't fill unless you know"
                           % (h32(sg[0]), h32(sg[1])))
            elif sg != main_seg:
                why.append("in the stack/OS segment %s-%s, outside the main RAM segment: maybe not cleared at "
                           "boot (initialise it yourself); some ECUs hide it from SSM reads" % (h32(sg[0]), h32(sg[1])))
        if ram_lo <= initial_sp <= ram_hi and 0 <= initial_sp - (e + 1) <= BOOT_SP_NEAR:
            conf = "low"
            why.append("ends just below the reset SP %s: boot-time stack, overwritten at every reset" % h32(initial_sp))
            name = "BOOTSTACK"
            no_fill = True
        else:
            cand_no += 1
            name = "CAND%d" % cand_no
        zones.append(dict(name=name, start=h32(cs), end=h32(ce), role="candidate", fill=False,
                          confidence=conf, source="auto", note="; ".join(why) or "bordered by plain variables",
                          _ok=(conf in ("high", "medium") and not no_fill and ce - cs + 1 >= AUTO_FILL_MIN)))
        gap_lines.append((s, e, size_b, "%s %s (%s)%s" % (name, conf, h32(cs) + "-" + h32(ce),
                                                          ("  " + "; ".join(why)) if why else "")))

    # Default fill selection: biggest high/medium zones first, up to FILL_BUDGET bytes.
    budget = FILL_BUDGET
    for z in sorted((z for z in zones if z.get("_ok")), key=lambda z: -(int(z["end"], 16) - int(z["start"], 16))):
        sz = int(z["end"], 16) - int(z["start"], 16) + 1
        if sz <= budget:
            z["fill"] = True; budget -= sz
        else:
            z["note"] += "; not switched on: over the %d-byte default budget (set fill true if wanted)" % FILL_BUDGET
    for z in zones:
        z.pop("_ok", None)

    for i, sg in enumerate(segments):
        if sg != main_seg and not sg[0] <= stack_end <= sg[1]:
            zones.append(dict(name="SEGMENT%d" % (i + 1), start=h32(sg[0]), end=h32(sg[1]), role="protected",
                              fill=False, confidence="guess", source="auto",
                              note="RAM segment from the ROM layout table that is neither the stack/OS segment nor "
                                   "the main one: usually keep-alive / learned RAM. Remove this zone only if the boot "
                                   "code shows it is cleared at boot."))
    if ram_lo <= initial_sp <= ram_hi:
        zones.append(dict(name="ABOVE_RESET_SP", start=h32(initial_sp), end=h32(ram_hi), role="protected",
                          fill=False, confidence="guess", source="auto",
                          note="From the reset SP (vector 1) to the end of RAM: flags, ROM-ID copy and the like."))
    for i, (s, e) in enumerate(manual_used):
        zones.append(dict(name="USED%d" % (i + 1), start=h32(s), end=h32(e), role="protected", fill=False,
                          confidence="known", source="--used", note="given with --used (mods / logger params)"))
    zones.sort(key=lambda z: (int(z["start"], 16), z["role"] != "protected"))

    # ---- warnings for a new ROM
    code_max = int(extra["code_max"], 16) if extra["code_max"] else 0
    if code_max >= a.code_end - 0x100:
        warnings.append("Code was found up to %s, close to the code-end guess %s: rerun with a larger --code-end."
                        % (hex(code_max), hex(a.code_end)))
    vs = [int(v, 16) for v in extra["vbr_seen"]]
    if vs and a.vbr not in vs:
        fol = extra["extra_vbr_tables"]
        warnings.append("Code sets VBR to %s, not %s. %s" % (
            ", ".join(hex(v) for v in vs), hex(a.vbr),
            ("Also followed the table(s) at %s; rerun with --vbr to make one the main one." % ", ".join(fol))
            if fol else "None of those is a table inside the ROM, so they were ignored."))
    if not vs:
        warnings.append("No 'ldc Rm,VBR' with a known value found; interrupt handlers came from --vbr %s only." % hex(a.vbr))
    if not layout:
        warnings.append("No RAM layout table found in ROM data: keep-alive / learned RAM is not marked. Find it in "
                        "the boot code and add it as a protected zone.")
    if not ram_lo <= initial_sp <= ram_hi:
        warnings.append("Reset SP %s is outside RAM: wrong CPU / RAM range?" % h32(initial_sp))
    if not extra["capstone"]:
        warnings.append("capstone not installed: same as ramscan.py without it; a few borderline functions may differ "
                        "from a run that had it.")

    # ---- write files
    code_used = bytearray(n)               # used by code (or --used), not just named in ROM data
    for ad, kinds in acc.items():
        if ram_lo <= ad <= ram_hi:
            code_used[ad - ram_lo] = 1
            for kind in kinds:
                if kind != "ptr":
                    for i in range(int(kind[1:])):
                        if ad + i <= ram_hi:
                            code_used[ad + i - ram_lo] = 1
    for s_, e_ in manual_used:
        for ad in range(max(s_, ram_lo), min(e_, ram_hi) + 1):
            code_used[ad - ram_lo] = 1
    used_ranges = [[h32(s), h32(e)] for s, e in runs([u != 0 for u in code_used], ram_lo)]
    rom_only = {h32(ad): [hex(l) for l in raw[ad][:4]] for ad in sorted(raw)
                if ram_lo <= ad <= ram_hi and not code_used[ad - ram_lo]}
    analysis = dict(format="ramtest-analysis", tool_version=VERSION, rom_file=os.path.abspath(a.rom),
                    rom_sha256=sha256_file(a.rom), cpu=cpu, ram=[h32(ram_lo), h32(ram_hi)],
                    functions=res["functions"], code_bytes=res["code_bytes"], ram_addresses=len(acc),
                    initial_sp=h32(initial_sp), extra=extra, used_ranges=used_ranges, rom_only=rom_only,
                    manual_used=[[h32(s), h32(e)] for s, e in manual_used], warnings=warnings)
    with open(os.path.join(a.out, "analysis.json"), "w") as f:
        json.dump(analysis, f, indent=1)

    with open(os.path.join(a.out, "ram_usage.csv"), "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(["address", "reads", "writes", "pointer_or_array", "rom_table_refs", "code_refs (first 6)"])
        for ad in sorted(set(acc) | set(raw)):
            kinds = acc.get(ad, {})
            rd = "/".join(k[1:] for k in sorted(kinds) if k.startswith("R"))
            wr = "/".join(k[1:] for k in sorted(kinds) if k.startswith("W"))
            pa = "array" if ad in arr else ("ptr" if "ptr" in kinds else "")
            pcs = sorted({int(p, 16) for v in kinds.values() for p in v})
            w.writerow([h32(ad), rd, wr, pa,
                        " ".join(hex(x) for x in raw.get(ad, [])[:4]), " ".join(hex(x) for x in pcs[:6])])

    rom_id = (a.rom_id or guess_rom_id(rom, a.rom)).upper()
    profile = dict(
        format="ramtest-profile", version=1, tool_version=VERSION, reviewed=False,
        rom=dict(rom_id=rom_id, file=os.path.basename(a.rom), sha256=analysis["rom_sha256"], size=size, cpu=cpu),
        ecu=dict(ecu_ids=[x.upper() for x in (a.ecu_id or [])]),
        ram=dict(start=h32(ram_lo), end=h32(ram_hi)),
        analysis_file="analysis.json",
        zones=zones,
        link=dict(read_block=64, write_block=32, method="a0"),
        plan=default_plan(),
        notes="",
    )
    with open(os.path.join(a.out, "profile.json"), "w") as f:
        json.dump(profile, f, indent=2)

    lines = ["ramtest_pc %s analyze  %s" % (VERSION, datetime.datetime.now().strftime("%Y-%m-%d %H:%M")),
             "ROM %s  %d KB  %s  sha256 %s" % (os.path.basename(a.rom), size // 1024, cpu, analysis["rom_sha256"][:16]),
             "RAM %s-%s  reset SP %s  VBR table %s (seen in code: %s)" %
             (h32(ram_lo), h32(ram_hi), h32(initial_sp), hex(a.vbr), ", ".join(extra["vbr_seen"]) or "none"),
             "Functions %d  code ~%d bytes (up to %s)  RAM addresses used %d  array bases %d" %
             (res["functions"], res["code_bytes"], extra["code_max"], len(acc), len(arr)), ""]
    if warnings:
        lines += ["Warnings"] + ["  - " + w for w in warnings] + [""]
    for loc, segs in layout:
        lines.append("RAM layout table at ROM %s: %s%s" % (hex(loc), "  ".join("%s-%s" % (h32(a), h32(b)) for a, b in segs),
                                                          "  (main: %s-%s)" % (h32(main_seg[0]), h32(main_seg[1])) if main_seg else ""))
    if layout:
        lines.append("")
    if bounds:
        lines += ["RAM edges named in ROM data (boot tables: stack / keep-alive / cleared limits)"]
        lines += ["  %s  at ROM %s" % (h32(bd), hex(loc)) for bd, loc in bounds] + [""]
    lines += ["Free gaps (no code or ROM reference), biggest first"]
    for s, e, sz, txt in sorted(gap_lines, key=lambda g: -g[2]):
        if sz >= 16:
            lines.append("  %s-%s %6d  %s" % (h32(s), h32(e), sz, txt))
    lines += ["", "Zones in profile.json (review them, then set \"reviewed\": true)"]
    for z in zones:
        lines.append("  %-14s %s-%s  %-9s %-6s fill=%-5s %s" % (z["name"], z["start"], z["end"], z["role"],
                                                              z["confidence"], z["fill"], z["note"]))
    lines += ["", "Not found by this scan, add by hand if you know them: keep-alive / learned RAM, ring",
              "buffers, mod variables (--used), RAM the ECU hides from SSM reads (the R36S probe finds those)."]
    with open(os.path.join(a.out, "gaps.txt"), "w") as f:
        f.write("\n".join(lines) + "\n")
    print("\n".join(lines))
    print("\nWrote ramscan.json, ram_usage.csv, analysis.json, gaps.txt, profile.json to %s" % a.out)
    if not rom_id or not profile["ecu"]["ecu_ids"]:
        print("Fill in rom.rom_id and ecu.ecu_ids in profile.json before build.")


# ---------------------------------------------------------------- build
STEPS = {"check_ecu", "probe", "sweep", "key_cycle", "fill_check", "finish", "clear_check"}
ROLES = {"protected", "candidate", "info"}


def check_profile(prof, prof_dir, rom_path=None):
    errs, warns = [], []
    if prof.get("format") != "ramtest-profile":
        errs.append("not a ramtest profile (format)")
    if prof.get("reviewed") is not True:
        errs.append('profile not reviewed: check the zones, then set "reviewed": true')
    rom = prof.get("rom", {})
    if not re.fullmatch(r"[A-Z0-9]{4,16}", str(rom.get("rom_id", ""))):
        errs.append("rom.rom_id missing or odd (letters/digits, e.g. E2UE102I)")
    ids = prof.get("ecu", {}).get("ecu_ids", [])
    if not ids:
        errs.append("ecu.ecu_ids is empty: the R36S must know which ECU it may write to")
    for x in ids:
        if not re.fullmatch(r"[0-9A-F]{10}", str(x)):
            errs.append("ECU ID %r: expected 10 hex digits like 4E12087007" % x)
    try:
        ram_lo, ram_hi = parse_addr(prof["ram"]["start"]), parse_addr(prof["ram"]["end"])
    except Exception:
        return errs + ["ram.start / ram.end missing"], warns

    zones, names = [], set()
    for z in prof.get("zones", []):
        try:
            s, e = parse_addr(z["start"]), parse_addr(z["end"])
        except Exception:
            errs.append("zone %r: bad start/end" % z.get("name")); continue
        nm = z.get("name", "?")
        if nm in names:
            errs.append("zone name %s used twice" % nm)
        names.add(nm)
        if z.get("role") not in ROLES:
            errs.append("zone %s: role must be protected / candidate / info" % nm)
        if s > e or s < ram_lo or e > ram_hi:
            errs.append("zone %s %s-%s is not inside RAM %s-%s" % (nm, h32(s), h32(e), h32(ram_lo), h32(ram_hi)))
        if z.get("fill") and z.get("role") != "candidate":
            errs.append("zone %s: only candidate zones can have fill true" % nm)
        zones.append((s, e, z))
    fills = [(s, e, z) for s, e, z in zones if z.get("fill")]
    if not fills:
        errs.append("no zone has fill true: nothing to test")
    for s, e, z in fills:
        if (e - s + 1) % 4 or s % 4:
            warns.append("zone %s is not whole 32-bit words" % z["name"])
        for ps, pe, pz in zones:
            if pz.get("role") == "protected" and s <= pe and ps <= e:
                errs.append("fill zone %s overlaps protected zone %s" % (z["name"], pz["name"]))
        for os_, oe, oz in fills:
            if oz is not z and s <= oe and os_ <= e and z["name"] < oz["name"]:
                errs.append("fill zones %s and %s overlap" % (z["name"], oz["name"]))

    an_path = os.path.join(prof_dir, prof.get("analysis_file", "analysis.json"))
    if os.path.exists(an_path):
        an = json.load(open(an_path))
        used = [(int(a, 16), int(b, 16)) for a, b in an.get("used_ranges", [])]
        rom_only = {int(k, 16): v for k, v in an.get("rom_only", {}).items()}
        for s, e, z in fills:
            if z.get("force"):
                continue
            hits = [(us, ue) for us, ue in used if us <= e and s <= ue]
            if hits:
                errs.append("fill zone %s contains addresses the code uses: %s" %
                            (z["name"], ", ".join("%s-%s" % (h32(a), h32(b)) for a, b in hits[:4])))
            named = [ad for ad in rom_only if s <= ad <= e]
            if named:
                errs.append("fill zone %s contains %s, named in ROM data at %s (no code uses it). Check what "
                            "that ROM word is; if it is a constant, set \"force\": true on the zone" %
                            (z["name"], ", ".join(h32(ad) for ad in named[:4]),
                             ", ".join(rom_only[named[0]][:3])))
        if an.get("rom_sha256") and rom.get("sha256") and an["rom_sha256"] != rom["sha256"]:
            errs.append("analysis.json is from a different ROM than profile.json")
    else:
        warns.append("analysis.json not found next to the profile: fill zones not checked against used addresses")

    rp = rom_path or os.path.join(prof_dir, rom.get("file", ""))
    if rom.get("file") and os.path.exists(rp):
        if rom.get("sha256") and sha256_file(rp) != rom["sha256"]:
            errs.append("ROM file %s does not match the sha256 in the profile" % rp)
        elif rom.get("rom_id") and rom["rom_id"].encode() not in open(rp, "rb").read():
            warns.append("ROM ID %s not found as text in the ROM file (fine if your ROMs don't store it that way)" % rom["rom_id"])

    plan = prof.get("plan", [])
    steps = [p.get("step") for p in plan]
    for st in steps:
        if st not in STEPS:
            errs.append("plan: unknown step %r" % st)
    if not steps or steps[0] != "check_ecu":
        errs.append("plan must start with check_ecu")
    if "fill_check" in steps:
        after = steps[steps.index("fill_check"):]
        if "finish" not in after or "clear_check" not in after[after.index("finish"):]:
            errs.append("plan: fill_check must be followed by finish, then clear_check (proves key-off cleared "
                        "the pattern, puts the backup back if not)")
    for p in plan:
        if p.get("step") == "fill_check" and not re.fullmatch(r"([0-9A-Fa-f]{2})+", str(p.get("pattern", "A5"))):
            errs.append("plan: fill pattern must be hex bytes, e.g. A5")
        if p.get("step") == "sweep" and not (p.get("passes") or p.get("secs")):
            errs.append("plan: sweep %s needs passes or secs" % p.get("label"))
    lk = prof.get("link", {})
    if not 1 <= int(lk.get("read_block", 64)) <= 128 or not 1 <= int(lk.get("write_block", 32)) <= 128:
        errs.append("link: read_block / write_block must be 1-128")
    return errs, warns


def owner_readme(setup):
    z = [x for x in setup["zones"] if x.get("fill")]
    lines = ["RAM test for ROM %s (setup %s)" % (setup["rom"]["rom_id"], setup["setup_id"]), "",
             "What this is: the R36S reads the ECU's working memory (RAM) and, in the last step,",
             "writes a test pattern into %d small free areas of it. It never touches the ECU's" % len(z),
             "program or tune (flash). Turning the key off for 10 seconds clears everything it wrote.", "",
             "Before you start",
             "  - R36S charged, OBD cable (Tactrix) plugged into the R36S and the car.",
             "  - Data Transfer OFF on the R36S. FastECU closed.",
             "  - Driving steps: start the step, then leave the R36S alone. A passenger is best.", "",
             "Steps (the R36S shows each one; A = go on, B = stop)"]
    for i, p in enumerate(setup["plan"], 1):
        extra = ""
        if p.get("passes"):
            extra = " (about %d passes)" % p["passes"]
        elif p.get("secs"):
            extra = " (about %d minutes)" % (p["secs"] // 60)
        opt = " [optional]" if p.get("optional") else ""
        lines.append("  %d. %s%s%s" % (i, p.get("prompt", p["step"]), extra, opt))
    lines += ["", "When it is done, send back the results zip the R36S saved (RAMRESULT_...zip).",
              "If anything looks wrong with the car during the test: key OFF for 10 seconds."]
    return "\n".join(lines) + "\n"


def cmd_build(a):
    prof_dir = os.path.dirname(os.path.abspath(a.profile))
    prof = json.load(open(a.profile))
    errs, warns = check_profile(prof, prof_dir, a.rom)
    for w in warns:
        print("Warning: " + w)
    if errs:
        print("Not built:")
        for e in errs:
            print("  - " + e)
        sys.exit(1)

    now = datetime.datetime.now()
    rid = prof["rom"]["rom_id"]
    setup_id = "%s-%s" % (rid, now.strftime("%Y%m%d-%H%M"))
    setup = dict(format="ramtest-setup", version=1, setup_id=setup_id, created=now.strftime("%Y-%m-%d %H:%M"),
                 tool_version=VERSION,
                 rom={k: prof["rom"][k] for k in ("rom_id", "file", "sha256", "size", "cpu") if k in prof["rom"]},
                 ecu=dict(ecu_ids=[x.upper() for x in prof["ecu"]["ecu_ids"]]),
                 ram=dict(start=h32(parse_addr(prof["ram"]["start"])), end=h32(parse_addr(prof["ram"]["end"]))),
                 zones=[dict(name=z["name"], start=h32(parse_addr(z["start"])), end=h32(parse_addr(z["end"])),
                             role=z["role"], fill=bool(z.get("fill")), confidence=z.get("confidence", ""),
                             note=z.get("note", "")) for z in prof["zones"]],
                 link=prof.get("link", {}), plan=prof["plan"], notes=prof.get("notes", ""))
    sj = json.dumps(setup, indent=2).encode()
    out = a.out or prof_dir
    os.makedirs(out, exist_ok=True)
    zpath = os.path.join(out, "RAMTEST_%s_%s.zip" % (rid, now.strftime("%Y%m%d-%H%M")))
    tmp = zpath + ".part"
    with zipfile.ZipFile(tmp, "w", zipfile.ZIP_STORED) as zf:   # stored: the R36S tool reads it without zlib
        zf.writestr("ramtest/setup.json", sj)
        zf.writestr("ramtest/README-owner.txt", owner_readme(setup))
        zf.writestr("ramtest/manifest.txt", "setup.json sha256 %s\nsetup_id %s\nmade by ramtest_pc %s\n"
                    % (hashlib.sha256(sj).hexdigest(), setup_id, VERSION))
    with zipfile.ZipFile(tmp) as zf:          # read back before it gets its real name
        if zf.testzip() is not None or zf.read("ramtest/setup.json") != sj:
            die("zip check failed")
    os.replace(tmp, zpath)
    fills = [z for z in setup["zones"] if z["fill"]]
    print("Built %s" % zpath)
    print("  setup %s  ECU %s" % (setup_id, ", ".join(setup["ecu"]["ecu_ids"])))
    for z in fills:
        print("  fill %-10s %s-%s  %d bytes  (%s)" % (z["name"], z["start"], z["end"],
                                                    parse_addr(z["end"]) - parse_addr(z["start"]) + 1, z["confidence"]))


# ---------------------------------------------------------------- main
def main(argv=None):
    p = argparse.ArgumentParser(description="RAM test kit, PC side: analyze a ROM, build the R36S setup zip")
    sub = p.add_subparsers(dest="cmd", required=True)
    q = sub.add_parser("analyze", help="scan a ROM and write a draft profile")
    q.add_argument("rom")
    q.add_argument("--out", required=True, help="folder for the results")
    q.add_argument("--rom-id", help="e.g. E2UE102I (guessed from the file name if it is in the ROM)")
    q.add_argument("--ecu-id", action="append", help="SSM ECU ID, e.g. 4E12087007 (repeatable)")
    q.add_argument("--used", action="append", help="known-used RAM range (mods, logger params), repeatable")
    q.add_argument("--ram", help="RAM range START-END for ROMs that are not 1 MB SH7058")
    q.add_argument("--cpu", help="CPU name to record with --ram")
    q.add_argument("--vbr", type=lambda t: int(t, 16), default=0xFFC00, help="VBR table in ROM (hex, default FFC00)")
    q.add_argument("--code-end", type=lambda t: int(t, 16), default=0x96000, help="end of program code (hex, default 96000)")
    q.add_argument("--code-hi", type=lambda t: int(t, 16), default=0xC0000, help="no code above this (hex, default C0000)")
    q.set_defaults(fn=cmd_analyze)
    q = sub.add_parser("build", help="check a reviewed profile and write the setup zip")
    q.add_argument("profile")
    q.add_argument("--out", help="folder for the zip (default: next to the profile)")
    q.add_argument("--rom", help="ROM file, to check its sha256 (default: profile's rom.file next to it)")
    q.set_defaults(fn=cmd_build)
    a = p.parse_args(argv)
    a.fn(a)


if __name__ == "__main__":
    main()
