#!/usr/bin/env python3
"""Neutralize 3DSX-incompatible relocations in a linked 3DS ELF.

Usage: fixrelocs.py ELF

3dsxtool turns the relocations kept by --emit-relocs into 3DSX relocations,
and loaders reject an absolute one whose target lies outside the program
image. Two kinds occur:
  * references to the game's data symbols, which live at fixed GBA
    addresses (absolute symbols from build/gba_syms.ld);
  * words the compiler folded to "symbol + large negative offset" (e.g. a
    .bss array indexed by a GBA register address).
A 3DSX is always loaded at its link address (0x00100000), so the linked
value is already final: such entries become R_ARM_NONE in place and the
word is kept as linked.
In Thumb code (none by default) 3dsxtool stops at any relocation
whose place is not word-aligned ("Unaligned relocation!"), which Thumb
branches and calls are. They are relative to the program counter, i.e.
inside the image, and need no relocation at load time either: they are
removed from the relocation sections (which shrink).
"""
import struct, sys

SHT_REL = 9
SHF_ALLOC = 2
SHN_ABS = 0xFFF1
PT_LOAD = 1
R_ARM_NONE, R_ARM_ABS32, R_ARM_TARGET1 = 0, 2, 38
# PC-relative Thumb relocations: THM_CALL, THM_PC8, THM_JUMP24, THM_JUMP19,
# THM_JUMP6, THM_JUMP11, THM_JUMP8
R_ARM_THM_PCREL = (10, 11, 30, 51, 52, 102, 103)


def main():
    path = sys.argv[1]
    data = bytearray(open(path, 'rb').read())
    if data[:4] != b'\x7fELF' or data[4] != 1 or data[5] != 1:
        sys.exit('not a 32-bit little-endian ELF')
    phoff, shoff = struct.unpack_from('<II', data, 0x1C)
    phentsize, phnum, shentsize, shnum = struct.unpack_from('<HHHH', data, 0x2A)
    loads = []
    for i in range(phnum):
        typ, off, vaddr, paddr, filesz, memsz = struct.unpack_from('<IIIIII', data, phoff + i * phentsize)
        if typ == PT_LOAD:
            loads.append((vaddr, off, filesz, memsz))
    lo = min(v for v, _, _, _ in loads)
    hi = max(v + m for v, _, _, m in loads)

    def word_at(vaddr):
        for v, off, filesz, _ in loads:
            if v <= vaddr < v + filesz:
                return struct.unpack_from('<I', data, off + vaddr - v)[0]
        return None

    sections = [struct.unpack_from('<IIIIIIIIII', data, shoff + i * shentsize) for i in range(shnum)]
    absolute = outside = thumb = 0
    for index, sh in enumerate(sections):
        typ, off, size, link, info, entsize = sh[1], sh[4], sh[5], sh[6], sh[7], sh[9] or 8
        if typ != SHT_REL or not (sections[info][2] & SHF_ALLOC):
            continue
        symtab = sections[link]
        sym_off, sym_entsize = symtab[4], symtab[9] or 16
        kept = []
        for pos in range(off, off + size, entsize):
            r_offset, r_info = struct.unpack_from('<II', data, pos)
            rtype, sym = r_info & 0xFF, r_info >> 8
            if rtype in R_ARM_THM_PCREL:
                # dropped: 3dsxtool checks the alignment of every entry,
                # R_ARM_NONE ones included
                thumb += 1
                continue
            if rtype in (R_ARM_ABS32, R_ARM_TARGET1):
                shndx, = struct.unpack_from('<H', data, sym_off + sym * sym_entsize + 14) if sym else (0,)
                value = word_at(r_offset)
                if shndx == SHN_ABS:
                    absolute += 1
                    r_info = (sym << 8) | R_ARM_NONE
                elif value is not None and not lo <= value < hi:
                    outside += 1
                    r_info = (sym << 8) | R_ARM_NONE
            kept.append((r_offset, r_info))
        # the remaining entries move to the start of the section, which
        # shrinks; the bytes after them are cleared
        for i, (r_offset, r_info) in enumerate(kept):
            struct.pack_into('<II', data, off + i * entsize, r_offset, r_info)
        data[off + len(kept) * entsize:off + size] = bytes(size - len(kept) * entsize)
        struct.pack_into('<I', data, shoff + index * shentsize + 20, len(kept) * entsize)
    open(path, 'wb').write(data)
    print('fixrelocs: removed %d relocations against absolute symbols, %d with targets '
          'outside the image, %d PC-relative Thumb ones' % (absolute, outside, thumb))


if __name__ == '__main__':
    main()
