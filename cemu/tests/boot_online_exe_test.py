#!/usr/bin/env python3
"""Patch 0250's hooks run against the game's own code (unicorn on the exe's sections; never run natively):

  python3 -I cemu/tests/boot_online_exe_test.py CROSS_F.rpx [MORE.rpx ...]

0250 (the boot to the Online menu after an update's restart, Smash4BootOnline.inl) changes registers and memory at three sites and lets
the game's code do the rest. This runs that code on fake objects, with what each hook writes, and checks the game takes it as the
probe expects:
- T: TitleSequenceScene's dispatcher 0x0224B16C with its state 0: unhooked it changes to TitleViewTitleScene (0x033BA034); with the hook's
  r3 = 6 at 0x0224B1A8 it runs the title's end (the menu save, the cursors' reset) and pushes MenuSequenceScene (0x033B9F18)
- P: a menu page's update 0x029ABDF0 with its controller as BoPress leaves it (cursor, A, pressed, decided, the decided state): the
  page's result is the button's (+0x138), with the fade out for a button leaving the scene (Online) or the buttons out (vt +0xDC(0))
  for a page change (With Friends), and the cursor stored (0x029ABBE8); idle (not decided) nothing; the controller's update 0x0299F6D4
  runs the decided state (0x0299FB8C: +0x48 kept 1)
- L: the With Friends list's state 2 from 0x022958C8 with the hook's r20 = 1, r18 = 0 and the list's row on the host's: the state 0xC
  (the Join popup's), the row's friend read through NETROOM's friends (0x022920A8, 0x029D0310); a row whose status is 2: not; r20 0: not
The stubs: every call out of the code above that draws, plays a sound or touches the scene system (recorded, returning 0).
"""
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', '..', 'tools'))
from stage_slot_test import machine, RET  # noqa: E402
from unicorn import UC_HOOK_CODE  # noqa: E402
from unicorn.ppc_const import (UC_PPC_REG_1, UC_PPC_REG_3, UC_PPC_REG_4, UC_PPC_REG_5, UC_PPC_REG_18, UC_PPC_REG_20,  # noqa: E402
                               UC_PPC_REG_31, UC_PPC_REG_LR)

DATA = 0x7E000000
fails = 0


def check(what, ok, detail=''):
    global fails
    fails += not ok
    print('%s %s%s' % ('ok  ' if ok else 'FAIL', what, '' if ok else ': ' + detail))


def r32(mu, a):
    return struct.unpack('>I', mu.mem_read(a, 4))[0]


def w32(mu, a, v):
    mu.mem_write(a, struct.pack('>I', v & 0xFFFFFFFF))


def w8(mu, a, v):
    mu.mem_write(a, bytes([v & 0xFF]))


def w16(mu, a, v):
    mu.mem_write(a, struct.pack('>H', v & 0xFFFF))


def cstr(mu, a):
    b = bytes(mu.mem_read(a, 64))
    return b.split(b'\0')[0].decode('latin-1')


class Stubs:
    """Functions replaced by `blr` (r3 = their value), each call recorded with r3 - r5"""

    def __init__(self, mu, table):
        self.calls = []
        self.table = dict(table)
        for a in self.table:
            mu.mem_write(a, struct.pack('>I', 0x4E800020))     # blr
        mu.hook_add(UC_HOOK_CODE, self.hit, begin=min(self.table), end=max(self.table) + 4)

    def hit(self, mu, addr, size, _):
        if addr in self.table:
            self.calls.append((addr, mu.reg_read(UC_PPC_REG_3), mu.reg_read(UC_PPC_REG_4), mu.reg_read(UC_PPC_REG_5)))
            v = self.table[addr]
            mu.reg_write(UC_PPC_REG_3, v(mu) if callable(v) else v)

    def named(self, a):
        return [c for c in self.calls if c[0] == a]


def ensure(mu, lo, hi):
    """map what isn't mapped of [lo, hi) (the exe's bss: not in its file)"""
    lo &= ~0xFFF
    hi = (hi + 0xFFF) & ~0xFFF
    have = sorted((b, e + 1) for b, e, _ in mu.mem_regions())
    a = lo
    for b, e in have + [(hi, hi)]:
        if b > a and a < hi:
            mu.mem_map(a, min(b, hi) - a)
        a = max(a, e)
        if a >= hi:
            break


def run(mu, start, regs, until=RET, count=200000):
    for r, v in regs.items():
        mu.reg_write(r, v)
    mu.reg_write(UC_PPC_REG_1, 0x7F00F000)
    mu.reg_write(UC_PPC_REG_LR, RET)
    mu.emu_start(start, until, count=count)


def test_title(path):
    mu = machine(path)
    mu.mem_map(DATA, 0x100000)
    ensure(mu, 0x10000000, 0x10800000)
    this = DATA + 0x1000
    stack_top = [0]
    st = Stubs(mu, {0x030CB384: 0, 0x03400324: lambda m: stack_top[0], 0x030CB3A8: 0, 0x02020A28: 0, 0x033FD92C: 0, 0x033BA034: 0,
                    0x033B9F18: 0, 0x033FD918: 0, 0x020013BC: 0, 0x0300174C: DATA + 0x8000, 0x02FFD1B0: 0})
    w32(mu, this, DATA + 0x2000)                           # (its +0: the scene system's, +0x130 written)
    hooked = [False]

    def at_site(m, addr, size, _):
        if hooked[0] and m.reg_read(UC_PPC_REG_3) <= 1:  # HOOK T: as HLE_BoTitle (armed once)
            m.reg_write(UC_PPC_REG_3, 6)
            hooked[0] = False
    mu.hook_add(UC_HOOK_CODE, at_site, begin=0x0224B1A8, end=0x0224B1A8)
    print('-- %s: T' % os.path.basename(path))
    run(mu, 0x0224B16C, {UC_PPC_REG_3: this})
    names = [cstr(mu, c[2]) for c in st.named(0x033FD92C)]
    check('unhooked: state 0 -> TitleViewTitleScene (a change)', names == ['TitleViewTitleScene'] and len(st.named(0x033BA034)) == 1 and
          not st.named(0x033B9F18), repr(names))
    st.calls.clear()
    hooked[0] = True
    run(mu, 0x0224B16C, {UC_PPC_REG_3: this})
    names = [cstr(mu, c[2]) for c in st.named(0x033FD92C)]
    check('hooked: state 0 -> the title\'s end: MenuSequenceScene pushed', names == ['MenuSequenceScene'] and len(st.named(0x033B9F18)) == 1
          and not st.named(0x033BA034) and st.named(0x0300174C) and st.named(0x02FFD1B0), repr(names))
    check('the menus\' cursors reset on the menu save\'s +0x68', [c[1] for c in st.named(0x02FFD1B0)] == [DATA + 0x8000 + 0x68])
    st.calls.clear()
    stack_top[0] = 1
    run(mu, 0x0224B16C, {UC_PPC_REG_3: this})              # (one-shot: disarmed)
    names = [cstr(mu, c[2]) for c in st.named(0x033FD92C)]
    check('then the title again (state 1, not hooked)', names == ['TitleViewTitleScene'], repr(names))


def test_page(path):
    mu = machine(path)
    mu.mem_map(DATA, 0x100000)
    ensure(mu, 0x10000000, 0x10800000)
    page, ctrl, clist, cur, fade, vt = DATA + 0x1000, DATA + 0x2000, DATA + 0x3000, DATA + 0x3100, DATA + 0x4000, DATA + 0x5000
    leaves = [1]
    st = Stubs(mu, {0x029ABB08: 0, 0x0299F51C: lambda m: leaves[0], 0x03023B18: 0, 0x029ABBE8: 0, DATA + 0x6000: 0, 0x0309AEF8: 0})
    print('-- %s: P' % os.path.basename(path))

    def setup(results, idx, decided):
        mu.mem_write(page, b'\0' * 0x300)
        mu.mem_write(ctrl, b'\0' * 0x100)
        w32(mu, page + 0x54, vt)
        w32(mu, vt + 0xDC, DATA + 0x6000)                 # the page's vt +0xDC (the buttons in / out)
        w32(mu, page + 0x144, len(results))
        for i, r in enumerate(results):
            w32(mu, page + 0x148 + 4 * i, r)
        w32(mu, page + 0x228, ctrl)
        w32(mu, ctrl + 0x20, 3)
        w32(mu, ctrl + 0x58, ctrl)
        w32(mu, ctrl + 0x64, clist)
        w32(mu, clist + 0x1C, cur)
        w32(mu, cur + 0x10, 0)
        w32(mu, 0x102F704C, fade)
        w32(mu, fade + 8, 0)
        if decided:                                        # BoPress
            w32(mu, cur + 0x10, idx)
            w8(mu, ctrl + 0x4A, 1)
            w8(mu, ctrl + 0x49, 1)
            w8(mu, ctrl + 0x48, 1)
            w16(mu, ctrl + 0x5C, 0)
            w16(mu, ctrl + 0x5E, 0xFFFF)
            w32(mu, ctrl + 0x60, 0x0299FB8C)
    setup([3, 4, 5, 6], 1, False)
    run(mu, 0x029ABDF0, {UC_PPC_REG_3: page})
    check('idle (no decision): no result', r32(mu, page + 0x138) == 0 and not st.named(0x0299F51C))
    st.calls.clear()
    setup([3, 4, 5, 6], 1, True)
    leaves[0] = 1
    run(mu, 0x029ABDF0, {UC_PPC_REG_3: page})
    check('the main menu\'s Online pressed: result 4, the fade out, the cursor stored',
          r32(mu, page + 0x138) == 4 and len(st.named(0x03023B18)) == 1 and [c[2] for c in st.named(0x029ABBE8)] == [1] and
          not st.named(DATA + 0x6000), repr(st.calls))
    st.calls.clear()
    setup([3, 9, 8], 0, True)
    leaves[0] = 0
    run(mu, 0x029ABDF0, {UC_PPC_REG_3: page})
    check('the Online menu\'s With Friends pressed: result 3, the buttons out (vt +0xDC(0))',
          r32(mu, page + 0x138) == 3 and [c[2] for c in st.named(DATA + 0x6000)] == [0] and not st.named(0x03023B18), repr(st.calls))
    st.calls.clear()
    setup([3, 4], 0, True)
    w32(mu, fade + 8, 1)                                   # (the screen fade going out, not done: the decision waits)
    w8(mu, fade, 0)
    run(mu, 0x029ABDF0, {UC_PPC_REG_3: page})
    check('a fade going out: the decision waits (no result)', r32(mu, page + 0x138) == 0)
    # the controller's update runs the decided state (the hook's PTMF: this +0, non-virtual 0x0299FB8C): +0x48 set again
    setup([3, 4], 0, True)
    w8(mu, ctrl + 0x48, 0)
    run(mu, 0x0299F6D4, {UC_PPC_REG_3: ctrl})
    check('the controller\'s update: the decided state keeps +0x48 = 1', mu.mem_read(ctrl + 0x48, 1)[0] == 1)


def test_routes(path):
    mu = machine(path)
    mu.mem_map(DATA, 0x100000)
    ensure(mu, 0x10000000, 0x10800000)
    st = Stubs(mu, {0x029ACFC0: 0, 0x029ACEA4: 0})
    print('-- %s: the routes (0x0218AAA0)' % os.path.basename(path))
    for pg, res, want in ((0, 4, ('key', 9)), (2, 3, ('page', 3)), (3, 3, ('key', 0xE)), (3, 4, ('key', 0xF))):
        st.calls.clear()
        run(mu, 0x0218AAA0, {UC_PPC_REG_3: DATA + 0x100, UC_PPC_REG_4: pg, UC_PPC_REG_5: res})
        got = [('key', c[2]) if c[0] == 0x029ACFC0 else ('page', c[2]) for c in st.calls]
        check('page %d result %d -> %s 0x%x' % (pg, res, want[0], want[1]), got == [want], repr(got))


def test_list(path):
    mu = machine(path)
    mu.mem_map(DATA, 0x100000)
    ensure(mu, 0x10000000, 0x10800000)
    scene, lst, scr, net = DATA + 0x10000, DATA + 0x11000, DATA + 0x12000, DATA + 0x20000
    vec, rows, fr0, fr1 = DATA + 0x40000, DATA + 0x41000, DATA + 0x42000, DATA + 0x42100
    host = 0x7E123456
    st = Stubs(mu, {0x02988400: 0, 0x03269AD0: 0, 0x03269CF4: 0, 0x032671CC: 0, 0x0229239C: 0, 0x03268A44: 0})
    print('-- %s: L' % os.path.basename(path))

    def setup(cursor, status):
        mu.mem_write(scene, b'\0' * 0x1000)
        w32(mu, scene + 0x144, 2)
        w32(mu, scene + 0x148, 1)
        w32(mu, scene + 0x7D4, lst)
        w32(mu, lst + 0x30, scr)
        w32(mu, scr + 0x38, 0)
        w32(mu, lst + 0x48, cursor)
        w32(mu, 0x102F711C, net)
        w32(mu, net + 0x13748 + 4, vec)
        w32(mu, vec + 4, rows)
        w32(mu, vec + 8, rows + 2 * 0x2C)
        w8(mu, rows + 4, 1)
        w32(mu, rows + 4 + 0x10, fr0)
        w32(mu, fr0, 0x11112222)
        w32(mu, fr0 + 0xC, 0)
        w8(mu, rows + 0x2C + 4, 1)
        w32(mu, rows + 0x2C + 4 + 0x10, fr1)
        w32(mu, fr1, host)
        w32(mu, fr1 + 0xC, status)
    mu.hook_add(UC_HOOK_CODE, lambda m, addr, size, _: m.emu_stop(), begin=0x022959F8, end=0x022959F8)   # (no press: out)
    for cursor, status, a, want in ((1, 0, 1, 0xC), (1, 2, 1, 2), (1, 0, 0, 2), (2, 0, 1, 2)):
        setup(cursor, status)
        run(mu, 0x022958C8, {UC_PPC_REG_31: scene, UC_PPC_REG_20: a, UC_PPC_REG_18: 0}, until=0x022959CC)
        got = r32(mu, scene + 0x144)
        check('the list: A %d on row %d (status %d): the state 0x%x' % (a, cursor, status, want), got == want, 'state 0x%x' % got)


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    for p in sys.argv[1:]:
        test_title(p)
        test_page(p)
        test_routes(p)
        test_list(p)
    print('boot online exe test: %s' % ('ALL PASSED' if not fails else '%d FAILED' % fails))
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())
