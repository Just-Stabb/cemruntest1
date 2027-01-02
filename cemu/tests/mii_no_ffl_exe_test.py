#!/usr/bin/env python3
"""Patch 0280's hooks run against the game's own code (unicorn on the exe's sections; never run natively):

  python3 -I cemu/tests/mii_no_ffl_exe_test.py CROSS_F.rpx [N]

0280 (Mii Fighters on a PC without FFL's resources, Smash4MiiNoFfl.inl) calls FFL's own store-data conversion 0x03783C2C with no manager
(source 4) where the game would ask FFLGetAdditionalInfo 0x0377DC00, which needs FFL's manager [0x1044D348] (0 on a PC without
FFLResHigh.dat). This checks, on N made-up Miis (FFL's own charinfo -> store data 0x037880B8 from random in-range parts; some with bytes
changed, some with the CRC then fixed; never a real Mii):
- C: 0x03783C2C(0, ci, 4, buf, i) gives FFLGetAdditionalInfo's result (with a manager) for every Mii, and its FFLiCharInfo +0xAC / +0xB0
  (clamped to 0x7F) / +0x14 / +4 are FFLAdditionalInfo's height / build / hair type / faceline type; the manager is never read
- S: the game's 0x02E11B30 (the fighter's Mii size) run whole: FFL up (a manager) and FFL down with what hook S does at 0x02E11BA0 write
  the same entry +0x624 / +0x628 / +0x62C / +0x62E and fighter scale +0x7674 - +0x767C; FFL down without the hook: the defaults (the
  desync 0280 fixes); the Fighting Mii Team's kind 0x3E: the defaults in every case
- H: 0x030C0280 (the hat's model) to 0x030C0308: r26 (the c%02d of model/miihat/%s/body/c%02d/) with FFL up and with hook H the same
The imports the code calls (memcpy) are run in Python: the exe's import relocations point each at a stub.
"""
import os
import random
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', '..', 'tools'))
sys.path.insert(0, os.path.join(HERE, '..', '..', 'tools', 'rollback'))
import rpx_patch as R  # noqa: E402
import rpx_reloc_at  # noqa: E402
from unicorn import Uc, UC_ARCH_PPC, UC_MODE_PPC32, UC_MODE_BIG_ENDIAN, UC_HOOK_CODE, UC_HOOK_MEM_READ  # noqa: E402
import unicorn.ppc_const as P  # noqa: E402

RET, STUB_LO, STUB_HI, STACK, DATA = 0x01000000, 0x01010000, 0x04F00000, 0x7F000000, 0x7E000000   # (the stubs: one in reach of every bl)
FFL_MGR = 0x1044D348
CONVERT, GET_INFO, CI_TO_STORE, VERIFY = 0x03783C2C, 0x0377DC00, 0x037880B8, 0x0378DFBC
SIZE_FN, SIZE_HOOK, SIZE_NEXT = 0x02E11B30, 0x02E11BA0, 0x02E11C00
HAT_FN, HAT_HOOK, HAT_NEXT = 0x030C0280, 0x030C02C8, 0x030C0308
TABLE, ENTRIES, PARAMS = 0x102F7350, 0x102F7024, 0x102FF448
fails = 0


def check(what, ok, detail=''):
    global fails
    fails += not ok
    print('%s %s%s' % ('ok  ' if ok else 'FAIL', what, '' if ok else ': ' + detail))


class Machine:
    def __init__(self, path):
        d, _s, _e, secs = R.load(path)
        self.mu = mu = Uc(UC_ARCH_PPC, UC_MODE_PPC32 | UC_MODE_BIG_ENDIAN)
        blocks, ranges = [], []
        for s in secs:
            if s[1] in (1, 8) and s[3] and s[5]:
                data = bytes(R.section_data(d, s)) if s[1] == 1 else b'\0' * s[5]
                blocks.append((s[3], data))
                ranges.append([s[3] & ~0xFFF, (s[3] + len(data) + 0xFFF) & ~0xFFF])
        ranges.sort()
        merged = [ranges[0]]
        for lo, hi in ranges[1:]:
            if lo <= merged[-1][1]:
                merged[-1][1] = max(merged[-1][1], hi)
            else:
                merged.append([lo, hi])
        for lo, hi in merged:
            mu.mem_map(lo, hi - lo)
        for addr, data in blocks:
            mu.mem_write(addr, data)
        for a, n in ((RET, 0x1000), (STUB_LO, 0x10000), (STUB_HI, 0x10000), (STACK, 0x100000), (DATA, 0x100000)):
            mu.mem_map(a, n)
        mu.mem_write(RET, struct.pack('>I', 0x48000000))
        # every branch with an import relocation in the code run here -> a stub (blr) run in Python
        rel = rpx_reloc_at.Relocs(d, secs)
        self.names, self.used = {}, {}
        for w, rl in rel.by_word.items():
            imp = [r for r in rl if r[4]]
            if not imp or not (0x02000000 <= w < 0x04F00000):
                continue
            ins = struct.unpack('>I', bytes(mu.mem_read(w, 4)))[0]
            if ins >> 26 != 18:
                continue
            k = self.names.setdefault(imp[0][6], len(self.names))
            for base in (STUB_LO, STUB_HI):
                tgt = base + 16 * k
                if abs(tgt - w) < (1 << 25):
                    mu.mem_write(w, struct.pack('>I', (18 << 26) | ((tgt - w) & 0x3FFFFFC) | (ins & 1)))
                    break
        self.inv = {v: k for k, v in self.names.items()}
        for k in self.inv:
            for base in (STUB_LO, STUB_HI):
                mu.mem_write(base + 16 * k, struct.pack('>I', 0x4E800020))
        for base in (STUB_LO, STUB_HI):
            mu.hook_add(UC_HOOK_CODE, self._stub, begin=base, end=base + 0xFFFF)
        self.reads = set()
        mu.hook_add(UC_HOOK_MEM_READ, lambda uc, acc, a, n, v, _: self.reads.add(a & ~3), begin=FFL_MGR, end=FFL_MGR + 3)

    def _stub(self, uc, addr, size, _):
        nm = self.inv[(addr - (STUB_LO if addr < STUB_HI else STUB_HI)) // 16]
        self.used[nm] = self.used.get(nm, 0) + 1
        r3, r4, r5 = (uc.reg_read(P.UC_PPC_REG_3 + i) for i in range(3))
        if nm in ('memcpy', 'memmove'):
            uc.mem_write(r3, bytes(uc.mem_read(r4, r5)))
        elif nm == 'memset':
            uc.mem_write(r3, bytes([r4 & 0xFF]) * r5)
        else:
            raise RuntimeError('import %s called' % nm)

    def r32(self, a):
        return struct.unpack('>I', bytes(self.mu.mem_read(a, 4)))[0]

    def w32(self, a, v):
        self.mu.mem_write(a, struct.pack('>I', v & 0xFFFFFFFF))

    def regs(self):
        mu = self.mu
        names = [P.UC_PPC_REG_0 + i for i in range(32)] + [P.UC_PPC_REG_FPR0 + i for i in range(32)] + \
            [P.UC_PPC_REG_LR, P.UC_PPC_REG_CTR, P.UC_PPC_REG_CR, P.UC_PPC_REG_XER]
        return [(n, mu.reg_read(n)) for n in names]

    def put(self, saved):
        for n, v in saved:
            self.mu.reg_write(n, v)

    def start(self, fn, args, sp=STACK + 0xF0000, until=RET):
        mu = self.mu
        for i, v in enumerate(args):
            mu.reg_write(P.UC_PPC_REG_3 + i, v & 0xFFFFFFFF)
        mu.reg_write(P.UC_PPC_REG_1, sp)
        mu.reg_write(P.UC_PPC_REG_LR, RET)
        mu.reg_write(P.UC_PPC_REG_MSR, mu.reg_read(P.UC_PPC_REG_MSR) | 0x2000)   # (FP on)
        self._run(fn, until)

    def _run(self, at, until):
        """to until (a hook site mid-block too: stopped before it runs)"""
        h = None
        if until != RET:
            h = self.mu.hook_add(UC_HOOK_CODE, lambda uc, a, n, _: uc.emu_stop(), begin=until, end=until)
        try:
            self.mu.emu_start(at, RET, count=5000000)
        finally:
            if h is not None:
                self.mu.hook_del(h)
        pc = self.mu.reg_read(P.UC_PPC_REG_PC)
        if pc != until:
            raise RuntimeError('stopped at 0x%08X, not 0x%08X' % (pc, until))

    def call(self, fn, *args, sp=STACK + 0xF0000):
        self.start(fn, args, sp)
        return self.mu.reg_read(P.UC_PPC_REG_3)

    def resume(self, at, until=RET):
        self._run(at, until)


def verify_ranges(m):
    """0x0378DFBC's range checks as the exe has them: (FFLiCharInfo offset, min, max) from lwz r5, o(r30) / li r3 / li r4 / bl 0x0378F178"""
    out, a = [], VERIFY
    while a < VERIFY + 0x1000 and len(out) < 64:
        w = m.r32(a)
        if w >> 26 == 18 and w & 1 and (a + (((w & 0x3FFFFFC) ^ 0x2000000) - 0x2000000)) & 0xFFFFFFFF == 0x0378F178:
            off = mn = mx = None
            for b in range(a - 20, a, 4):
                x = m.r32(b)
                if x >> 16 == 0x80BE:
                    off = x & 0xFFFF
                elif x >> 16 == 0x3860:
                    mn = x & 0xFFFF
                elif x >> 16 == 0x3880:
                    mx = x & 0xFFFF
            if None not in (off, mn, mx):
                out.append((off, mn, mx))
        a += 4
    return out


def sh8(c):
    for _ in range(8):
        c = ((c << 1) ^ 0x1021) & 0xFFFF if c & 0x8000 else (c << 1) & 0xFFFF
    return c


def crc16(b):
    """0x037903FC (from 0): per byte 8 shifts with 0x1021, then the byte xored in"""
    c = 0
    for x in b:
        c = sh8(c) ^ x
    return c


def fix_crc(s):
    """the last two bytes set so the CRC over the 0x60 bytes is 0 (0x0379048C's check)"""
    s = bytearray(s)
    c = crc16(bytes(s[:0x5E]))
    for hi in range(256):
        lo = sh8(sh8(c) ^ hi)
        if lo < 256:
            s[0x5E], s[0x5F] = hi, lo
            assert crc16(bytes(s)) == 0
            return s
    raise RuntimeError('no CRC')


def made_up_mii(m, rng, ranges):
    """FFL's own charinfo -> store data (0x037880B8) from random in-range parts: a made-up Mii, never a real one"""
    c = bytearray(0x120)
    struct.pack_into('>I', c, 0, 3)
    for off, mn, mx in ranges:
        struct.pack_into('>I', c, off, rng.randint(mn, mx))
    struct.pack_into('>I', c, 0xAC, rng.choice((rng.randint(0, 0x80), rng.randint(0, 0xFF))))
    struct.pack_into('>I', c, 0xB0, rng.choice((rng.randint(0, 0x80), rng.randint(0, 0xFF))))
    for i, ch in enumerate('MII'):
        struct.pack_into('>H', c, 0xB4 + 2 * i, ord(ch))
    for i, ch in enumerate('TEST'):
        struct.pack_into('>H', c, 0xCA + 2 * i, ord(ch))
    struct.pack_into('>I', c, 0xE4, rng.randint(1, 12))
    struct.pack_into('>I', c, 0xE8, rng.randint(1, 28))
    struct.pack_into('>I', c, 0x104, 4)
    c[0x108:0x112] = bytes([0x80 | rng.randrange(0x70), 1, 2, 3, 0, 0x11, 0x22, 0x33, 0x44, 0x55])
    m.mu.mem_write(DATA + 0x1000, bytes(c))
    m.call(CI_TO_STORE, DATA, DATA + 0x1000)
    return bytearray(m.mu.mem_read(DATA, 0x60))


def convert(m, arr, idx, sp):
    """what the hook's guest call does: 0x03783C2C(0, ci, 4, arr, idx) on the stack below sp; (result, (height, build, hair, faceline))"""
    frame = (sp - 0x180) & ~0xF
    ci = frame + 0x20
    m.mu.mem_write(ci, b'\xCC' * 0x120)
    m.w32(frame, sp)
    r = m.call(CONVERT, 0, ci, 4, arr, idx, sp=frame)
    if r:
        return r, None
    return 0, (min(m.r32(ci + 0xAC), 0x7F), min(m.r32(ci + 0xB0), 0x7F), m.r32(ci + 0x14) & 0xFF, m.r32(ci + 4) & 0xFF)


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    m = Machine(sys.argv[1])
    n = int(sys.argv[2]) if len(sys.argv) > 2 else 600
    ranges = verify_ranges(m)
    check('0x0378DFBC: its %d range checks read from the exe' % len(ranges), len(ranges) >= 40, str(len(ranges)))
    rng = random.Random(0x0280)
    MGR, BUF, OUT = DATA + 0x10000, DATA + 0x2000, DATA + 0x3000
    m.mu.mem_write(MGR, b'\0' * 0x3000)

    # C: the conversion without a manager == FFLGetAdditionalInfo with one
    miis, same, acc, fields, mgr_reads = [], 0, 0, 0, 0
    for i in range(n):
        s = made_up_mii(m, rng, ranges)
        if i % 2:
            for _ in range(rng.randint(1, 3)):
                s[rng.randrange(0x5E)] = rng.randrange(256)
            if i % 4 == 1:
                s = fix_crc(s)
        if i % 5 == 0:
            s[0] |= 1                     # (the first word's bit 8: FFLiCharInfo +0xF2, 0x0377DD90's branch)
            s = fix_crc(s)
        miis.append(bytes(s))
        m.mu.mem_write(BUF, bytes(s))
        m.reads.clear()
        a = convert(m, BUF, 0, STACK + 0xF0000)
        mgr_reads += len(m.reads)
        m.w32(FFL_MGR, MGR)
        m.mu.mem_write(OUT, b'\0' * 0x60)
        rb = m.call(GET_INFO, OUT, 4, BUF, 0, 0)
        m.w32(FFL_MGR, 0)
        b = (rb, None)
        if rb == 0:
            w = m.r32(OUT + 0x48)
            o = bytes(m.mu.mem_read(OUT, 0x50))
            b = (0, ((w >> 11) & 0x7F, (w >> 4) & 0x7F, o[0x4D], o[0x4C]))
            acc += 1
            fields += a == b
        same += a[0] == b[0] and a == b
    check('C: %d made-up Miis: 0x03783C2C with no manager == FFLGetAdditionalInfo with one (result and the four values)' % n, same == n,
          '%d of %d' % (same, n))
    check('C: %d accepted (some refused: their CRC, a part, height / build past 0x80), the values the same for all' % acc,
          0 < acc < n and fields == acc, '%d / %d' % (fields, acc))
    check('C: the manager [0x1044D348] never read by the conversion', mgr_reads == 0, str(mgr_reads))

    # S: the game's 0x02E11B30 whole
    IMPL, ARR, EOBJ, EBLK, FIGHTER, PRM = DATA + 0x20000, DATA + 0x20100, DATA + 0x40000, DATA + 0x41000, DATA + 0x50000, DATA + 0x60000
    count = 64
    m.w32(TABLE, IMPL - 0x40)
    m.w32(IMPL - 0x40, IMPL)
    m.w32(IMPL + 0x10, ARR)
    m.w32(IMPL + 0x74, count)
    m.w32(ENTRIES, EOBJ)
    slot = 1
    m.w32(EOBJ + 0x24 + 4 * slot, EBLK)
    entry = EBLK + 0x54
    m.w32(PARAMS, PRM)
    for k in range(8):                   # (the common params' Mii scale: made-up numbers, none 1)
        m.mu.mem_write(PRM + 0x980 + 4 * k, struct.pack('>f', 0.6 + 0.1 * k))

    def run_size(kind, mode):
        """mode: 'up' (a manager), 'down' (none, no hook), 'fix' (none, hook S's work at 0x02E11BA0)"""
        m.mu.mem_write(EBLK, b'\0' * 0x1000)
        m.mu.mem_write(FIGHTER, b'\0' * 0x8000)
        m.mu.mem_write(entry + 0x38, struct.pack('>H', idx))
        m.w32(FFL_MGR, MGR if mode == 'up' else 0)
        if mode != 'fix':
            m.start(SIZE_FN, (FIGHTER, kind, slot))
        else:
            m.start(SIZE_FN, (FIGHTER, kind, slot), until=SIZE_HOOK)
            mu = m.mu
            saved = m.regs()
            r24, r26, sp = mu.reg_read(P.UC_PPC_REG_24), mu.reg_read(P.UC_PPC_REG_26), mu.reg_read(P.UC_PPC_REG_1)
            vals = None
            i2 = struct.unpack('>H', bytes(mu.mem_read(r24 + 0x38, 2)))[0]
            if i2 < m.r32(IMPL + 0x74):
                r, v = convert(m, m.r32(IMPL + 0x10), i2, sp)
                if r == 0 and r26 not in (0x3E, 0x3F, 0x40):
                    vals = v
            m.put(saved)
            if vals:
                for reg, v in zip((P.UC_PPC_REG_28, P.UC_PPC_REG_30, P.UC_PPC_REG_29, P.UC_PPC_REG_31), vals):
                    mu.reg_write(reg, v)
            m.resume(SIZE_NEXT)
        m.w32(FFL_MGR, 0)
        e = bytes(m.mu.mem_read(entry + 0x624, 0xC))
        f = bytes(m.mu.mem_read(FIGHTER + 0x7674, 0xC))
        return struct.unpack('>IIhh', e), struct.unpack('>fff', f)

    same = differ = team = 0
    tried = min(n, count)
    for idx in range(tried):
        m.mu.mem_write(ARR + idx * 0x60, miis[idx])
    for idx in range(tried):
        kind = idx % 3
        up, down, fix = run_size(kind, 'up'), run_size(kind, 'down'), run_size(kind, 'fix')
        same += up == fix
        differ += up != down
        if up != fix:
            print('  S: id %d kind %d: FFL up %s, the hook %s' % (idx, kind, up, fix))
    check('S: 0x02E11B30 for %d Mii Fighters: FFL down with hook S == FFL up (entry +0x624 - +0x62E, the scale +0x7674 - +0x767C)' % tried,
          same == tried, '%d of %d' % (same, tried))
    check('S: FFL down without the hook differs from FFL up for %d of them (the desync)' % differ, differ > 0)
    idx = 1
    t = [run_size(0x3E, md) for md in ('up', 'down', 'fix')]
    team = t[0] == t[1] == t[2] and t[0][0][:2] == (0x40, 0x40)
    check("S: the Fighting Mii Team's kind 0x3E: the defaults in every case", team, str(t))

    # H: 0x030C0280 up to 0x030C0308 (r26 the hat model's c%02d)
    REQ = DATA + 0x70000
    sameh = hairs = 0
    for idx in range(tried):
        m.w32(REQ, idx)
        m.w32(REQ + 8, 5)
        res = []
        for mode in ('up', 'fix'):
            m.w32(FFL_MGR, MGR if mode == 'up' else 0)
            if mode == 'up':
                m.start(HAT_FN, (DATA + 0x80000, 0, 0, REQ), until=HAT_NEXT)
            else:
                m.start(HAT_FN, (DATA + 0x80000, 0, 0, REQ), until=HAT_HOOK)
                mu = m.mu
                saved = m.regs()
                sp = mu.reg_read(P.UC_PPC_REG_1)
                r, v = convert(m, ARR, idx, sp) if idx < m.r32(IMPL + 0x74) else (1, None)
                m.put(saved)
                if r == 0:
                    mu.reg_write(P.UC_PPC_REG_26, v[2])
            m.w32(FFL_MGR, 0)
            res.append(m.mu.reg_read(P.UC_PPC_REG_26))
        sameh += res[0] == res[1]
        hairs += res[0] != 0
    check('H: 0x030C0280 for %d Miis: the hat model\'s hair type (r26 at 0x030C0308) with hook H == FFL up (%d of them not 0)' %
          (tried, hairs), sameh == tried and hairs > 0, '%d of %d' % (sameh, tried))
    print('imports run: %s' % ', '.join('%s %d' % kv for kv in sorted(m.used.items())))
    print('all passed' if not fails else '%d FAILED' % fails)
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())
