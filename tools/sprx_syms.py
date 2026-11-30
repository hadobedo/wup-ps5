#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""List a decrypted PS5 sprx's exports (NID#lib#module, address); names given as arguments are resolved by NID.

    python3 tools/sprx_syms.py libSceAvcap2.sprx sceAvcap2OpenVideo sceAvcap2Start

NID: SHA-1 of name + 518D64A635DED8C1E6B039B1C3E55230 (hex), first 8 bytes reversed, base64 with "+-", 11 characters."""
import sys, struct, hashlib, base64
d = open(sys.argv[1], 'rb').read(); names = sys.argv[2:]
def nid(n):
    h = hashlib.sha1(n.encode() + bytes.fromhex('518D64A635DED8C1E6B039B1C3E55230')).digest()[:8]
    return base64.b64encode(h[::-1], b'+-').decode()[:11]
known = {nid(n): n for n in names}
phoff = struct.unpack_from('<Q', d, 0x20)[0]; phnum = struct.unpack_from('<H', d, 0x38)[0]
segs = []
for i in range(phnum):
    t, fl, off, va, pa, fs, ms, al = struct.unpack_from('<IIQQQQQQ', d, phoff + i * 56)
    if t == 1 and fs: segs.append((va, off, fs))
    if t == 2: dyn = (off, fs)
def f(va):
    for v, o, s in segs:
        if v <= va < v + s: return o + va - v
    raise ValueError(hex(va))
tags = {}
for i in range(0, dyn[1], 16):
    tg, v = struct.unpack_from('<QQ', d, dyn[0] + i); tags.setdefault(tg, v)
strtab, symtab, symsz = f(tags[5]), f(tags[6]), tags[0x6100003f]
for i in range(0, symsz, 24):
    nm, info, other, shndx, val, size = struct.unpack_from('<IBBHQQ', d, symtab + i)
    s = d[strtab + nm: d.index(b'\0', strtab + nm)].decode(errors='replace')
    base = s.split('#')[0]
    if shndx and val: print('EXP %#07x %-24s %s' % (val, s, known.get(base, '')))
