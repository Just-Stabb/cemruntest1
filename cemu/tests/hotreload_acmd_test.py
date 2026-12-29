#!/usr/bin/env python3
"""Patch 0244's ACMD swap, through the game's own code (unicorn on the exe's sections; never run natively):

  python3 cemu/tests/hotreload_acmd_test.py CROSS_F.rpx [MORE.rpx ...]

Smash4HotReload's SwapAcmd copies a changed ACMD file into a buffer of its own and has the game convert it by calling the
set function 0x02BEE1CC on a scratch set head that points at one node {file 0, next 0}. This checks, in each exe given:
- the words patch 0244 relies on (the same list as s_hrWords in Smash4HotReload.inl);
- 0x02BEE1CC on the scratch set: returns 0, reuses the node (no operator new / delete called), the node = {file, 0},
  the head unchanged, every command's CRC replaced by the game's index (stepped by the game's sizes), +4 = 1;
- a file already converted (+4 = 1) is left as it is (the game would not convert it twice);
- the bind 0x02BEE404 over a slot's set after the swap ({new file, next} -> {common file, 0}): a script of the new file
  binds into the new buffer, a common script is still found in the common file, an unknown hash is not found.
"""
import os
import struct
import sys
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', '..', 'tools'))
from stage_slot_test import machine, RET  # noqa: E402
from unicorn import UC_HOOK_CODE  # noqa: E402
from unicorn.ppc_const import UC_PPC_REG_1, UC_PPC_REG_3, UC_PPC_REG_4, UC_PPC_REG_5, UC_PPC_REG_6, UC_PPC_REG_31, UC_PPC_REG_LR  # noqa: E402

CRC_TABLE, COUNT, SIZES = 0x100FAAB8, 584, 0x100FA198
SET, NEW, DEL, BIND, BIND_FOUND, BIND_MISS = 0x02BEE1CC, 0x03374578, 0x0337460C, 0x02BEE404, 0x02BEE4E4, 0x02BEE4BC
FILE, COMMON, SCRATCH, AGENT, HEAD2 = 0x7F004000, 0x7F006000, 0x7F003F00, 0x7F003E00, 0x7F003D00

WORDS = [  # s_hrWords (Smash4HotReload.inl)
    (0x02FBA350, 0x9421FFD8), (0x02E4E654, 0x7C0802A6), (0x02BEE1CC, 0x9421FFE0), (0x02BEE27C, 0x2C060002),
    (0x02BEE2DC, 0x901F0004), (0x02E41EB4, 0x907F0430), (0x02E41EF4, 0x907F043C), (0x02E41F34, 0x907F0438),
    (0x02E41F74, 0x907F0434), (0x032D48C8, 0x7C0802A6), (0x032D4C18, 0x7C0802A6), (0x032D403C, 0x7C0802A6),
    (0x032D3FE8, 0x7C0802A6), (0x032D3578, 0x7C0802A6), (0x032D4488, 0x7C0802A6), (0x032DBD38, 0x9421FE70),
    (0x032DB358, 0x9421FDA0), (0x02EA5BC0, 0x7C0802A6), (0x03374578, 0x7C0802A6), (0x0337460C, 0x2C030000)]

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


def call(mu, fn, regs, stop=RET, count=200000):
    for r, v in regs.items():
        mu.reg_write(r, v)
    mu.reg_write(UC_PPC_REG_1, 0x7F00F000)
    mu.reg_write(UC_PPC_REG_LR, RET)
    mu.emu_start(fn, stop, count=count)
    return mu.reg_read(UC_PPC_REG_3)


def acmd(scripts, cmds, version=2):
    """an ACMD file: 'ACMD', version, script count, command count, {hash, offset} sorted by hash, then the scripts' words"""
    table, body, at = [], [], 0x10 + 8 * len(scripts)
    for h, words in sorted(scripts):
        table.append((h, at + 4 * len(body)))
        body += words
    d = b'ACMD' + struct.pack('>III', version, len(scripts), cmds)
    d += b''.join(struct.pack('>II', h, o) for h, o in table)
    return d + b''.join(struct.pack('>I', w) for w in body), table


def one(path):
    mu = machine(path)
    print('-- %s' % os.path.basename(path))
    check('words patch 0244 relies on', [hex(a) for a, w in WORDS if r32(mu, a) != w], [])
    pairs = [(r32(mu, CRC_TABLE + 8 * i), r32(mu, CRC_TABLE + 8 * i + 4)) for i in range(COUNT)]
    idx = dict(pairs)
    size = {i: r32(mu, SIZES + 4 * i) for _, i in pairs}
    # two scripts of real commands (each command's words: its CRC then size - 1 argument words)
    picks = [c for c, i in pairs if 1 <= size[i] <= 6][:5]
    def words(crcs):
        out = []
        for c in crcs:
            out += [c] + [0x11110000 + k for k in range(size[idx[c]] - 1)]
        return out
    s1, s2 = words(picks[:3]), words(picks[2:5])
    data, table = acmd([(0x90000001, s1), (0x10000002, s2)], 6)
    mu.mem_write(FILE, data)
    w32(mu, SCRATCH, 0)
    w32(mu, SCRATCH + 4, 0)
    w32(mu, SCRATCH + 8, SCRATCH)
    calls = {NEW: 0, DEL: 0}

    def hook(_mu, address, _size, _user):
        if address in calls:
            calls[address] += 1
    h = mu.hook_add(UC_HOOK_CODE, hook, begin=NEW, end=DEL + 4)
    rc = call(mu, SET, {UC_PPC_REG_3: SCRATCH + 8, UC_PPC_REG_4: FILE})
    mu.hook_del(h)
    check('0x02BEE1CC returns 0', rc, 0)
    check('no operator new / delete (the scratch node reused)', calls, {NEW: 0, DEL: 0})
    check('the node = {file, 0}, the head unchanged', (r32(mu, SCRATCH), r32(mu, SCRATCH + 4), r32(mu, SCRATCH + 8)), (FILE, 0, SCRATCH))
    check('+4 = 1 (converted)', r32(mu, FILE + 4), 1)
    body = FILE + 0x10 + 8 * 2
    order = picks[2:5] + picks[:3]                  # the body in the table's order (sorted by hash: 0x10000002's script first)
    flat = s2 + s1
    got, args, o = [], [], 0
    for c in order:
        got.append(r32(mu, body + 4 * o))
        args += [r32(mu, body + 4 * (o + k)) == flat[o + k] for k in range(1, size[idx[c]])]
        o += size[idx[c]]
    check('every command CRC -> its index (%d commands, %d words)' % (len(order), o), got, [idx[c] for c in order])
    check('arguments untouched', all(args), True)
    converted = bytes(mu.mem_read(FILE, len(data)))
    rc = call(mu, SET, {UC_PPC_REG_3: SCRATCH + 8, UC_PPC_REG_4: FILE})
    check('a converted file isn\'t converted again', (rc, bytes(mu.mem_read(FILE, len(data))) == converted), (0, True))
    # the slot's set after the swap: {new file, next} -> {common, 0}
    cdata, ctable = acmd([(0x50000003, words(picks[:1]))], 1)
    mu.mem_write(COMMON, cdata)
    call(mu, SET, {UC_PPC_REG_3: SCRATCH + 8, UC_PPC_REG_4: COMMON})   # (the common file converted as the game's own set would)
    w32(mu, HEAD2 + 8, FILE)
    w32(mu, HEAD2 + 12, HEAD2 + 16)
    w32(mu, HEAD2 + 16, COMMON)
    w32(mu, HEAD2 + 20, 0)
    w32(mu, HEAD2, HEAD2 + 8)
    mu.mem_write(AGENT, b'\0' * 0x40)

    def bind(hsh):
        mu.reg_write(UC_PPC_REG_31, 0)
        call(mu, BIND, {UC_PPC_REG_3: HEAD2, UC_PPC_REG_4: AGENT, UC_PPC_REG_5: hsh, UC_PPC_REG_6: 0}, stop=BIND_FOUND, count=5000)
        pc = mu.reg_read(UC_PPC_REG_31)
        return pc
    want = dict(table)
    check('bind: the new file\'s script', bind(0x10000002), FILE + want[0x10000002])
    check('bind: the new file\'s other script', bind(0x90000001), FILE + want[0x90000001])
    check('bind: a common script (the next node)', bind(0x50000003), COMMON + dict(ctable)[0x50000003])
    call(mu, BIND, {UC_PPC_REG_3: HEAD2, UC_PPC_REG_4: AGENT, UC_PPC_REG_5: 0x12345678, UC_PPC_REG_6: 0}, stop=BIND_MISS, count=5000)
    check('bind: an unknown hash isn\'t found (agent +4 = 0)', r32(mu, AGENT + 4), 0)


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    for p in sys.argv[1:]:
        one(p)
    print('%s: %d failure(s)' % ('PASS' if not fails else 'FAIL', fails))
    sys.exit(1 if fails else 0)


if __name__ == '__main__':
    main()
