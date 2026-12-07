#!/usr/bin/env python3
"""
ramscan_core.py - SH7058 (SH-2E) static RAM-reference scanner, as a function.

Same analysis as Victor's ramscan.py (2026-11): recursive-descent disassembly plus
per-basic-block register constant tracking. The logic is unchanged; it is only wrapped in
scan() so ramtest_pc.py can call it with per-ROM settings. scan() returns the same dict
ramscan.py writes to ramscan.json, plus a separate 'extra' dict (VBR seen, code range).

Changes from ramscan.py, none of which change the results:
  - settings are arguments instead of globals/env (defaults = ramscan.py values)
  - 'ldc Rm,VBR' with a known value is recorded (extra['vbr_seen']); if that table is in
    ROM and differs from vbr_table, its vectors are also followed (new ROMs only)
"""
import struct
from collections import defaultdict

M32 = 0xFFFFFFFF
PROLOGUES = {0x4F22, 0x2FE6, 0x2FD6, 0x2FC6, 0x2FB6, 0x2FA6, 0x2F96, 0x2F86, 0x7FFC, 0x7FF8, 0x7FF4, 0x7FF0}


def scan(rom, ram_lo=0xFFFF0000, ram_hi=0xFFFFC000, code_hi=0xC0000, code_end=0x96000,
         vbr_table=0xFFC00, use_capstone=True, follow_vbr=True):
    RAM_LO, RAM_HI, CODE_HI, CODE_END = ram_lo, ram_hi, code_hi, code_end

    def u16(a): return struct.unpack_from('>H', rom, a)[0]
    def u32(a): return struct.unpack_from('>I', rom, a)[0]
    def s8(x):  return x - 0x100 if x & 0x80 else x
    def s12(x): return x - 0x1000 if x & 0x800 else x
    def sx16(x): return (x | 0xFFFF0000) if x & 0x8000 else x
    def isram(a): return isinstance(a, int) and RAM_LO <= a < RAM_HI
    def istag(a): return isinstance(a, tuple)

    acc = defaultdict(lambda: defaultdict(set))
    array_bases = defaultdict(set)
    literal_ram = defaultdict(set)
    vbr_seen = defaultdict(set)          # VBR value -> pcs of 'ldc Rm,VBR'

    def rec(addr, kind, pc):
        if isram(addr): acc[addr][kind].add(pc)
        elif istag(addr):
            array_bases[addr[1]].add(pc); acc[addr[1]]['ptr'].add(pc)

    def stv(v, pc):
        if isram(v): acc[v]['ptr'].add(pc)

    def exec_insn(pc, op, R):
        n = (op >> 8) & 0xF; m = (op >> 4) & 0xF
        h = op >> 12; lo = op & 0xF
        def setn(v): R[n] = (v & M32) if isinstance(v, int) else v
        def add(a, b):
            if isinstance(a, int) and isinstance(b, int): return (a + b) & M32
            if isram(a) and b is None: return ('B', a)
            if isram(b) and a is None: return ('B', b)
            if istag(a) and (b is None or isinstance(b, int)): return a
            if istag(b) and (a is None or isinstance(a, int)): return b
            return None

        if h == 0xD:
            la = (pc & ~3) + 4 + (op & 0xFF) * 4
            v = u32(la) if la + 4 <= len(rom) else None
            R[n] = v
            if isram(v): literal_ram[v].add(pc)
            return
        if h == 0x9:
            la = pc + 4 + (op & 0xFF) * 2
            v = sx16(u16(la))
            R[n] = v
            if isram(v): literal_ram[v].add(pc)
            return
        if h == 0xE: R[n] = s8(op & 0xFF) & M32; return
        if h == 0x7: setn(add(R[n], s8(op & 0xFF))); return
        if h == 0x1:
            a = add(R[n], (op & 0xF) * 4); rec(a, 'W4', pc); stv(R[m], pc); return
        if h == 0x5:
            a = add(R[m], (op & 0xF) * 4); rec(a, 'R4', pc); R[n] = None; return
        if h == 0x2:
            sz = {0: 1, 1: 2, 2: 4}.get(lo & 3)
            if lo <= 2: rec(R[n], 'W%d' % sz, pc); stv(R[m], pc); return
            if 4 <= lo <= 6:
                a = add(R[n], -sz); rec(a, 'W%d' % sz, pc); stv(R[m], pc); R[n] = a; return
            if lo in (9, 0xA, 0xB) and isinstance(R[n], int) and isinstance(R[m], int):
                a_, b_ = R[n], R[m]
                R[n] = (a_ & b_) if lo == 9 else (a_ ^ b_) if lo == 0xA else (a_ | b_); return
            if lo in (9, 0xA, 0xB, 0xD): R[n] = None; return
            return
        if h == 0x6:
            if lo <= 2:
                rec(R[m], 'R%d' % (1 << lo), pc); R[n] = None; return
            if 4 <= lo <= 6:
                sz = 1 << (lo - 4); rec(R[m], 'R%d' % sz, pc)
                if m != n: R[m] = add(R[m], sz)
                R[n] = None; return
            if lo == 3: R[n] = R[m]; return
            if lo == 7: R[n] = (~R[m]) & M32 if isinstance(R[m], int) else None; return
            if lo == 0xB: R[n] = (-R[m]) & M32 if isinstance(R[m], int) else None; return
            v = R[m]
            if isinstance(v, int):
                if lo == 0xC: R[n] = v & 0xFF; return
                if lo == 0xD: R[n] = v & 0xFFFF; return
                if lo == 0xE: R[n] = s8(v & 0xFF) & M32; return
                if lo == 0xF: R[n] = sx16(v & 0xFFFF); return
            R[n] = None; return
        if h == 0x3:
            if lo == 0xC: R[n] = add(R[n], R[m]); return
            if lo == 0x8:
                a_, b_ = R[n], R[m]
                R[n] = (a_ - b_) & M32 if isinstance(a_, int) and isinstance(b_, int) else (a_ if istag(a_) or isram(a_) and b_ is None and False else None); return
            if lo in (4, 0xA, 0xB, 0xE, 0xF): R[n] = None; return
            return
        if h == 0x0:
            if lo in (4, 5, 6):
                sz = 1 << (lo - 4); rec(add(R[n], R[0]), 'W%d' % sz, pc); stv(R[m], pc)
                return
            if lo in (0xC, 0xD, 0xE):
                sz = 1 << (lo - 0xC); rec(add(R[m], R[0]), 'R%d' % sz, pc)
                R[n] = None; return
            if lo == 0xF:
                rec(R[n], 'R4', pc); rec(R[m], 'R4', pc)
                R[n] = add(R[n], 4); R[m] = add(R[m], 4); return
            if lo in (2, 0xA, 9): R[n] = None; return
            return
        if h == 0x4:
            sub = op & 0xFF
            if sub == 0x1E: R['gbr'] = R[n]; return
            if lo in (2, 3):
                a = add(R[n], -4); rec(a, 'W4', pc); R[n] = a; return
            if lo in (6, 7):
                rec(R[n], 'R4', pc)
                if (sub & 0xF0) == 0x10 and lo == 7: R['gbr'] = None
                R[n] = add(R[n], 4); return
            if sub == 0x1B: rec(R[n], 'W1', pc); return
            if lo == 0xF:
                rec(R[n], 'R2', pc); rec(R[m], 'R2', pc)
                R[n] = add(R[n], 2); R[m] = add(R[m], 2); return
            if sub in (0x0B, 0x2B): return
            if lo in (0xA, 0xE):
                if sub == 0x2E and isinstance(R[n], int):   # ldc Rm,VBR (record only)
                    vbr_seen[R[n]].add(pc)
                return
            if sub in (0x11, 0x15): return
            v = R[n]
            if isinstance(v, int):
                sh = {0x00: lambda x: x << 1, 0x01: lambda x: x >> 1, 0x08: lambda x: x << 2, 0x09: lambda x: x >> 2,
                      0x18: lambda x: x << 8, 0x19: lambda x: x >> 8, 0x28: lambda x: x << 16, 0x29: lambda x: x >> 16,
                      0x20: lambda x: x << 1, 0x21: lambda x: (x >> 1) | (x & 0x80000000),
                      0x10: lambda x: x - 1}.get(sub)
                if sh: R[n] = sh(v) & M32; return
            R[n] = None; return
        if h == 0x8:
            sub = (op >> 8) & 0xF; rn = (op >> 4) & 0xF; d = op & 0xF
            if sub == 0: rec(add(R[rn], d), 'W1', pc); return
            if sub == 1: rec(add(R[rn], d * 2), 'W2', pc); return
            if sub == 4: rec(add(R[rn], d), 'R1', pc); R[0] = None; return
            if sub == 5: rec(add(R[rn], d * 2), 'R2', pc); R[0] = None; return
            return
        if h == 0xC:
            sub = (op >> 8) & 0xF; d = op & 0xFF; g = R['gbr']
            if sub in (0, 1, 2):
                rec(add(g, d << sub), 'W%d' % (1 << sub), pc); return
            if sub in (4, 5, 6):
                rec(add(g, d << (sub - 4)), 'R%d' % (1 << (sub - 4)), pc); R[0] = None; return
            if sub == 7:
                R[0] = (pc & ~3) + 4 + d * 4; return
            if sub == 9: R[0] = R[0] & d if isinstance(R[0], int) else None; return
            if sub in (0xA, 0xB):
                R[0] = ((R[0] ^ d) if sub == 0xA else (R[0] | d)) if isinstance(R[0], int) else None; return
            if sub in (0xC, 0xD, 0xE, 0xF):
                if g is not None and R[0] is not None: rec((g + R[0]) & M32, 'W1', pc)
                return
            return
        if h == 0xF:
            if lo == 0x8: rec(R[m], 'R4', pc); return
            if lo == 0x9: rec(R[m], 'R4', pc); R[m] = add(R[m], 4); return
            if lo == 0x6: rec(add(R[m], R[0]), 'R4', pc); return
            if lo == 0xA: rec(R[n], 'W4', pc); return
            if lo == 0xB: a = add(R[n], -4); rec(a, 'W4', pc); R[n] = a; return
            if lo == 0x7: rec(add(R[n], R[0]), 'W4', pc); return
            return

    def fresh():
        R = {i: None for i in range(16)}; R['gbr'] = None; return R

    def meet(a, b):
        out = {}
        for k in a:
            out[k] = a[k] if a[k] == b[k] else None
        return out

    visited_code = set()
    func_entries = set()
    block_state = {}
    work = []

    def add_block(addr, R):
        if addr < 0 or addr >= CODE_HI or addr & 1: return
        if addr in block_state:
            newR = meet(block_state[addr], R)
            if newR != block_state[addr]:
                block_state[addr] = newR; work.append(addr)
        else:
            block_state[addr] = dict(R); work.append(addr)

    def add_func(addr):
        if 0 <= addr < CODE_HI and not addr & 1 and addr not in func_entries:
            func_entries.add(addr); add_block(addr, fresh())

    def flag_regs_as_ptr(R, pc):
        for r in (4, 5, 6, 7):
            if isram(R[r]): rec(R[r], 'ptr', pc)
            elif istag(R[r]): array_bases[R[r][1]].add(pc); rec(R[r][1], 'ptr', pc)

    def run_block(start):
        R = dict(block_state[start]); pc = start
        while True:
            if pc >= CODE_HI: return
            op = u16(pc); visited_code.add(pc)
            h = op >> 12
            def delay():
                dop = u16(pc + 2); visited_code.add(pc + 2)
                exec_insn(pc + 2, dop, R)
            if h == 0xA:
                t = pc + 4 + s12(op & 0xFFF) * 2; delay(); add_block(t, R); return
            if h == 0xB:
                t = pc + 4 + s12(op & 0xFFF) * 2; delay(); flag_regs_as_ptr(R, pc); add_func(t)
                for r in range(8): R[r] = None
                pc += 4; continue
            if (op & 0xFF00) in (0x8900, 0x8B00):
                t = pc + 4 + s8(op & 0xFF) * 2; add_block(t, R); pc += 2; continue
            if (op & 0xFF00) in (0x8D00, 0x8F00):
                t = pc + 4 + s8(op & 0xFF) * 2; delay(); add_block(t, R); pc += 4; continue
            if (op & 0xF0FF) == 0x400B:
                tgt = R[(op >> 8) & 0xF]; delay(); flag_regs_as_ptr(R, pc)
                if tgt is not None: add_func(tgt)
                for r in range(8): R[r] = None
                pc += 4; continue
            if (op & 0xF0FF) == 0x402B:
                tgt = R[(op >> 8) & 0xF]; delay()
                if tgt is not None: add_func(tgt)
                return
            if (op & 0xF0FF) == 0x0003:
                delay(); flag_regs_as_ptr(R, pc)
                for r in range(8): R[r] = None
                pc += 4; continue
            if (op & 0xF0FF) == 0x0023:
                delay(); return
            if op in (0x000B, 0x002B):
                delay(); return
            if (op & 0xFF00) == 0xC300:
                return
            if op == 0xFFFF or op == 0x0000 and u16(pc + 2) == 0x0000:
                return
            exec_insn(pc, op, R)
            pc += 2
            if pc in block_state:
                add_block(pc, R); return

    for i in range(256):
        v = u32(i * 4)
        if i in (1, 3): continue
        if 0 < v < CODE_HI: add_func(v)

    for a in range(vbr_table, min(vbr_table + 0x400, len(rom)), 4):
        v = u32(a)
        if 0 < v < CODE_HI: add_func(v)

    _md = None
    if use_capstone:
        try:
            import capstone
            _md = capstone.Cs(capstone.CS_ARCH_SH, capstone.CS_MODE_BIG_ENDIAN | capstone.CS_MODE_SH2A | capstone.CS_MODE_SHFPU)
        except Exception:
            _md = None

    def plausible_code(a):
        for i in range(12):
            op = u16(a + 2 * i)
            if op in (0xFFFF, 0x0000): return False
            if _md is not None and not list(_md.disasm(rom[a + 2*i:a + 2*i + 2], a + 2*i)): return False
            if op in (0x000B, 0x002B): return True
        return True

    def drain():
        while work:
            a = work.pop()
            run_block(a)

    drain()

    # New-ROM help: follow a VBR table found in code if it is not the one given.
    extra_vbr_tables = []
    for v in sorted(vbr_seen):
        if follow_vbr and v != vbr_table and 0 < v and v + 0x400 <= len(rom) and not v & 3:
            extra_vbr_tables.append(v)
            for a in range(v, v + 0x400, 4):
                w = u32(a)
                if 0 < w < CODE_HI: add_func(w)
    if extra_vbr_tables:
        drain()

    def codeptr(a):
        v = u32(a)
        return v if (0x400 <= v < CODE_END and not v & 1) else None
    for rnd in range(3):
        before = len(func_entries)
        for a in range(0, len(rom) - 3, 4):
            if a in visited_code: continue
            v = codeptr(a)
            if v is None: continue
            if u16(v) in PROLOGUES:
                add_func(v); continue
            neigh = 0
            for d in (-16, -8, 8, 16):
                w = codeptr(a + d) if 0 <= a + d < len(rom) - 3 else None
                if w is not None and u16(w) in PROLOGUES: neigh += 1
            if neigh >= 1 and v not in visited_code and plausible_code(v):
                add_func(v)
        drain()
        if len(func_entries) == before: break

    for rnd in range(5):
        before = len(func_entries)
        for a in range(0x400, CODE_END, 2):
            if a in visited_code: continue
            if u16(a) in PROLOGUES and (u16(a - 4) == 0x000B or u16(a - 2) == 0x0009) and plausible_code(a):
                add_func(a)
        drain()
        if len(func_entries) == before: break

    raw_ptrs = defaultdict(set)
    for a in range(0, len(rom) - 3, 4):
        if a in visited_code or (a + 2) in visited_code: continue
        v = u32(a)
        if RAM_LO <= v < RAM_HI:
            raw_ptrs[v].add(a)

    def ser(d): return {hex(k): sorted(hex(x) for x in v) for k, v in d.items()}
    out = {
        'functions': len(func_entries),
        'code_bytes': len(visited_code) * 2,
        'accesses': {hex(a): {k: sorted(hex(p) for p in v) for k, v in kinds.items()} for a, kinds in sorted(acc.items())},
        'array_bases': ser(array_bases),
        'literal_ram': ser(literal_ram),
        'raw_rom_ptrs': ser(raw_ptrs),
        'initial_sp': hex(u32(4)),
        'func_list': sorted(hex(f) for f in func_entries),
        'visited': sorted(visited_code),
    }
    extra = {
        'vbr_table': hex(vbr_table),
        'vbr_seen': {hex(k): sorted(hex(p) for p in v) for k, v in sorted(vbr_seen.items())},
        'extra_vbr_tables': [hex(v) for v in extra_vbr_tables],
        'code_max': hex(max(visited_code)) if visited_code else None,
        'code_end_guess': hex(CODE_END),
        'capstone': _md is not None,
    }
    return out, extra
