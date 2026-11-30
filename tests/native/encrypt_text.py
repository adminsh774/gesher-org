#!/usr/bin/env python3
"""Encrypts the .text of tests/native/encrypted_text_test.c's library in place.

usage: encrypt_text.py <linked.so> <out.so>

As IBM Trusteer's libtaz_full.so (issue #510): .text keeps its size and
place, and its bytes become ciphertext (xorshift64* keystream; the library's
initializer in .tsotext decrypts it). gesher_tso_params, found by its magic,
receives .text's address relative to itself, its size, the key and the
CRC-32 of the plaintext, which the initializer verifies before it copies the
plaintext back.
"""
import struct
import sys
import zlib

MAGIC = struct.pack('<Q', 0x5453454E43525950)
KEY = 0x9E3779B97F4A7C15


def keystream(n, s):
    out = bytearray()
    mask = (1 << 64) - 1
    while len(out) < n:
        s ^= s >> 12
        s = (s ^ (s << 25)) & mask
        s ^= s >> 27
        out += struct.pack('<Q', (s * 0x2545F4914F6CDD1D) & mask)
    return bytes(out[:n])


def main(src, dst):
    data = bytearray(open(src, 'rb').read())
    if data[:4] != b'\x7fELF' or data[4] != 2 or data[5] != 1:
        sys.exit('not a little-endian ELF64 file')
    e_phoff, e_shoff = struct.unpack_from('<QQ', data, 0x20)
    e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx = struct.unpack_from('<HHHHH', data, 0x36)
    sections = [struct.unpack_from('<IIQQQQIIQQ', data, e_shoff + i * e_shentsize)
                for i in range(e_shnum)]
    strtab_off = sections[e_shstrndx][4]

    def name(sh):
        end = data.index(b'\0', strtab_off + sh[0])
        return data[strtab_off + sh[0]:end].decode()

    text = [sh for sh in sections if name(sh) == '.text']
    if len(text) != 1:
        sys.exit('no single .text section')
    _, _, _, text_addr, text_off, text_size, _, _, _, _ = text[0]

    at = data.find(MAGIC)
    if at < 0 or data.find(MAGIC, at + 1) >= 0:
        sys.exit('gesher_tso_params not found exactly once')
    params_vaddr = None
    for i in range(e_phnum):
        p_type, _, p_offset, p_vaddr, _, p_filesz, _, _ = struct.unpack_from(
            '<IIQQQQQQ', data, e_phoff + i * e_phentsize)
        if p_type == 1 and p_offset <= at < p_offset + p_filesz:
            params_vaddr = p_vaddr + (at - p_offset)
    if params_vaddr is None:
        sys.exit('gesher_tso_params is in no PT_LOAD segment')

    plain = bytes(data[text_off:text_off + text_size])
    crc = zlib.crc32(plain) & 0xFFFFFFFF
    cipher = bytes(a ^ b for a, b in zip(plain, keystream(text_size, KEY)))
    data[text_off:text_off + text_size] = cipher
    struct.pack_into('<QqQQQ', data, at, struct.unpack('<Q', MAGIC)[0],
                     text_addr - params_vaddr, text_size, KEY, crc)
    open(dst, 'wb').write(data)
    print(f'encrypted .text: {text_size} bytes at {text_addr:#x}, crc32 {crc:#010x}')


if __name__ == '__main__':
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    main(sys.argv[1], sys.argv[2])
