#!/usr/bin/env python3
"""Patch 0261's parameter files read again by the game's own parse (unicorn on the exe's sections; never run natively):

  python3 cemu/tests/hotreload_params_exe_test.py CROSS_F.rpx [MORE.rpx ...] [--params DIR]

1. The words 0261 relies on (Smash4HotReload.inl's s_hrP2Words): the param objects' list (head 0x1042935C, next +0x14, linked by the
   constructor 0x033B4314), the boot's own loop over it (0x033B4C00: Resource 0x032D7220, parse 0x033B4770, release 0x032D4200), the
   parse keeping the node at +0, the reader at +0xC, the step after the parse at +0x20, and the group / string guards that keep their
   storage when the count / length is the same (0x033B3F14, 0x033B5110).
2. With --params DIR (parameter files as the game has them, named like param__item__item_common_param.bin: the path with / as __; the
   user's own files, never committed): for the item, Smash Run enemy, effect and Multi-Man objects, the game's own owner constructor,
   then the game's reader 0x033B452C over the file three times: the first (the boot's: its groups made), the same bytes again, and the
   file with one value of each kind changed (a float, an integer): the second and third must read the whole file with no error and no
   allocation (the parse's own temporaries balanced), and the changed value must reach the object; a group with one more entry must
   allocate (why 0261 refuses a changed count).
"""
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', '..', 'tools'))
from stage_slot_test import machine, RET  # noqa: E402
from unicorn import UC_HOOK_CODE, UC_HOOK_MEM_UNMAPPED  # noqa: E402
from unicorn.ppc_const import (UC_PPC_REG_1, UC_PPC_REG_3, UC_PPC_REG_4, UC_PPC_REG_5, UC_PPC_REG_6, UC_PPC_REG_LR,  # noqa: E402
                               UC_PPC_REG_PC)

# (address, word) as Smash4HotReload.inl's s_hrP2Words, then 0244's two safe points (the reset and the set-up 0261 runs at)
WORDS = [
    (0x033B42E8, 0x856A935C), (0x033B42F4, 0x91630014), (0x033B435C, 0x4BFFFF81), (0x033B4C98, 0x83FF935C), (0x033B4CB8, 0x4BF22569),
    (0x033B4CC4, 0x4BFFFAAD), (0x033B4CC8, 0x83FF0014), (0x033B4CD4, 0x4BF1F52D), (0x033B4770, 0x7C0802A6), (0x033B47C0, 0x911D0000),
    (0x033B46EC, 0x811D000C), (0x033B4510, 0x800C0020), (0x033B3F38, 0x7C1F4840), (0x033B3F3C, 0x41820134), (0x033B51CC, 0x7C005040),
    (0x032D7220, 0x7C0802A6), (0x032D4200, 0x7C0802A6),
    (0x02FBA350, 0x9421FFD8), (0x02E4E654, 0x7C0802A6),
]
READ = 0x033B452C                                      # (param object, reader): header, the reader at +0xC, the step at +0x20
MAP_CTOR, MAP_DTOR = 0x032E52B8, 0x032E5AF8            # the reader's name map (0x033B4770's own)
READER_VT0, READER_VT = 0x1019C1BC, 0x1019C1E4
ALLOC = (0x03374578, 0x033747A4, 0x033749FC)           # operator new; the heaps' alloc
FREE = (0x0337460C, 0x033747E0, 0x03374548)
POOL_ALLOC, POOL_FREE = 0x03375FB8, 0x033760C4         # the parse's temporaries (pool 0x10575A54)
MEMCPY = 0x04B811C0
IMPORTS = (0x04B70000, 0x04B90000)
HEAP = 0x60000000
# file, its owner's constructor, the param object's offset in it, the reader expected at +0xC
CASES = [
    ('param__item__item_common_param.bin', 0x03074FF4, 0x15540, 0x03078998),
    ('param__enemy__gl__enemy_param.bin', 0x02DC62AC, 0x3C, 0x02DC6EDC),
    ('param__enemy__gl__enemy_thrownnode_param.bin', 0x02DC6400, 0x14, 0x02DC6F10),
    ('param__effect__effect_param.bin', 0x02D8863C, 0x80, 0x02D88CCC),
    ('param__kumite__kumite_param_cafe.bin', 0x0281FEF8, 0xEC, 0x02825284),
]
fails = 0


def check(what, got, want):
    global fails
    ok = got == want
    fails += not ok
    print('%s %s%s' % ('ok  ' if ok else 'FAIL', what, '' if ok else ': %r (want %r)' % (got, want)))


def values(b):
    """the typed stream's values: (offset of the type byte, type, value offset); groups' and strings' counts as values of type 0x20 / 8"""
    out, p = [], 0
    if b[:1] == b'\xff':
        names, p = struct.unpack('>I', b[4:8])[0], 8
        for _ in range(names):
            p = b.index(b'\0', p) + 5
    size = {1: 1, 2: 1, 3: 2, 4: 2, 5: 4, 6: 4, 7: 4}
    while p < len(b):
        t = b[p]
        if t in size:
            out.append((p, t, p + 1))
            p += 1 + size[t]
        elif t in (8, 0x20):
            c = struct.unpack('>I', b[p + 1:p + 5])[0]
            out.append((p, t, p + 1))
            p += 5 + (c if t == 8 else 0)
        elif not any(b[p:]):
            break
        else:
            raise ValueError('type 0x%02x at 0x%x' % (t, p))
    return out


class Game:
    def __init__(self, path):
        self.mu = mu = machine(path)
        mu.mem_map(HEAP, 0x4000000)
        for page in range(IMPORTS[0], IMPORTS[1], 0x1000):    # (an exe whose code ends before its imports: the hook answers them)
            try:
                mu.mem_map(page, 0x1000)
                mu.mem_write(page, b'\x4e\x80\x00\x20' * 0x400)
            except Exception:
                pass
        self.top = HEAP
        self.n = {'new': 0, 'del': 0, 'pa': 0, 'pf': 0}
        mu.hook_add(UC_HOOK_CODE, self.hook, begin=0x02000000, end=0x05000000)
        mu.hook_add(UC_HOOK_MEM_UNMAPPED, self.unmapped)

    def r32(self, a):
        return struct.unpack('>I', self.mu.mem_read(a, 4))[0]

    def w32(self, a, v):
        self.mu.mem_write(a, struct.pack('>I', v & 0xFFFFFFFF))

    def alloc(self, n):
        a = (self.top + 0x3F) & ~0x3F
        self.top = a + max(n, 4)
        self.mu.mem_write(a, b'\0' * max(n, 4))
        return a

    def ret(self, v):
        self.mu.reg_write(UC_PPC_REG_3, v)
        self.mu.reg_write(UC_PPC_REG_PC, self.mu.reg_read(UC_PPC_REG_LR))

    def hook(self, uc, addr, _size, _):
        r3 = uc.reg_read(UC_PPC_REG_3)
        if addr in ALLOC:
            self.n['new'] += 1
            self.ret(self.alloc(r3))
        elif addr in FREE:
            self.n['del'] += 1
            self.ret(0)
        elif addr == POOL_ALLOC:
            self.n['pa'] += 1
            self.ret(self.alloc(uc.reg_read(UC_PPC_REG_4)))
        elif addr == POOL_FREE:
            self.n['pf'] += 1
            self.ret(0)
        elif addr == 0x033B4770:                       # (the owner constructor's own parse by path: read below instead)
            self.ret(0)
        elif IMPORTS[0] <= addr < IMPORTS[1]:
            if addr == MEMCPY:
                n = uc.reg_read(UC_PPC_REG_5)
                uc.mem_write(r3, bytes(uc.mem_read(uc.reg_read(UC_PPC_REG_4), n)))
            self.ret(r3)

    @staticmethod
    def unmapped(uc, _acc, addr, _size, _val, _):
        if 0x10000000 <= addr < 0x11000000:            # (the exe's zero-filled data past its sections)
            uc.mem_map(addr & ~0xFFF, 0x1000)
            return True
        return False

    def call(self, fn, *args):
        for r, v in zip((UC_PPC_REG_3, UC_PPC_REG_4, UC_PPC_REG_5, UC_PPC_REG_6), args):
            self.mu.reg_write(r, v)
        self.mu.reg_write(UC_PPC_REG_1, 0x7F00F000)
        self.mu.reg_write(UC_PPC_REG_LR, RET)
        self.mu.emu_start(fn, RET, count=50_000_000)
        return self.mu.reg_read(UC_PPC_REG_3)

    def parse(self, obj, data):
        """0x033B4770's reader on the bytes, then 0x033B452C: (error, bytes read, heap (new, del), pool (alloc, free), ok)"""
        for k in self.n:
            self.n[k] = 0
        buf = self.alloc(len(data))
        self.mu.mem_write(buf, data)
        rd = self.alloc(0x40)
        self.w32(rd + 0x18, READER_VT0)
        self.call(MAP_CTOR, rd + 0xC)
        self.w32(rd + 0x18, READER_VT)
        self.w32(rd + 0x1C, buf)
        self.w32(rd + 0x20, len(data))
        self.w32(rd + 0x24, 0)
        self.mu.mem_write(rd + 9, bytes([1 if self.mu.mem_read(obj + 9, 1)[0] else 0]))
        self.mu.mem_write(obj + 8, b'\0')
        self.call(READ, obj, rd)
        out = (self.r32(rd), self.r32(rd + 0x24), (self.n['new'], self.n['del']), self.mu.mem_read(obj + 8, 1)[0])
        self.call(MAP_DTOR, rd + 0xC)
        return out, (self.n['pa'], self.n['pf'])


def snapshot(g, lo, hi):
    return bytes(g.mu.mem_read(lo, hi - lo))


def one(path, pdir):
    g = Game(path)
    print('-- %s' % os.path.basename(path))
    bad = [hex(a) for a, w in WORDS if g.r32(a) != w]
    check('the words 0261 reads', bad, [])
    if bad or not pdir:
        return
    for name, ctor, off, cb in CASES:
        fp = os.path.join(pdir, name)
        if not os.path.exists(fp):
            print('skip %s (not in %s)' % (name, pdir))
            continue
        data = open(fp, 'rb').read()
        top0 = g.top
        obj = g.call(ctor, 0, 0) + off
        check('%s: its reader' % name, hex(g.r32(obj + 0xC)), hex(cb))
        check('%s: no step after its parse' % name, g.r32(obj + 0x20), 0)
        first, _ = g.parse(obj, data)
        check('%s: the boot\'s parse' % name, (first[0], first[1], first[3]), (0, len(data), 1))
        lo, hi = top0, g.top                           # (the owner's struct and what its parse made)
        before = snapshot(g, lo, hi)
        again, pool = g.parse(obj, data)
        check('%s: the same bytes again: read whole, nothing allocated' % name, again, (0, len(data), (0, 0), 1))
        check('%s: ... the temporaries balanced' % name, pool[0], pool[1])
        check('%s: ... the objects unchanged' % name, snapshot(g, lo, hi) == before, True)
        vals = values(data)
        changed = bytearray(data)
        f = next((v for v in vals if v[1] == 7), None)
        i = next((v for v in vals if v[1] in (5, 6)), None)
        if f:
            changed[f[2]:f[2] + 4] = struct.pack('>f', struct.unpack('>f', data[f[2]:f[2] + 4])[0] + 123.5)
        if i:
            changed[i[2]:i[2] + 4] = struct.pack('>I', (struct.unpack('>I', data[i[2]:i[2] + 4])[0] + 7) & 0xFFFFFFFF)
        val, pool = g.parse(obj, bytes(changed))
        check('%s: values changed: read whole, nothing allocated' % name, val, (0, len(data), (0, 0), 1))
        after = snapshot(g, lo, hi)
        diff = sum(1 for k in range(0, len(before), 4) if before[k:k + 4] != after[k:k + 4])
        check('%s: ... the new values in the objects (words changed)' % name, diff, (f is not None) + (i is not None))
        grp = next((v for v in vals if v[1] == 0x20 and struct.unpack('>I', data[v[2]:v[2] + 4])[0]), None)
        if grp:
            g.parse(obj, data)
            # one more entry than the file has: the stream can't read it (the file ends), but the group is made again first
            more = bytearray(data)
            c = struct.unpack('>I', data[grp[2]:grp[2] + 4])[0]
            more[grp[2]:grp[2] + 4] = struct.pack('>I', c + 1)
            res, _ = g.parse(obj, bytes(more))
            check('%s: a group\'s count changed: its storage made again (why 0261 refuses it)' % name, res[2][0] > 0, True)


def main():
    args = sys.argv[1:]
    pdir = None
    if '--params' in args:
        k = args.index('--params')
        pdir = args[k + 1]
        del args[k:k + 2]
    if not args:
        print(__doc__)
        sys.exit(2)
    for a in args:
        one(a, pdir)
    print('hotreload_params_exe_test: %s' % ('FAILED (%d)' % fails if fails else 'passed'))
    sys.exit(1 if fails else 0)


if __name__ == '__main__':
    main()
