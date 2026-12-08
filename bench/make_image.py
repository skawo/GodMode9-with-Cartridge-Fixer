#!/usr/bin/env python3
"""Image NCSD (.3ds) synthetique, non chiffree, pour le banc de test du Cartridge Fixer.

Structures et zones hachees alignees sur GodMode9 : ncsd.h, ncch.h, exefs.h, romfs.h
et VerifyNcchFile (arm9/source/utils/gameutil.c). Bibliotheque standard seulement.
A lancer avec : python -I bench/make_image.py --out image.3ds --manifest image.json
"""
import argparse
import hashlib
import json
import math
import random
import struct

MEDIA_UNIT = 0x200
MASK32 = 0xFFFFFFFF
NONE = 0xFFFFFFFF  # "pas d'entree" dans les tables RomFS lvl3
HASH_SIZE = 0x20

NCSD_HEADER_SIZE = 0x200
NCSD_CINFO_END = 0x1500  # fin de card info (0x200-0x1200) + dev info (0x1200-0x1500)
NCSD_CNT0_OFFSET = 0x4000
PARTITION_ALIGN = 0x1000
MEDIA_ALIGN = 0x10000  # la taille media est arrondie, la fin est remplie en 0xFF
MEDIA_ID = 0x000400000FFF1000
CXI_TITLE_ID = 0x000400000FFF1000
CFA_TITLE_ID = 0x000400000FFF1001

NCCH_HEADER_SIZE = 0x200
EXTHDR_HASHED_SIZE = 0x400  # NCCH header annonce 0x400
EXTHDR_REGION_SIZE = 0x800  # NCCH_EXTHDR_SIZE (ncch.h:9) : exthdr + access descriptor
EXEFS_OFFSET = NCCH_HEADER_SIZE + EXTHDR_REGION_SIZE
EXEFS_HASH_UNITS = 1
ROMFS_ALIGN = 0x1000
FLAGS_NOCRYPTO = 0x04  # flags[7], NCCH_ENCRYPTED() = !(flags[7] & 4)
CONTENT_CXI = 0x03  # data + executable (NCCH_IS_CXI : flags[5] & 2)
CONTENT_MANUAL = 0x09  # data + manuel electronique

EXEFS_HEADER_SIZE = 0x200
EXEFS_MAX_FILES = 10
EXEFS_HASHES_OFFSET = 0xC0
ICON_SIZE = 0x36C0
BANNER_SIZE = 0x5000

IVFC_MAGIC = bytes([0x49, 0x56, 0x46, 0x43, 0x00, 0x00, 0x01, 0x00])
IVFC_HEADER_SIZE = 0x60  # sizeof(RomFsIvfcHeader), masterhash juste apres
IVFC_UNKNOWN0 = 0x78  # "optional info size" des vraies RomFS
BLOCK_LOG = 0xC
BLOCK_SIZE = 1 << BLOCK_LOG

LV3_HEADER_SIZE = 0x28
LV3_DIR_META_SIZE = 0x18
LV3_FILE_META_SIZE = 0x20
LV3_DATA_ALIGN = 0x10
LV3_HASH_SEED = 123456789
FILE_MIN_SIZE = 100
FILE_MAX_SIZE = 600 * 1024

MANUAL_FILES = 6
MANUAL_ROMFS_SIZE = 300 * 1024
MANUAL_FILE_MAX = 150 * 1024


def sha(data):
    return hashlib.sha256(data).digest()


def align(value, step):
    return (value + step - 1) // step * step


def pad_to(data, size, fill=0x00):
    return bytes(data) + bytes([fill]) * (size - len(data))


# --- RomFS niveau 3 (romfs.h) -------------------------------------------------

def parent_of(path):
    return path.rpartition("/")[0]


def utf16_units(name):
    raw = name.encode("utf-16-le")
    return struct.unpack("<%dH" % (len(raw) // 2), raw)


def hash_path(name, parent_offset):
    """HashLv3Path (romfs.c:71)."""
    value = parent_offset ^ LV3_HASH_SEED
    for unit in utf16_units(name):
        value = (((value >> 5) | (value << 27)) & MASK32) ^ unit
    return value


def bucket_count(n):
    """Taille des tables de hachage comme les outils de creation de RomFS."""
    if n < 3:
        return 3
    if n < 19:
        return n | 1
    while any(n % p == 0 for p in (2, 3, 5, 7, 11, 13, 17)):
        n += 1
    return n


def hash_table(entries, buckets):
    """entries : [(offset, hash)] -> (table de tete, chaine samehash par offset)."""
    table = [NONE] * buckets
    same = {}
    for offset, h in entries:
        slot = h % buckets
        same[offset] = table[slot]
        table[slot] = offset
    return table, same


def entry_offsets(names, fixed):
    """Offsets successifs d'entrees meta (nom UTF-16 complete a 4 octets)."""
    offsets, cursor = [], 0
    for name in names:
        offsets.append(cursor)
        cursor += fixed + align(2 * len(utf16_units(name)), 4)
    return offsets, cursor


def dir_list(paths):
    dirs = set()
    for path in paths:
        d = parent_of(path)
        while d:
            dirs.add(d)
            d = parent_of(d)
    return [""] + sorted(dirs, key=lambda d: (d.count("/"), d))


def siblings(items, group_key):
    """Index de l'element suivant du meme parent, sinon NONE."""
    nxt = {}
    groups = {}
    for i, item in enumerate(items):
        groups.setdefault(group_key(item), []).append(i)
    for members in groups.values():
        for a, b in zip(members, members[1:] + [None]):
            nxt[a] = b
    return nxt, groups


def pack_name(name):
    raw = name.encode("utf-16-le")
    return struct.pack("<I", len(raw)), pad_to(raw, align(len(raw), 4))


def build_lv3(paths, sizes, rng):
    """RomFS lvl3 : en-tete 0x28, tables de hachage et meta dossiers/fichiers, donnees.

    Retourne (octets, [{path, lv3_offset, size}]). rng peut etre None si toutes les tailles valent 0.
    """
    dirs = dir_list(paths)
    dir_names = [d.rpartition("/")[2] for d in dirs]
    file_names = [p.rpartition("/")[2] for p in paths]
    dir_offs, dirmeta_size = entry_offsets(dir_names, LV3_DIR_META_SIZE)
    file_offs, filemeta_size = entry_offsets(file_names, LV3_FILE_META_SIZE)
    dir_off = dict(zip(dirs, dir_offs))

    dir_next, dir_groups = siblings(dirs[1:], parent_of)  # indices decales de 1 (racine exclue)
    file_next, file_groups = siblings(paths, parent_of)

    n_dirhash, n_filehash = bucket_count(len(dirs)), bucket_count(len(paths))
    dirhash_off = LV3_HEADER_SIZE
    dirmeta_off = dirhash_off + 4 * n_dirhash
    filehash_off = dirmeta_off + dirmeta_size
    filemeta_off = filehash_off + 4 * n_filehash
    filedata_off = align(filemeta_off + filemeta_size, LV3_DATA_ALIGN)

    dir_hashes = [(o, hash_path(n, dir_off[parent_of(d)] if d else 0))
                  for o, n, d in zip(dir_offs, dir_names, dirs)]
    file_hashes = [(o, hash_path(n, dir_off[parent_of(p)]))
                   for o, n, p in zip(file_offs, file_names, paths)]
    dirtab, dirsame = hash_table(dir_hashes, n_dirhash)
    filetab, filesame = hash_table(file_hashes, n_filehash)

    out = bytearray(struct.pack(
        "<10I", LV3_HEADER_SIZE, dirhash_off, 4 * n_dirhash, dirmeta_off, dirmeta_size,
        filehash_off, 4 * n_filehash, filemeta_off, filemeta_size, filedata_off))
    out += struct.pack("<%dI" % n_dirhash, *dirtab)

    for i, d in enumerate(dirs):
        kids = [j for j in dir_groups.get(d, [])]  # indices dans dirs[1:]
        child = dir_offs[kids[0] + 1] if kids else NONE
        files = file_groups.get(d, [])
        first_file = file_offs[files[0]] if files else NONE
        if i == 0:
            sib = NONE
        else:
            nxt = dir_next[i - 1]
            sib = NONE if nxt is None else dir_offs[nxt + 1]
        parent = dir_off[parent_of(d)] if d else 0
        name_len, name = pack_name(dir_names[i])
        out += struct.pack("<5I", parent, sib, child, first_file, dirsame[dir_offs[i]]) + name_len + name

    out += struct.pack("<%dI" % n_filehash, *filetab)
    table, cursor = [], 0
    for i, path in enumerate(paths):
        data_off = align(cursor, LV3_DATA_ALIGN)
        cursor = data_off + sizes[i]
        table.append({"path": path, "lv3_offset": filedata_off + data_off, "size": sizes[i]})
        nxt = file_next[i]
        sib = NONE if nxt is None else file_offs[nxt]
        name_len, name = pack_name(file_names[i])
        out += struct.pack("<IIQQI", dir_off[parent_of(path)], sib, data_off, sizes[i],
                           filesame[file_offs[i]]) + name_len + name

    out += bytes(filedata_off - len(out))
    for entry in table:
        if entry["size"]:
            out += bytes(entry["lv3_offset"] - len(out)) + rng.randbytes(entry["size"])
    return bytes(out), table


def pick_sizes(rng, count, total, low, high):
    """Tailles log-uniformes entre low et high, ajustees pour sommer exactement a total."""
    if not count * low <= total <= count * high:
        raise SystemExit("taille cible %d impossible pour %d fichiers" % (total, count))
    sizes = [math.exp(rng.uniform(math.log(low), math.log(high))) for _ in range(count)]
    scale = total / sum(sizes)
    sizes = [min(high, max(low, int(s * scale))) for s in sizes]
    sizes[0] = low
    if count > 1:
        sizes[1] = high
    free = list(range(2, count)) or list(range(count))
    diff = total - sum(sizes)
    while diff:
        room = [i for i in free if (high - sizes[i] if diff > 0 else sizes[i] - low) > 0]
        if not room:
            raise SystemExit("impossible d'ajuster les tailles de fichiers")
        i = rng.choice(room)
        step = min(abs(diff), (high - sizes[i]) if diff > 0 else (sizes[i] - low))
        sizes[i] += step if diff > 0 else -step
        diff += -step if diff > 0 else step
    return sizes


def main_paths(count):
    def one(i):
        if i % 8 == 3:
            return "/res/g%03d.bin" % i
        if i % 8 == 5:
            return "/data/extra/h%03d.bin" % i
        return "/data/f%03d.bin" % i
    return [one(i) for i in range(count)]


def manual_paths(count):
    return ["/man/p%02d.bin" % i for i in range(count)]


def make_lv3(rng, paths, total, high):
    """Dimensionne les fichiers pour que le lvl3 fasse environ `total` octets."""
    dry, _ = build_lv3(paths, [0] * len(paths), None)
    filedata_off = struct.unpack_from("<I", dry, 0x24)[0]
    slack = LV3_DATA_ALIGN * len(paths) // 2  # remplissage d'alignement moyen entre fichiers
    sizes = pick_sizes(rng, len(paths), total - filedata_off - slack, FILE_MIN_SIZE, high)
    return build_lv3(paths, sizes, rng)


# --- RomFS IVFC (romfs.h, romfs.c) -------------------------------------------

def hash_blocks(data):
    return b"".join(sha(data[i:i + BLOCK_SIZE]) for i in range(0, len(data), BLOCK_SIZE))


def build_romfs(lv3):
    """Retourne (octets, unites relatives, plages, nb d'unites media hachees en tete)."""
    lvl3 = pad_to(lv3, align(len(lv3), BLOCK_SIZE))
    hashes2 = hash_blocks(lvl3)
    lvl2 = pad_to(hashes2, align(len(hashes2), BLOCK_SIZE))
    hashes1 = hash_blocks(lvl2)
    lvl1 = pad_to(hashes1, align(len(hashes1), BLOCK_SIZE))
    master = hash_blocks(lvl1)

    off3 = align(IVFC_HEADER_SIZE + len(master), BLOCK_SIZE)  # GetRomFsLvOffset (romfs.c:7)
    off1 = off3 + len(lvl3)
    off2 = off1 + len(lvl1)
    # offsets logiques : inutilises par GM9 (romfs.h:32), remplis comme les vraies RomFS
    logical2 = len(lvl1)
    logical3 = logical2 + len(lvl2)
    header = IVFC_MAGIC + struct.pack(
        "<I" + "QQI4x" * 3 + "II4x", len(master),
        0, len(hashes1), BLOCK_LOG, logical2, len(hashes2), BLOCK_LOG,
        logical3, len(lv3), BLOCK_LOG, IVFC_UNKNOWN0, 0)
    assert len(header) == IVFC_HEADER_SIZE

    total = off2 + len(lvl2)
    body = bytearray(total)
    body[:IVFC_HEADER_SIZE] = header
    body[IVFC_HEADER_SIZE:IVFC_HEADER_SIZE + len(master)] = master
    body[off3:off3 + len(lvl3)] = lvl3
    body[off1:off1 + len(lvl1)] = lvl1
    body[off2:off2 + len(lvl2)] = lvl2

    hash_units = align(IVFC_HEADER_SIZE + len(master), MEDIA_UNIT) // MEDIA_UNIT
    units = [("romfs_hdr", 0, 0, hash_units * MEDIA_UNIT)]
    for kind, off, data in (("l1", off1, lvl1), ("l2", off2, lvl2), ("l3", off3, lvl3)):
        units += [(kind, i, off + i * BLOCK_SIZE, BLOCK_SIZE) for i in range(len(data) // BLOCK_SIZE)]
    ranges = {
        "ivfc_header": (0, IVFC_HEADER_SIZE, None),
        "masterhash": (IVFC_HEADER_SIZE, len(master), None),
        "lvl1": (off1, len(hashes1), len(lvl1)),
        "lvl2": (off2, len(hashes2), len(lvl2)),
        "lvl3": (off3, len(lv3), len(lvl3)),
    }
    return bytes(body), units, ranges, hash_units


# --- ExeFS (exefs.h) ---------------------------------------------------------

def build_exefs(files):
    header = bytearray(EXEFS_HEADER_SIZE)
    body = bytearray()
    units = [("exefs_hdr", 0, 0, EXEFS_HEADER_SIZE)]
    for i, (name, data) in enumerate(files):
        struct.pack_into("<8sII", header, i * 16, name.encode(), len(body), len(data))
        slot = EXEFS_HASHES_OFFSET + (EXEFS_MAX_FILES - 1 - i) * HASH_SIZE  # hashes[9 - i]
        header[slot:slot + HASH_SIZE] = sha(data)
        units.append(("exefs_file", i, EXEFS_HEADER_SIZE + len(body), len(data)))
        body += pad_to(data, align(len(data), MEDIA_UNIT))
    return bytes(header + body), units


# --- NCCH (ncch.h) -----------------------------------------------------------

NCCH_FIELDS = "<4sIQHHIQ16x32s16s32sI4x8s4I3I4x3I4x32s32s"


def build_ncch(rng, *, title_id, product, content_type, exthdr, exefs, romfs):
    """exthdr : octets (0x800) ou None ; exefs, romfs : sorties de build_exefs/build_romfs ou None."""
    cursor = NCCH_HEADER_SIZE
    units = []
    exefs_off = romfs_off = 0
    if exthdr:
        cursor = EXEFS_OFFSET
        units.append(("exthdr", 0, NCCH_HEADER_SIZE, EXTHDR_HASHED_SIZE))
    if exefs:
        exefs_off = cursor
        cursor += len(exefs[0])
        units += [(k, i, exefs_off + o, s) for k, i, o, s in exefs[1]]
    romfs_off = align(cursor, ROMFS_ALIGN)
    units += [(k, i, romfs_off + o, s) for k, i, o, s in romfs[1]]
    total = romfs_off + len(romfs[0])

    buf = bytearray(total)
    buf[:0x100] = rng.randbytes(0x100)  # fausse signature (pas de verification RSA possible)
    if exthdr:
        buf[NCCH_HEADER_SIZE:NCCH_HEADER_SIZE + len(exthdr)] = exthdr
    if exefs:
        buf[exefs_off:exefs_off + len(exefs[0])] = exefs[0]
    buf[romfs_off:romfs_off + len(romfs[0])] = romfs[0]

    flags = bytes([0, 0, 0, 0, 1, content_type, 0, FLAGS_NOCRYPTO])
    exefs_fields = (exefs_off // MEDIA_UNIT, len(exefs[0]) // MEDIA_UNIT, EXEFS_HASH_UNITS) if exefs else (0, 0, 0)
    hash_units = romfs[3]
    struct.pack_into(
        NCCH_FIELDS, buf, 0x100, b"NCCH", total // MEDIA_UNIT, title_id, 0x3030, 2, 0, title_id,
        bytes(HASH_SIZE), product, sha(exthdr[:EXTHDR_HASHED_SIZE]) if exthdr else bytes(HASH_SIZE),
        EXTHDR_HASHED_SIZE if exthdr else 0, flags, 0, 0, 0, 0, *exefs_fields,
        romfs_off // MEDIA_UNIT, len(romfs[0]) // MEDIA_UNIT, hash_units,
        sha(exefs[0][:EXEFS_HASH_UNITS * MEDIA_UNIT]) if exefs else bytes(HASH_SIZE),
        sha(romfs[0][:hash_units * MEDIA_UNIT]))
    return bytes(buf), {"units": units, "exefs_off": exefs_off if exefs else None,
                        "romfs_off": romfs_off, "ranges": romfs[2]}


def build_cxi(rng, args):
    exthdr = bytearray(rng.randbytes(EXTHDR_REGION_SIZE))
    exthdr[0:8] = b"FIXTEST\0"  # jamais "Process9" : sinon GM9 saute les hachages de fichiers ExeFS
    exthdr[0xD] = 0  # .code non compresse
    files = [(".code", rng.randbytes(args.code_size)), ("icon", rng.randbytes(ICON_SIZE)),
             ("banner", rng.randbytes(BANNER_SIZE))]
    exefs = build_exefs(files)
    lv3, table = make_lv3(rng, main_paths(args.files), args.romfs_size, FILE_MAX_SIZE)
    data, info = build_ncch(rng, title_id=CXI_TITLE_ID, product=b"CTR-P-FIXT",
                            content_type=CONTENT_CXI, exthdr=bytes(exthdr),
                            exefs=exefs + (None,), romfs=build_romfs(lv3))
    info.update(files=table, type="CXI")
    return data, info


def build_cfa(rng):
    lv3, table = make_lv3(rng, manual_paths(MANUAL_FILES), MANUAL_ROMFS_SIZE, MANUAL_FILE_MAX)
    data, info = build_ncch(rng, title_id=CFA_TITLE_ID, product=b"CTR-M-FIXT",
                            content_type=CONTENT_MANUAL, exthdr=None, exefs=None,
                            romfs=build_romfs(lv3))
    info.update(files=table, type="CFA")
    return data, info


# --- NCSD (ncsd.h) -----------------------------------------------------------

def build_image(rng, parts):
    """Retourne (image, [(abs_offset, ncch)])."""
    offsets, cursor = [], NCSD_CNT0_OFFSET
    for data, _ in parts:
        offsets.append(cursor)
        cursor = align(cursor + len(data), PARTITION_ALIGN)
    media_size = align(offsets[-1] + len(parts[-1][0]), MEDIA_ALIGN)

    image = bytearray(b"\xff" * media_size)  # zones hors partition : 0xFF comme une cartouche
    image[0:0x100] = rng.randbytes(0x100)  # fausse signature
    image[NCSD_HEADER_SIZE:NCSD_CINFO_END] = rng.randbytes(NCSD_CINFO_END - NCSD_HEADER_SIZE)
    table = b"".join(struct.pack("<II", off // MEDIA_UNIT, len(d) // MEDIA_UNIT)
                     for off, (d, _) in zip(offsets, parts)).ljust(8 * 8, b"\0")
    ids = b"".join(struct.pack("<Q", struct.unpack_from("<Q", d, 0x108)[0]) for d, _ in parts).ljust(64, b"\0")
    flags = bytes([0, 0, 0, 0, 0, 0, 1, 2])  # unite media 0x200, plateforme CTR, carte
    struct.pack_into("<4sIQ8s8s64s32sI4s8s64s", image, 0x100, b"NCSD", media_size // MEDIA_UNIT,
                     MEDIA_ID, bytes(8), bytes(8), table, bytes(32), 0, bytes(4), flags, ids)
    for off, (data, _) in zip(offsets, parts):
        image[off:off + len(data)] = data
    return bytes(image), offsets


def find_holes(units, total):
    holes, pos = [], 0
    for u in sorted(units, key=lambda u: u["abs_offset"]):
        if u["abs_offset"] > pos:
            holes.append({"abs_offset": pos, "size": u["abs_offset"] - pos})
        pos = max(pos, u["abs_offset"] + u["size"])
    if pos < total:
        holes.append({"abs_offset": pos, "size": total - pos})
    return holes


def make_manifest(image, parts, offsets, args):
    units, partitions, romfs_files = [], [], []
    for p, (base, (data, info)) in enumerate(zip(offsets, parts)):
        for kind, index, rel, size in info["units"]:
            off = base + rel
            units.append({"kind": kind, "partition": p, "index": index, "abs_offset": off,
                          "size": size, "sha256": sha(image[off:off + size]).hex()})
        romfs_abs = base + info["romfs_off"]
        ranges = {}
        for name, (rel, size, aligned) in info["ranges"].items():
            ranges[name] = {"abs_offset": romfs_abs + rel, "size": size}
            if aligned:
                ranges[name].update(aligned_size=aligned, block_log=BLOCK_LOG)
        partitions.append({"index": p, "type": info["type"], "abs_offset": base, "size": len(data),
                           "romfs_abs_offset": romfs_abs, "ranges": ranges})
        if p == 0:
            lv3_abs = romfs_abs + info["ranges"]["lvl3"][0]
            romfs_files = [{"path": f["path"], "abs_offset": lv3_abs + f["lv3_offset"], "size": f["size"]}
                           for f in info["files"]]
    units.sort(key=lambda u: u["abs_offset"])
    return {"image_size": len(image), "seed": args.seed, "partitions": partitions,
            "units": units, "romfs_files": romfs_files, "holes": find_holes(units, len(image))}


def parse_args():
    ap = argparse.ArgumentParser(description="Genere une image NCSD synthetique non chiffree.")
    ap.add_argument("--out", required=True, help="image .3ds a ecrire")
    ap.add_argument("--manifest", help="manifeste JSON des unites verifiables")
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--code-size", type=int, default=1_572_000, help="taille de .code (defaut non multiple de 0x200)")
    ap.add_argument("--files", type=int, default=40, help="fichiers de la RomFS de la partition 0")
    ap.add_argument("--romfs-size", type=int, default=6 * 1024 * 1024, help="taille visee du niveau 3")
    args = ap.parse_args()
    if args.code_size <= 0 or args.files < 3:
        ap.error("--code-size > 0 et --files >= 3 requis")
    return args


def main():
    args = parse_args()
    rng = random.Random(args.seed)
    parts = [build_cxi(rng, args), build_cfa(rng)]
    image, offsets = build_image(rng, parts)
    with open(args.out, "wb") as f:
        f.write(image)
    if args.manifest:
        with open(args.manifest, "w", encoding="utf-8") as f:
            json.dump(make_manifest(image, parts, offsets, args), f, indent=1)
    print("%s : %d octets, %d partitions" % (args.out, len(image), len(parts)))


if __name__ == "__main__":
    main()
