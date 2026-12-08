#!/usr/bin/env python3
"""Fait une CIA de test a partir d'une image du banc : contenu i = partition i,
comme la CIA d'un jeu en cartouche. Contenus non chiffres (le banc n'a pas les
cles de titre), sans certificat ni ticket : ce que lit bench/../fixerref.c.

    python3 -I bench/make_cia.py IN.3ds OUT.cia [--parts 0,1]
"""
import argparse
import hashlib
import struct

MEDIA = 0x200
CIA_HEADER_SIZE = 0x2020
TMD_SIZE = 0xB04          # TitleMetaData (signature RSA-2048 comprise)
CHUNK_SIZE = 0x30
TMD_TITLE_ID = 0x18C
TMD_CONTENT_COUNT = 0x1DE


def align(value, step):
    return (value + step - 1) // step * step


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("image")
    ap.add_argument("out")
    ap.add_argument("--parts", default="0,1", help="partitions a mettre (contenus)")
    args = ap.parse_args()
    image = open(args.image, "rb").read()
    media_id = struct.unpack_from("<Q", image, 0x108)[0]
    contents = []
    for i in (int(p) for p in args.parts.split(",")):
        off, size = struct.unpack_from("<II", image, 0x120 + 8 * i)
        if size:
            contents.append((i, image[off * MEDIA:(off + size) * MEDIA]))
    tmd = bytearray(TMD_SIZE + CHUNK_SIZE * len(contents))
    tmd[0:4] = bytes([0, 1, 0, 4])
    struct.pack_into(">Q", tmd, TMD_TITLE_ID, media_id)
    struct.pack_into(">H", tmd, TMD_CONTENT_COUNT, len(contents))
    bitmap = bytearray(0x2000)
    for k, (index, data) in enumerate(contents):
        struct.pack_into(">IHHQ32s", tmd, TMD_SIZE + CHUNK_SIZE * k, k, index, 0, len(data),
                         hashlib.sha256(data).digest())
        bitmap[index // 8] |= 0x80 >> (index % 8)
    body = b"".join(d for _, d in contents)
    header = struct.pack("<IHHIIIIQ", CIA_HEADER_SIZE, 0, 0, 0, 0, len(tmd), 0, len(body)) + bytes(bitmap)
    tmd_off = align(CIA_HEADER_SIZE, 0x40)
    content_off = align(tmd_off + len(tmd), 0x40)
    out = bytearray(content_off)
    out[0:len(header)] = header
    out[tmd_off:tmd_off + len(tmd)] = tmd
    open(args.out, "wb").write(bytes(out) + body)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
