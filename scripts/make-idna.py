#!/usr/bin/env python3
# Makes src/core/idna.dat, what host names with any characters need, from source/data/unidata of ICU
# Copyright (C) 2026 René Rebe <rene@exactco.de>
# SPDX-License-Identifier: GPL-2.0-only
#
# make-idna.py ppucd.txt norm2/uts46.txt
import pathlib
import re
import sys
import zlib

BIDI = ['L', 'R', 'AL', 'EN', 'ES', 'CS', 'ET', 'AN', 'ON', 'BN', 'NSM']  # as in idna.cc, any other: 15
JOIN = ['U', 'L', 'R', 'D', 'T', 'C']
SCRIPTS = ['Zyyy', 'Zinh', 'Latn', 'Cyrl', 'Grek', 'Hani', 'Hira', 'Kana', 'Hang', 'Bopo']  # these first, then the others as they come
VALID, IGNORED, DISALLOWED, MAPPED = range(4)

defaults, block, chars = {}, {}, {}


def apply(props, fields):
    for f in fields:
        k, eq, v = f.partition('=')
        if eq:
            props[k] = v
        elif f.startswith('-'):
            props.pop(f[1:], None)
        else:
            props[f] = True


for line in open(sys.argv[1], encoding='utf-8'):
    f = line.strip().split(';')
    if f[0] not in ('defaults', 'block', 'cp', 'unassigned'):
        continue
    a, _, b = f[1].partition('..')
    a, b = int(a, 16), int(b or a, 16)
    if f[0] == 'defaults':
        apply(defaults, f[2:])
        continue
    if f[0] == 'block':
        block = dict(defaults)
        apply(block, f[2:])
        block_range = (a, b)
        props = block
    else:
        props = dict(block if block and block_range[0] <= a <= block_range[1] else defaults)
        apply(props, f[2:])
    for c in range(a, b + 1):
        chars[c] = props

status, mapped = [DISALLOWED] * 0x110000, {}
for line in open(sys.argv[2], encoding='utf-8'):
    m = re.match(r'(# )?([0-9A-F]+)(?:\.\.([0-9A-F]+))? *(valid|deviation|disallowed_STD3_valid|>[0-9A-F ]*)', line)
    if not m:
        continue
    note, a, b, to = m.groups()
    if not note:
        to = [int(x, 16) for x in to[1:].split()]
    for c in range(int(a, 16), int(b or a, 16) + 1):
        if note:
            status[c] = VALID
        elif to == [0xFFFD]:
            status[c] = DISALLOWED
        elif not to:
            status[c] = IGNORED
        else:
            status[c], mapped[c] = MAPPED, to

blob = bytearray()


def put(v):
    while v >= 0x80:
        blob.append(v & 0x7F | 0x80)
        v >>= 7
    blob.append(v)


def put_signed(v):
    put(v << 1 if v >= 0 else -v << 1 | 1)


ranges, last = [], None
for c in range(0x110000):
    p = chars.get(c, defaults)
    script = p.get('sc', 'Zzzz')
    if script not in SCRIPTS:
        SCRIPTS.append(script)
    bidi, join = p.get('bc', 'L'), p.get('jt', 'U')
    word = (status[c] | int(p.get('ccc', 0)) << 2 | (BIDI.index(bidi) if bidi in BIDI else 15) << 10 | JOIN.index(join) << 14
            | (p.get('gc') in ('Mn', 'Mc', 'Me')) << 17 | SCRIPTS.index(script) << 18)
    if word != last:
        ranges.append((c, word))
        last = word
put(len(ranges))
at = 0
for c, word in ranges:
    put(c - at)
    put(word)
    at = c

put(len(mapped))
at = 0
for c, to in sorted(mapped.items()):
    put(c - at)
    put(len(to))
    put_signed(to[0] - c)
    for x in to[1:]:
        put(x)
    at = c

canonical = {c: [int(x, 16) for x in p['dm'].split()] for c, p in chars.items() if p.get('dt') == 'Can' and p['dm'][0] != '<' and not 0xAC00 <= c < 0xD7A4}
put(len(canonical))
at = 0
for c, to in sorted(canonical.items()):
    assert len(to) <= 2
    put(c - at)
    put(to[0] << 1 | bool(chars[c].get('Comp_Ex')))
    put(to[1] if len(to) > 1 else 0)
    at = c

(pathlib.Path(__file__).parent.parent / 'src/core/idna.dat').write_bytes(zlib.compress(bytes(blob), 9))
print(f'{len(ranges)} ranges, {len(mapped)} mapped, {len(canonical)} decomposed, {len(blob)} bytes unpacked: kUnpackedSize of idna.cc')
