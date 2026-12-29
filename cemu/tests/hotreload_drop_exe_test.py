#!/usr/bin/env python3
"""Patch 0245's file in a packed folder read on its own, through the game's own code (unicorn on the exe's sections; never run natively):

  python3 cemu/tests/hotreload_drop_exe_test.py CROSS_F.rpx [MORE.rpx ...]

The hot reload folder overrides one file of a packed folder by giving its table entry 0x4000 (Sm4shExplorer's OverridePackedFile; the
game makes it node flag 0x8000, 0x032DF028) and leaving every other entry of the package as it was. This checks, on fake nodes, the two
functions the game's reads go through:
- 0x032D4C88 (the node whose file a read opens): the override node -> itself (its own file under content/patch, from offset 0); its
  neighbours in the package -> the package's folder node (the package file, as before); a node in a folder below the package (0x200
  folders) -> the package; a loose file (0x100 itself) -> itself; a new file put in the package as an override -> itself;
- 0x032D4D38 (a span's bytes): one node -> its cmp; several -> end.off + end.cmp - start.off (the neighbours' spans unchanged by the
  override's size as long as it isn't their end: MergeDrop keeps its offset and never makes it shorter than its packed copy).
"""
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', '..', 'tools'))
from stage_slot_test import machine, RET  # noqa: E402
from unicorn.ppc_const import UC_PPC_REG_1, UC_PPC_REG_3, UC_PPC_REG_4, UC_PPC_REG_LR  # noqa: E402

FILE_NODE, SPAN_SIZE = 0x032D4C88, 0x032D4D38
CTX = 0x7E000000
ROOT = CTX + 0xC838C                                   # (0x032D4CAC: addis 0xd, -0x7c74)
NODES = 0x7E200000
WORDS = [(FILE_NODE, 0x7C0802A6), (SPAN_SIZE, 0x7C0802A6), (0x032D4CA4, 0x55608FFF), (0x032D4CCC, 0x550AC7FF)]
fails = 0


def check(what, got, want):
    global fails
    ok = got == want
    fails += not ok
    print('%s %s%s' % ('ok  ' if ok else 'FAIL', what, '' if ok else ': %r (want %r)' % (got, want)))


def r32(mu, a):
    return struct.unpack('>I', mu.mem_read(a, 4))[0]


def w32(mu, a, v):
    mu.mem_write(a, struct.pack('>I', v & 0xFFFFFFFF))


def w16(mu, a, v):
    mu.mem_write(a, struct.pack('>H', v & 0xFFFF))


def call(mu, fn, r3, r4):
    mu.reg_write(UC_PPC_REG_3, r3)
    mu.reg_write(UC_PPC_REG_4, r4)
    mu.reg_write(UC_PPC_REG_1, 0x7F00F000)
    mu.reg_write(UC_PPC_REG_LR, RET)
    mu.emu_start(fn, RET, count=100000)
    return mu.reg_read(UC_PPC_REG_3)


def one(path):
    mu = machine(path)
    print('-- %s' % os.path.basename(path))
    words = [hex(a) for a, w in WORDS if r32(mu, a) != w]
    check('the words read', words, [])
    if words:
        return
    try:
        mu.mem_map(CTX, 0x400000)
    except Exception:
        pass
    nodes = {}
    at = [NODES]

    def node(name, parent, flags, off=0, cmp=0):
        n = at[0]
        at[0] += 0x40
        mu.mem_write(n, b'\0' * 0x40)
        w32(mu, n + 4, parent)
        w16(mu, n + 0x10, flags)
        w32(mu, n + 0x20, off)
        w32(mu, n + 0x24, cmp)
        w32(mu, n + 0x28, cmp)
        nodes[name] = n
        return n
    w32(mu, ROOT, NODES)                               # the root node (the table's unnamed first entry)
    root = node('root', 0, 0x10)
    fighter = node('fighter/', root, 0x10)
    mario = node('mario/', fighter, 0x10 | 0x100 | 0x2000, 0)     # the package (patchlist: its packed file)
    model = node('model/', mario, 0x10 | 0x200, 0x80)
    a = node('a.nud', model, 0x8000 | 0x2000, 0x100, 0x200)        # the hot reload folder's (0x4000 -> 0x8000, patchlist -> 0x2000)
    b = node('b.nut', model, 0x0, 0x300, 0x100)
    c = node('c.vbn', model, 0x0, 0x800, 0x80)
    d = node('d.nud', model, 0x8000 | 0x2000, 0x80, 0x40)          # a new file in the package (an override at the folder's offset)
    loose = node('game.bin', fighter, 0x100 | 0x2000, 0, 100)
    check('the override -> itself (read from its own file, offset 0)', call(mu, FILE_NODE, CTX, a), a)
    check('its neighbour -> the package', call(mu, FILE_NODE, CTX, b), mario)
    check('the last file -> the package', call(mu, FILE_NODE, CTX, c), mario)
    check('a folder in the package -> the package', call(mu, FILE_NODE, CTX, model), mario)
    check('a new file put in the package -> itself', call(mu, FILE_NODE, CTX, d), d)
    check('a loose file -> itself', call(mu, FILE_NODE, CTX, loose), loose)
    # the override taken back (the modpack's again): the package again
    w16(mu, a + 0x10, 0)
    check('back: the package', call(mu, FILE_NODE, CTX, a), mario)
    w16(mu, a + 0x10, 0x8000 | 0x2000)
    span = CTX + 0x300000

    def size(start, end):
        w32(mu, span, start)
        w32(mu, span + 4, 0)
        w32(mu, span + 8, end)
        return call(mu, SPAN_SIZE, 0, span)
    check('a one-node span: its cmp', size(a, a), 0x200)
    check('b..c: the package\'s bytes from b to c\'s end', size(b, c), 0x800 + 0x80 - 0x300)
    check('a..c (the override starts it): from its offset, as before', size(a, c), 0x800 + 0x80 - 0x100)
    w32(mu, a + 0x24, 0x400)                           # a longer drop file served in place of the 0x200-byte copy
    check('... a..c with the override longer: unchanged (its size only matters as the end)', size(a, c), 0x800 + 0x80 - 0x100)
    check('... b..c unchanged', size(b, c), 0x800 + 0x80 - 0x300)
    check('no span: 0', (w32(mu, span, 0), call(mu, SPAN_SIZE, 0, span))[1], 0)


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        sys.exit(2)
    for p in sys.argv[1:]:
        one(p)
    print('hotreload_drop_exe_test: %s' % ('ok' if not fails else '%d failed' % fails))
    sys.exit(1 if fails else 0)


if __name__ == '__main__':
    main()
