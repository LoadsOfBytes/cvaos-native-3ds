#!/usr/bin/env python3
"""Map GBA function addresses to the port's functions by name.

Usage: gen_funcmap.py GBA_SYMBOLS PORT_NM OUT

ROM data holds pointers to GBA code (entity callbacks, state tables, ...).
The platform layer patches those words in the loaded ROM with the port's
addresses from this map and redirects any remaining jump into ROM code.
Names that are not unique on either side (static helpers with the same
name in several files) are skipped and reported.
Output lines: "<gba hex> <port hex> <name>".
"""
import sys, collections


def read_funcs(path, gba):
    funcs = collections.defaultdict(set)
    for line in open(path):
        parts = line.split()
        if len(parts) != 3 or parts[1] not in ('Tt' if gba else 'TtW'):
            continue
        addr = int(parts[0], 16)
        name = parts[2]
        if gba and not (0x08000000 <= addr < 0x0A000000 or 0x03000000 <= addr < 0x03008000):
            continue
        if name.startswith(('.', '$', '_08', '_03', '__cyg')) or name == '_start':
            continue
        funcs[name].add(addr)
    return funcs


def main():
    gba = read_funcs(sys.argv[1], True)
    port = read_funcs(sys.argv[2], False)
    out = []
    ambiguous = []
    for name, gaddrs in gba.items():
        if name not in port:
            continue
        if len(gaddrs) != 1 or len(port[name]) != 1:
            ambiguous.append(name)
            continue
        out.append((next(iter(gaddrs)), next(iter(port[name])), name))
    out.sort()
    with open(sys.argv[3], 'w', newline='\n') as f:
        for g, p, n in out:
            f.write('%08x %08x %s\n' % (g, p, n))
    missing = [n for n in gba if n not in port]
    print('function map: %d entries, %d ambiguous, %d GBA functions without a counterpart'
          % (len(out), len(ambiguous), len(missing)))
    if ambiguous:
        print('ambiguous: ' + ' '.join(sorted(ambiguous)[:40]))


if __name__ == '__main__':
    main()
