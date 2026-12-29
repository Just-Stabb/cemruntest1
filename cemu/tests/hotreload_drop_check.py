#!/usr/bin/env python3
"""Patch 0245: the tables and patchlist hotreload_test.cpp wrote for the hot reload folder, read by the repo's own tools
(tools/rf_check.py's reader, tools/rf_diff.py's diff) and by a reader written from the game's code, not from Sm4shExplorer's:
  - 0x032DEAA4: the body's first entry is the root (no name), each entry's depth in its flags' low byte;
  - the name of an entry: chunk (w >> 13) & 0x3FF of 0x2000 bytes, offset w & 0x1FFF in it; the extension (w >> 24) from the table after
    the chunks (a u32 count, then each extension's name offset);
  - 0x032E0450: patchlist = a 0x80-byte header (+4: the count), then 0x80-byte paths.
  python3 hotreload_drop_check.py OUT_DIR      (the folder hotreload_test wrote)
"""
import os
import struct
import subprocess
import sys
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
TOOLS = os.path.join(HERE, '..', '..', 'tools')
sys.path.insert(0, TOOLS)
import rf_check  # noqa: E402
import rf_diff  # noqa: E402

fails = 0
checks = 0


def check(c, what):
    global fails, checks
    checks += 1
    if not c:
        fails += 1
        print('FAIL', what)


def game_read(path):
    """[(path, off, cmp, dec, flags)] as the game builds its nodes"""
    d = open(path, 'rb').read()
    ress, clen, dlen, names_off, names_size, n1 = (struct.unpack_from('<I', d, o)[0] for o in (0x10, 0x18, 0x1C, 0x20, 0x24, 0x28))
    f = zlib.decompress(d[0x80:0x80 + clen])
    check(len(f) == dlen, 'the body inflates to its header size')
    check(n1 == (ress - 0x18) // 24 + 1, 'the entry count (with the root)')
    names = f[names_off - 0x80:names_off - 0x80 + names_size]
    chunks = names[0]
    xt = 4 + chunks * 0x2000
    nx = struct.unpack_from('<I', names, xt)[0]
    exts = []
    for k in range(nx):
        o = struct.unpack_from('<I', names, xt + 4 + 4 * k)[0]
        exts.append('' if k == 0 or o == 0 else names[4 + o:names.index(b'\0', 4 + o)].decode())
    root_off, root_nm, _c, _d, _t, root_fl = struct.unpack_from('<6I', f, 0)
    check(root_fl & 0x200 and names[4 + (root_nm & 0x1FFF)] == 0, 'the root: a folder with no name')
    out, parts = [], [''] * 64
    for i in range((ress - 0x18) // 24):
        off, w, cmp, dec, _ts, fl = struct.unpack_from('<6I', f, 0x18 + 24 * i)
        chunk, at = (w >> 13) & 0x3FF, w & 0x1FFF
        base = 4 + chunk * 0x2000 + at
        end = names.index(b'\0', base)
        check(end - 4 < (chunk + 1) * 0x2000, 'a name inside its chunk')
        name = names[base:end].decode() + exts[w >> 24]
        depth = fl & 0xFF
        parts[depth - 1] = name
        out.append(('data/' + ''.join(parts[:depth]), off, cmp, dec, fl))
    return out


def main():
    out = sys.argv[1]
    big = os.path.join(out, 'resource(us_en)')
    g = game_read(big)
    r = rf_check.load(big)
    check(len(g) == len(r) == 15 + 1 + 1500 + 1 and all(a[0] == 'data/' + b['path'] for a, b in zip(g, r)),
          'the game\'s reader and rf_check agree on every path (%d, %d)' % (len(g), len(r)))
    check(any(p.endswith('file_number_1499.bin') for p, *_ in g), 'the last name (past several chunks)')
    res = subprocess.run([sys.executable, os.path.join(TOOLS, 'rf_check.py'), big], capture_output=True, text=True)
    check(res.returncode == 0, 'rf_check: no loose file in a package (%s)' % res.stdout.strip().splitlines()[-1:])
    # the boot overlay against the modpack's table, as rf_diff sees it
    _, old = rf_diff.load(os.path.join(out, 'resource(us_en).modpack'))
    _, new = rf_diff.load(os.path.join(out, 'resource(us_en).overlay'))
    d = {p: (w, n) for p, w, n in rf_diff.diff(old, new)}
    check(d.get('fighter/kirby/script/animcmd/body/game.bin', ('',))[0] == 'changed', 'the loose override: resized (%s)' % d)
    check(d.get('fighter/mario/model/a.nud') == ('flags', '4 -> 4004'), 'in the packed folder: only its flags (0x4000), its place kept (%s)' % (d.get('fighter/mario/model/a.nud'),))
    check(d.get('fighter/newguy/', ('',))[0] == 'added' and d.get('fighter/newguy/x/y.bin', ('',))[0] == 'added', 'the new folders and file')
    check(all(p in ('fighter/kirby/script/animcmd/body/game.bin', 'fighter/mario/model/a.nud', 'fighter/newguy/', 'fighter/newguy/x/',
                    'fighter/newguy/x/y.bin') for p in d), 'nothing else changed (%s)' % sorted(d))
    for p in ('fighter/mario/model/b.nut', 'fighter/mario/model/c.vbn', 'fighter/mario/', 'fighter/mario/model/'):
        check((old[p]['off'], old[p]['cmp'], old[p]['dec'], old[p]['fl']) == (new[p]['off'], new[p]['cmp'], new[p]['dec'], new[p]['fl']),
              'the packed folder\'s other entries as they were: ' + p)
    gg = game_read(os.path.join(out, 'resource(us_en).overlay'))
    check([e[0] for e in gg] == ['data/' + e for e in new], 'the overlay as the game reads it')
    # the patchlist
    pl = open(os.path.join(out, 'patchlist'), 'rb').read()
    n = struct.unpack_from('<I', pl, 4)[0]
    paths = [pl[0x80 + 0x80 * i:0x100 + 0x80 * i].split(b'\0')[0].decode() for i in range(n)]
    check(len(pl) == 0x80 + 0x80 * n and pl[2:4] == b'PL', 'the patchlist\'s size and header')
    check(set(paths) == {'data/fighter/kirby/script/animcmd/body/effect.bin', 'data/fighter/kirby/script/animcmd/body/game.bin',
                         'data/fighter/mario/model/a.nud', 'data/fighter/newguy/x/y.bin'}, 'the patchlist: %s' % paths)
    check(all(p.startswith('data') for p in paths), 'every path is one the game takes (data/, data(xx_yy)/)')
    print('hotreload_drop_check: %d checks, %d failed' % (checks, fails))
    sys.exit(1 if fails else 0)


if __name__ == '__main__':
    main()
