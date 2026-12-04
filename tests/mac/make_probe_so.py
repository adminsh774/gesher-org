#!/usr/bin/env python3
"""Emits a minimal arm64 ELF shared object for the macOS loader probe.

No Android toolchain exists on the hosted runners, so the probe library
is assembled here byte by byte: one RX PT_LOAD (headers + code), one RW
PT_LOAD (.data + .tdata), PT_TLS, PT_DYNAMIC with DT_RELA covering an
IRELATIVE ifunc, a TLSDESC pair, and a RELATIVE init-array entry.

Exports:
  gesher_probe_add(a, b)      -> a + b
  gesher_probe_tls_bump()     -> ++counter (a __thread int starting at 7)
  gesher_probe_ifunc()        -> 42 (via IRELATIVE)
  gesher_probe_init_flag      -> int, set to 99 by the init array
  gesher_probe_ifunc_tls()    -> the counter value its resolver read via
                                 tpidr_el0 at resolve time (7); proves the
                                 TP rewrite happens before IFUNC resolution
  gesher_probe_data_word()    -> 0xD53BD041, a literal-pool word whose
                                 bytes match `mrs x1, tpidr_el0`; $d
                                 mapping symbols in .symtab mark it as
                                 data, so the TP scan must leave it alone
"""
import struct
import sys

PAGE = 0x1000
RX_VADDR = 0x0
RW_VADDR = 0x2000  # two pages up: RX span is < 0x2000

# --- code -----------------------------------------------------------------
# gesher_probe_add: add w0, w0, w1; ret
ADD = struct.pack("<II", 0x0B010000, 0xD65F03C0)
# ifunc target: mov w0, #42; ret
IFUNC_TARGET = struct.pack("<II", 0x52800540, 0xD65F03C0)
# ifunc resolver: adrp x0, target; add x0, x0, :lo12:target; ret
# (patched below once addresses are known)
RESOLVER = b"\x00" * 12
# init: adrp x0, flag; add x0, x0, :lo12:flag; mov w1, #99; str w1, [x0]; ret
INIT = b"\x00" * 20
# tls bump (TLSDESC sequence for `counter`):
#   str  x30, [sp, #-16]!   (the blr below clobbers the link register;
#                            without this save the final ret returns to
#                            the mrs site and the sequence loops forever)
#   adrp x0, :tlsdesc:counter
#   ldr  x1, [x0, :tlsdesc_lo12:counter]
#   add  x0, x0, :tlsdesc_lo12:counter
#   blr  x1
#   mrs  x1, tpidr_el0
#   add  x0, x0, x1
#   ldr  w1, [x0]
#   add  w1, w1, #1
#   str  w1, [x0]
#   mov  w0, w1
#   ldr  x30, [sp], #16
#   ret
TLS_BUMP = b"\x00" * 52
# msr roundtrip: mrs x0, tpidr_el0; msr tpidr_el0, x0; mrs x1, tpidr_el0;
# cmp x0, x1; cset w0, eq; ret  -> 1 when both sites see the same TP
MSR_ROUNDTRIP = struct.pack(
    "<IIIIII",
    0xD53BD040,  # mrs x0, tpidr_el0
    0xD51BD040,  # msr tpidr_el0, x0
    0xD53BD041,  # mrs x1, tpidr_el0
    0xEB01001F,  # cmp x0, x1
    0x1A9F17E0,  # cset w0, eq
    0xD65F03C0,  # ret
)

# ifunc_tls target: adrp x0, seen; ldr w0, [x0, :lo12:seen]; ret
IFUNC_TLS_TARGET = b"\x00" * 12
# ifunc_tls resolver: read counter via TLSDESC + mrs tpidr_el0 (the site
# that must already be rewritten when resolvers run), store it to `seen`,
# return the target address. x30 is saved around the blr: the TLSDESC
# call clobbers the link register, and without the save the final ret
# returns to the mrs site, looping resolver -> stub -> resolver forever
# (probe 147's spin).
#   str x30, [sp, #-16]!
#   adrp x0, :tlsdesc:counter; ldr x1, [x0, :tlsdesc_lo12:counter]
#   add x0, x0, :tlsdesc_lo12:counter; blr x1
#   mrs x1, tpidr_el0; add x0, x0, x1; ldr w0, [x0]
#   adrp x1, seen; add x1, x1, :lo12:seen; str w0, [x1]
#   adrp x0, target; add x0, x0, :lo12:target
#   ldr x30, [sp], #16; ret
IFUNC_TLS_RESOLVER = b"\x00" * 60

# data word: ldr w0, [pc, #8]; ret; .word 0xd53bd041 (mrs x1, tpidr_el0
# encoding as a literal; $d mapping symbols mark the literal as data)
DATA_WORD = struct.pack("<III", 0x18000040, 0xD65F03C0, 0xD53BD041)


def adrp(rd, pc, target):
    imm = ((target & ~0xFFF) - (pc & ~0xFFF)) >> 12
    immlo = imm & 3
    immhi = (imm >> 2) & 0x7FFFF
    return 0x90000000 | (immlo << 29) | (immhi << 5) | rd


def add_imm(rd, rn, imm12):
    return 0x91000000 | (imm12 << 10) | (rn << 5) | rd


def ldr_imm(rt, rn, imm12_scaled8):
    return 0xF9400000 | (imm12_scaled8 << 10) | (rn << 5) | rt


def main():
    out_path = sys.argv[1]

    # Layout inside the RX page: ehdr(64) + phdrs(4*56=224) at 0,
    # then code, then dynsym/strtab/hash/rela/dynamic/tlsdesc slot.
    code_off = 0x200
    add_addr = code_off
    ifunc_target_addr = add_addr + len(ADD)
    resolver_addr = ifunc_target_addr + len(IFUNC_TARGET)
    init_addr = resolver_addr + len(RESOLVER)
    tls_bump_addr = init_addr + len(INIT)
    msr_addr = tls_bump_addr + len(TLS_BUMP)
    ifunc_tls_target_addr = msr_addr + len(MSR_ROUNDTRIP)
    ifunc_tls_resolver_addr = ifunc_tls_target_addr + len(IFUNC_TLS_TARGET)
    data_word_addr = ifunc_tls_resolver_addr + len(IFUNC_TLS_RESOLVER)
    literal_addr = data_word_addr + 8
    code_end = data_word_addr + len(DATA_WORD)

    dynsym_off = (code_end + 7) & ~7
    # symbols: 0 null, 1 add, 2 tls_bump, 3 ifunc, 4 counter(TLS), 5 flag,
    # 6 msr_roundtrip, 7 ifunc_tls, 8 ifunc_tls_seen, 9 data_word
    strtab_off = dynsym_off + 10 * 24
    strtab = b"\x00gesher_probe_add\x00gesher_probe_tls_bump\x00gesher_probe_ifunc\x00counter\x00gesher_probe_init_flag\x00gesher_probe_msr_roundtrip\x00gesher_probe_ifunc_tls\x00gesher_probe_ifunc_tls_seen\x00gesher_probe_data_word\x00"
    name_off = {}
    pos = 1
    for name in (b"gesher_probe_add", b"gesher_probe_tls_bump", b"gesher_probe_ifunc",
                 b"counter", b"gesher_probe_init_flag", b"gesher_probe_msr_roundtrip",
                 b"gesher_probe_ifunc_tls", b"gesher_probe_ifunc_tls_seen",
                 b"gesher_probe_data_word"):
        name_off[name] = pos
        pos += len(name) + 1

    hash_off = (strtab_off + len(strtab) + 3) & ~3
    # SysV hash: nbucket=1, nchain=10, bucket[0]=9, chain links 9->8->...->1->0
    sysv_hash = struct.pack("<II", 1, 10) + struct.pack("<I", 9) + struct.pack(
        "<10I", 0, 0, 1, 2, 3, 4, 5, 6, 7, 8)

    rela_off = (hash_off + len(sysv_hash) + 7) & ~7
    tlsdesc_off = rela_off + 4 * 24
    init_array_off = tlsdesc_off + 16
    ifunc_got_off = init_array_off + 8
    ifunc_tls_got_off = ifunc_got_off + 8
    dynamic_off = ifunc_tls_got_off + 8

    # RW page: .data flag at RW_VADDR, .tdata counter right after (TLS
    # module image starts at RW_VADDR+8; PT_TLS p_vaddr points there).
    flag_addr = RW_VADDR
    counter_addr = RW_VADDR + 8
    seen_addr = RW_VADDR + 12

    # Patch code now that addresses are known.
    resolver = struct.pack(
        "<III",
        adrp(0, resolver_addr, ifunc_target_addr),
        add_imm(0, 0, ifunc_target_addr & 0xFFF),
        0xD65F03C0,
    )
    init = struct.pack(
        "<IIIII",
        adrp(0, init_addr, flag_addr),
        add_imm(0, 0, flag_addr & 0xFFF),
        0x52800C61,  # mov w1, #99
        0xB9000001,  # str w1, [x0]
        0xD65F03C0,
    )
    tls_bump = struct.pack(
        "<13I",
        0xF81F0FFE,  # str x30, [sp, #-16]!
        adrp(0, tls_bump_addr + 4, tlsdesc_off),
        ldr_imm(1, 0, (tlsdesc_off & 0xFFF) >> 3),
        add_imm(0, 0, tlsdesc_off & 0xFFF),
        0xD63F0020,  # blr x1
        0xD53BD041,  # mrs x1, tpidr_el0 (x0 holds the TLSDESC offset)
        0x8B010000,  # add x0, x0, x1
        0xB9400001,  # ldr w1, [x0]
        0x11000421,  # add w1, w1, #1
        0xB9000001,  # str w1, [x0]
        0x2A0103E0,  # mov w0, w1
        0xF84107FE,  # ldr x30, [sp], #16
        0xD65F03C0,
    )

    # ldr w0, [x0, #12]: 32-bit unsigned offset, scaled by 4
    ifunc_tls_target = struct.pack(
        "<III",
        adrp(0, ifunc_tls_target_addr, seen_addr),
        0xB9400000 | (((seen_addr & 0xFFF) >> 2) << 10),
        0xD65F03C0,
    )
    ifunc_tls_resolver = struct.pack(
        "<15I",
        0xF81F0FFE,  # str x30, [sp, #-16]!
        adrp(0, ifunc_tls_resolver_addr + 4, tlsdesc_off),
        ldr_imm(1, 0, (tlsdesc_off & 0xFFF) >> 3),
        add_imm(0, 0, tlsdesc_off & 0xFFF),
        0xD63F0020,  # blr x1
        0xD53BD041,  # mrs x1, tpidr_el0 (x0 holds the TLSDESC offset)
        0x8B010000,  # add x0, x0, x1
        0xB9400000,  # ldr w0, [x0]
        adrp(1, ifunc_tls_resolver_addr + 32, seen_addr),
        add_imm(1, 1, seen_addr & 0xFFF),
        0xB9000020,  # str w0, [x1]
        adrp(0, ifunc_tls_resolver_addr + 44, ifunc_tls_target_addr),
        add_imm(0, 0, ifunc_tls_target_addr & 0xFFF),
        0xF84107FE,  # ldr x30, [sp], #16
        0xD65F03C0,
    )

    # Symbols: (name, info, other, shndx, value, size)
    def sym(name, bind, typ, shndx, value, size):
        return struct.pack("<IBBHQQ", name_off.get(name, 0), (bind << 4) | typ, 0,
                           shndx, value, size)

    # STT_GNU_IFUNC: st_value is the resolver address (gABI convention;
    # gcc emits the resolver there). The IRELATIVE addends below already
    # point at the resolvers; Lookup/SymbolAddress calls st_value, so a
    # target-valued st_value returns 42 as an address (probe 160, elf 138).
    dynsym = b"".join([
        struct.pack("<IBBHQQ", 0, 0, 0, 0, 0, 0),
        sym(b"gesher_probe_add", 1, 2, 1, add_addr, len(ADD)),
        sym(b"gesher_probe_tls_bump", 1, 2, 1, tls_bump_addr, len(TLS_BUMP)),
        sym(b"gesher_probe_ifunc", 1, 10, 1, resolver_addr, len(RESOLVER)),
        sym(b"counter", 1, 6, 1, 0, 4),  # TLS: st_value = offset in module
        sym(b"gesher_probe_init_flag", 1, 1, 1, flag_addr, 4),
        sym(b"gesher_probe_msr_roundtrip", 1, 2, 1, msr_addr, len(MSR_ROUNDTRIP)),
        sym(b"gesher_probe_ifunc_tls", 1, 10, 1, ifunc_tls_resolver_addr, len(IFUNC_TLS_RESOLVER)),
        sym(b"gesher_probe_ifunc_tls_seen", 1, 1, 1, seen_addr, 4),
        sym(b"gesher_probe_data_word", 1, 2, 1, data_word_addr, len(DATA_WORD)),
    ])

    # Relocations: IRELATIVE (ifunc GOT), TLSDESC (counter), RELATIVE (init array)
    def rela(off, sym_index, typ, addend):
        return struct.pack("<QQq", off, (sym_index << 32) | typ, addend)

    relas = b"".join([
        rela(tlsdesc_off, 4, 1031, 0),                    # R_AARCH64_TLSDESC counter
        rela(ifunc_got_off, 0, 1032, resolver_addr),      # R_AARCH64_IRELATIVE
        rela(ifunc_tls_got_off, 0, 1032, ifunc_tls_resolver_addr),
        rela(init_array_off, 0, 1027, init_addr),         # R_AARCH64_RELATIVE
    ])

    dynamic_entries = [
        (4, hash_off),            # DT_HASH
        (5, strtab_off),          # DT_STRTAB
        (6, dynsym_off),          # DT_SYMTAB
        (10, len(strtab)),        # DT_STRSZ
        (11, 24),                 # DT_SYMENT
        (7, rela_off),            # DT_RELA
        (8, len(relas)),          # DT_RELASZ
        (9, 24),                  # DT_RELAENT
        (25, init_array_off),     # DT_INIT_ARRAY
        (27, 8),                  # DT_INIT_ARRAYSZ
        (14, 0),                  # DT_SONAME (offset 0 -> empty; replaced below)
        (0, 0),                   # DT_NULL
    ]
    # DT_SONAME points at "libprobe.so": append to strtab copy used here.
    soname_off = len(strtab)
    strtab_full = strtab + b"libprobe.so\x00"
    dynamic_entries[10] = (14, soname_off)
    dynamic = b"".join(struct.pack("<qQ", tag, val) for tag, val in dynamic_entries)

    rx_filesz = dynamic_off + len(dynamic)
    assert rx_filesz < RW_VADDR, rx_filesz

    # .symtab with $x/$d mapping symbols (sections live past the loaded
    # segments; only the loader's mapping-symbol scan reads them):
    # $x at code start, $d at the literal, $x right after it.
    sym_strtab = b"\x00$x\x00$d\x00"
    shoff = (RW_VADDR + 16 + 7) & ~7
    symtab_off = shoff + 3 * 64
    sym_strtab_off = symtab_off + 4 * 24

    def map_sym(name_off, value):
        return struct.pack("<IBBHQQ", name_off, 0, 0, 1, value, 0)

    symtab = b"".join([
        struct.pack("<IBBHQQ", 0, 0, 0, 0, 0, 0),
        map_sym(1, code_off),        # $x
        map_sym(4, literal_addr),    # $d
        map_sym(1, literal_addr + 4),  # $x
    ])

    def shdr(typ, off, size, link, info, align, entsize):
        return struct.pack("<IIQQQQIIQQ", 0, typ, 0, 0, off, size, link, info,
                           align, entsize)

    shdrs = b"".join([
        b"\x00" * 64,
        shdr(2, symtab_off, len(symtab), 2, 4, 8, 24),        # .symtab
        shdr(3, sym_strtab_off, len(sym_strtab), 0, 0, 1, 0),  # .strtab
    ])

    ehdr = struct.pack(
        "<16sHHIQQQIHHHHHH",
        b"\x7fELF\x02\x01\x01\x00" + b"\x00" * 8,
        3,      # ET_DYN
        183,    # EM_AARCH64
        1,      # EV_CURRENT
        0,      # e_entry
        64,     # e_phoff
        shoff,  # e_shoff
        0,      # e_flags
        64,     # e_ehsize
        56,     # e_phentsize
        4,      # e_phnum
        64,     # e_shentsize
        3,      # e_shnum
        0,      # e_shstrndx
    )

    def phdr(typ, flags, off, vaddr, filesz, memsz, align):
        return struct.pack("<IIQQQQQQ", typ, flags, off, vaddr, vaddr, filesz, memsz, align)

    phdrs = b"".join([
        phdr(1, 5, 0, RX_VADDR, rx_filesz, rx_filesz, PAGE),          # PT_LOAD R+X
        phdr(1, 6, RW_VADDR, RW_VADDR, 16, 16, PAGE),                 # PT_LOAD R+W
        phdr(7, 4, RW_VADDR + 8, counter_addr, 4, 4, 8),              # PT_TLS
        phdr(2, 6, dynamic_off, dynamic_off, len(dynamic), len(dynamic), 8),  # PT_DYNAMIC
    ])

    image = bytearray(sym_strtab_off + len(sym_strtab))
    image[0:len(ehdr)] = ehdr
    image[64:64 + len(phdrs)] = phdrs
    image[add_addr:add_addr + len(ADD)] = ADD
    image[ifunc_target_addr:ifunc_target_addr + len(IFUNC_TARGET)] = IFUNC_TARGET
    image[resolver_addr:resolver_addr + 12] = resolver
    image[init_addr:init_addr + 20] = init
    image[tls_bump_addr:tls_bump_addr + len(tls_bump)] = tls_bump
    image[msr_addr:msr_addr + len(MSR_ROUNDTRIP)] = MSR_ROUNDTRIP
    image[ifunc_tls_target_addr:ifunc_tls_target_addr + 12] = ifunc_tls_target
    image[ifunc_tls_resolver_addr:ifunc_tls_resolver_addr + len(ifunc_tls_resolver)] = ifunc_tls_resolver
    image[data_word_addr:data_word_addr + len(DATA_WORD)] = DATA_WORD
    image[shoff:shoff + len(shdrs)] = shdrs
    image[symtab_off:symtab_off + len(symtab)] = symtab
    image[sym_strtab_off:sym_strtab_off + len(sym_strtab)] = sym_strtab
    image[dynsym_off:dynsym_off + len(dynsym)] = dynsym
    image[strtab_off:strtab_off + len(strtab_full)] = strtab_full
    image[hash_off:hash_off + len(sysv_hash)] = sysv_hash
    image[rela_off:rela_off + len(relas)] = relas
    image[dynamic_off:dynamic_off + len(dynamic)] = dynamic
    struct.pack_into("<i", image, flag_addr, 0)
    struct.pack_into("<i", image, counter_addr, 7)
    struct.pack_into("<i", image, seen_addr, -1)

    with open(out_path, "wb") as f:
        f.write(image)
    print(f"wrote {out_path}: {len(image)} bytes")


if __name__ == "__main__":
    main()
