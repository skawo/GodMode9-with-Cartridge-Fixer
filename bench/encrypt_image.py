#!/usr/bin/env python3
"""Chiffre une image du banc avec le faux chiffrement de bench/host/stubs.c
(CryptNcch) : la cartouche simulee devient chiffree, comme une vraie, et une
image non chiffree du meme jeu sert alors de "dump dechiffre".

    python3 -I bench/encrypt_image.py IN.3ds OUT.3ds

Memes zones que le vrai chiffrement NCCH : ExHeader, ExeFS, RomFS (pas l'en-tete
NCCH). flags[3] = 1 (chiffrement 7.x) : les fichiers ExeFS autres que icon et
banner prennent une seconde cle, ce qui demande l'en-tete ExeFS au dechiffrage.
"""
import struct
import sys

MEDIA = 0x200
EXTHDR_OFFSET, EXTHDR_SIZE = 0x200, 0x800
MASK = 0xFFFFFFFF


def keystream(o, key, pid):
    """Octet de flux a l'offset NCCH o : meme calcul que fake_keystream()."""
    x = ((o * 0x9E3779B1) ^ (key * 0x85EBCA6B) ^ (pid & MASK) ^ (pid >> 32)) & MASK
    x ^= x >> 15
    x = (x * 0x2C1B3C6D) & MASK
    x ^= x >> 12
    x = (x * 0x297A2D39) & MASK
    x ^= x >> 15
    return x & 0xFF


def u32(buf, off):
    return struct.unpack_from("<I", buf, off)[0]


def key_ranges(ncch):
    """(debut, fin, cle) des zones chiffrees d'un NCCH, offsets dans le NCCH."""
    ranges = []
    if u32(ncch, 0x180):
        ranges.append((EXTHDR_OFFSET, EXTHDR_OFFSET + EXTHDR_SIZE, 0))
    exefs0, exefs_size = u32(ncch, 0x1A0) * MEDIA, u32(ncch, 0x1A4) * MEDIA
    if exefs_size:
        ranges.append((exefs0, exefs0 + exefs_size, 0))
        if ncch[0x18B]:
            for i in range(10):
                name, off, size = struct.unpack_from("<8sII", ncch, exefs0 + 16 * i)
                name = name.rstrip(b"\0")
                if size and name not in (b"icon", b"banner"):
                    start = exefs0 + 0x200 + off
                    ranges.append((start, start + size, 1))
    romfs0, romfs_size = u32(ncch, 0x1B0) * MEDIA, u32(ncch, 0x1B4) * MEDIA
    if romfs_size:
        ranges.append((romfs0, romfs0 + romfs_size, 0))
    return ranges


def encrypt_ncch(ncch):
    ncch[0x18B] = 1                       # 7.x : seconde cle pour .code
    ncch[0x18F] &= ~0x04 & 0xFF           # plus NoCrypto
    pid = struct.unpack_from("<Q", ncch, 0x118)[0]
    ranges = key_ranges(ncch)  # lu en clair, avant tout chiffrement
    second = [(s, e) for s, e, k in ranges if k == 1]
    for start, end, key in ranges:
        if key == 1:
            continue  # chiffre avec la zone ExeFS qui le contient
        for o in range(start, min(end, len(ncch))):
            k = 1 if any(s <= o < e for s, e in second) else 0
            ncch[o] ^= keystream(o, k, pid)


def main():
    if len(sys.argv) != 3:
        print(__doc__)
        return 2
    image = bytearray(open(sys.argv[1], "rb").read())
    for i in range(8):
        off, size = struct.unpack_from("<II", image, 0x120 + 8 * i)
        if not size:
            continue
        ncch = image[off * MEDIA:(off + size) * MEDIA]
        encrypt_ncch(ncch)
        image[off * MEDIA:(off + size) * MEDIA] = ncch
    open(sys.argv[2], "wb").write(image)
    return 0


if __name__ == "__main__":
    sys.exit(main())
