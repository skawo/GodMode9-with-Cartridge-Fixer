#!/usr/bin/env python3
"""Verifie une image NCSD non chiffree comme VerifyNcchFile (gameutil.c:1158), sans manifeste.

Contrairement a GM9 (qui s'arrete a la premiere erreur), toutes les unites fausses sont listees.
Code de sortie 0 si tout est bon, 1 sinon (unite fausse, structure invalide, ou ecart avec --compare).
A lancer avec : python -I bench/check_image.py image.3ds [--compare autre.3ds] [--json]
"""
import argparse
import hashlib
import json
import struct
import sys

MEDIA_UNIT = 0x200
HASH_SIZE = 0x20
NCSD_MAGIC_OFFSET = 0x100
NCSD_TABLE_OFFSET = 0x120
NCCH_EXTHDR_OFFSET = 0x200
EXTHDR_HASHED_SIZE = 0x400
EXEFS_HEADER_SIZE = 0x200
EXEFS_HASHES_OFFSET = 0xC0
EXEFS_MAX_FILES = 10
IVFC_MAGIC = bytes([0x49, 0x56, 0x46, 0x43, 0x00, 0x00, 0x01, 0x00])
IVFC_HEADER_SIZE = 0x60
LV3_HEADER_SIZE = 0x28
COMPARE_CHUNK = 0x1000
NCCH_FMT = "<4sIQHHIQ16x32s16s32sI4x8s4I3I4x3I4x32s32s"  # a partir de 0x100


def sha(data):
    return hashlib.sha256(data).digest()


def align(value, step):
    return (value + step - 1) // step * step


class Report:
    def __init__(self):
        self.units = []   # toutes les unites verifiees
        self.errors = []  # erreurs de structure (partition ou image inutilisable)

    def unit(self, kind, part, index, offset, size, expected, actual, note=""):
        self.units.append({"kind": kind, "partition": part, "index": index, "abs_offset": offset,
                           "size": size, "expected": expected.hex() if expected else None,
                           "actual": actual.hex(), "ok": expected == actual, "note": note})

    def error(self, part, msg):
        self.errors.append({"partition": part, "message": msg})

    def bad(self):
        return [u for u in self.units if not u["ok"]]


# --- NCSD / NCCH / ExeFS / IVFC : memes controles que GM9 ----------------------

def parse_ncsd(img):
    """ValidateNcsdHeader (ncsd.c:6). Retourne la liste (index, offset, taille) ou un message."""
    if len(img) < 0x200 or img[0x100:0x104] != b"NCSD":
        return "magic NCSD absent"
    size, media_id = struct.unpack_from("<IQ", img, 0x104)
    if any(img[0x110:0x118]) or not media_id:
        return "type de FS non nul ou media id nul (image NAND ?)"
    parts, end = [], 0
    for i in range(8):
        off, units = struct.unpack_from("<II", img, NCSD_TABLE_OFFSET + 8 * i)
        if not units:
            if i == 0:
                return "partition 0 vide"
            continue
        if off < end:
            return "partitions qui se chevauchent"
        end = off + units
        parts.append((i, off * MEDIA_UNIT, units * MEDIA_UNIT))
    if end > size:
        return "partitions au-dela de la taille media"
    return parts


def parse_ncch(img, base):
    """ValidateNcchHeader (ncch.c:10). Retourne (dict, None) ou (None, message)."""
    if len(img) < base + 0x200:
        return None, "en-tete NCCH hors de l'image"
    f = struct.unpack_from(NCCH_FMT, img, base + 0x100)
    keys = ["magic", "size", "pid", "maker", "version", "seed", "prog", "hash_logo", "product",
            "hash_exthdr", "size_exthdr", "flags", "off_plain", "size_plain", "off_logo", "size_logo",
            "off_exefs", "size_exefs", "hash_units_exefs", "off_romfs", "size_romfs",
            "hash_units_romfs", "hash_exefs", "hash_romfs"]
    n = dict(zip(keys, f))
    if n["magic"] != b"NCCH":
        return None, "magic NCCH absent"
    units = (NCCH_EXTHDR_OFFSET + n["size_exthdr"]) // MEDIA_UNIT
    for off, size in (("off_plain", "size_plain"), ("off_exefs", "size_exefs"), ("off_romfs", "size_romfs")):
        if n[size]:
            if n[off] < units:
                return None, "region %s chevauche la precedente" % off
            units = n[off] + n[size]
    if units > n["size"]:
        return None, "regions au-dela de la taille NCCH"
    return n, None


def validate_exefs(hdr, size):
    """ValidateExeFsHeader (exefs.c:4). Retourne (fichiers, None) ou (None, message)."""
    files, data_size = [], 0
    for i in range(EXEFS_MAX_FILES):
        name, off, fsize = struct.unpack_from("<8sII", hdr, i * 16)
        slot = EXEFS_HASHES_OFFSET + (EXEFS_MAX_FILES - 1 - i) * HASH_SIZE
        digest = hdr[slot:slot + HASH_SIZE]
        if fsize == 0:
            continue
        if name[0] == 0 or off % MEDIA_UNIT or off < data_size or not any(digest) or fsize >= 0xFFFFFE00:
            return None, "en-tete ExeFS invalide (fichier %d)" % i
        data_size = off + align(fsize, MEDIA_UNIT)
        files.append((i, name.rstrip(b"\0").decode("ascii", "replace"), off, fsize, digest))
    if size and data_size > size - EXEFS_HEADER_SIZE:
        return None, "donnees ExeFS au-dela de la taille annoncee"
    return (files, None) if files else (None, "ExeFS sans fichier")


def parse_ivfc(img, off, max_size):
    """ValidateRomFsHeader (romfs.c:21). Retourne (dict, None) ou (None, message)."""
    raw = img[off:off + IVFC_HEADER_SIZE]
    if len(raw) < IVFC_HEADER_SIZE or raw[:8] != IVFC_MAGIC:
        return None, "magic IVFC absent"
    master, = struct.unpack_from("<I", raw, 8)
    lv = {}
    for k, pos in ((1, 0x0C), (2, 0x24), (3, 0x3C)):
        _, size, log = struct.unpack_from("<QQI", raw, pos)
        lv[k] = (size, log)
    if not all(1 <= lv[k][1] < 32 for k in lv):
        return None, "taille de bloc IVFC aberrante"
    if ((master // 0x20) << lv[1][1]) < lv[1][0] or ((lv[1][0] // 0x20) << lv[2][1]) < lv[2][0] \
            or ((lv[2][0] // 0x20) << lv[3][1]) < lv[3][0]:
        return None, "tailles de niveaux IVFC incoherentes"
    # GetRomFsLvOffset (romfs.c:7)
    aligned = {k: align(lv[k][0], 1 << lv[k][1]) for k in lv}
    o3 = align(IVFC_HEADER_SIZE + master, 1 << lv[3][1])
    o1 = o3 + aligned[3]
    o2 = o1 + aligned[1]
    end = o2 + aligned[2]
    if max_size and max_size < end:
        return None, "RomFS plus petite que ses niveaux IVFC"
    return {"master": master, "lv": lv, "aligned": aligned, "off": {1: o1, 2: o2, 3: o3}}, None


# --- verification --------------------------------------------------------------

def check_blocks(rep, img, part, kind, level, hashes, parent_bad, parent_name, parent_log):
    """Compare chaque bloc au hash lu dans le niveau superieur (tel qu'ecrit dans l'image)."""
    start, size, log = level
    block = 1 << log
    data = img[start:start + size]
    bad_now = set()
    for i in range(size >> log):
        chunk = data[i * block:(i + 1) * block]
        expected = hashes[i * HASH_SIZE:(i + 1) * HASH_SIZE] or None
        note = "lecture courte (image tronquee)" if len(chunk) != block else ""
        rep.unit(kind, part, i, start + i * block, block, expected, sha(chunk), note)
        unit = rep.units[-1]
        if not unit["ok"]:
            bad_now.add(i)
            parent = (i * HASH_SIZE) >> parent_log  # bloc du niveau superieur qui contient ce hash
            if parent in parent_bad:
                unit["note"] = "hash attendu lu dans %s[%d], lui-meme faux : cause possible" % (parent_name, parent)
    return bad_now


def check_romfs(rep, img, part, base, ncch):
    off = base + ncch["off_romfs"] * MEDIA_UNIT
    size = ncch["size_romfs"] * MEDIA_UNIT
    n = ncch["hash_units_romfs"] * MEDIA_UNIT
    head = img[off:off + n]
    rep.unit("romfs_hdr", part, 0, off, n, ncch["hash_romfs"], sha(head), "" if len(head) == n else "lecture courte")
    ivfc, err = parse_ivfc(img, off, size)
    if err:
        rep.error(part, "RomFS : " + err)
        return
    master = img[off + IVFC_HEADER_SIZE:off + IVFC_HEADER_SIZE + ivfc["master"]]
    hdr_bad = {0} if not rep.units[-1]["ok"] else set()
    levels = {k: (off + ivfc["off"][k], ivfc["aligned"][k], ivfc["lv"][k][1]) for k in (1, 2, 3)}
    data = {k: img[levels[k][0]:levels[k][0] + levels[k][1]] for k in levels}
    log = {k: levels[k][2] for k in levels}
    # le masterhash est dans l'unite romfs_hdr (bloc 0 fictif)
    bad1 = check_blocks(rep, img, part, "l1", levels[1], master, hdr_bad, "romfs_hdr", 63)
    bad2 = check_blocks(rep, img, part, "l2", levels[2], data[1], bad1, "l1", log[1])
    check_blocks(rep, img, part, "l3", levels[3], data[2], bad2, "l2", log[2])


def check_partition(rep, img, part, base, length):
    ncch, err = parse_ncch(img, base)
    if err:
        rep.error(part, "NCCH : " + err)
        return
    if ncch["size"] * MEDIA_UNIT > length or base + ncch["size"] * MEDIA_UNIT > len(img):
        rep.error(part, "NCCH plus grand que sa partition ou que l'image")
        return
    if not ncch["flags"][7] & 0x04:
        rep.error(part, "NCCH chiffre : non gere par ce banc")
        return
    exthdr = None
    if ncch["size_exthdr"]:
        o = base + NCCH_EXTHDR_OFFSET
        exthdr = img[o:o + EXTHDR_HASHED_SIZE]
        rep.unit("exthdr", part, 0, o, EXTHDR_HASHED_SIZE, ncch["hash_exthdr"], sha(exthdr))
    if ncch["size_exefs"]:
        check_exefs(rep, img, part, base, ncch, exthdr)
    if ncch["size_romfs"]:
        check_romfs(rep, img, part, base, ncch)


def check_exefs(rep, img, part, base, ncch, exthdr):
    off = base + ncch["off_exefs"] * MEDIA_UNIT
    n = ncch["hash_units_exefs"] * MEDIA_UNIT
    rep.unit("exefs_hdr", part, 0, off, n, ncch["hash_exefs"], sha(img[off:off + n]))
    files, err = validate_exefs(img[off:off + EXEFS_HEADER_SIZE], ncch["size_exefs"] * MEDIA_UNIT)
    if err:
        rep.error(part, err)
        return
    if exthdr is None or exthdr[:8] == b"Process9":
        return  # GM9 saute les hachages de fichiers (gameutil.c:1269)
    for i, _, foff, fsize, digest in files:
        start = off + EXEFS_HEADER_SIZE + foff
        rep.unit("exefs_file", part, i, start, fsize, digest, sha(img[start:start + fsize]))


def verify(img):
    rep = Report()
    parts = parse_ncsd(img)
    if isinstance(parts, str):
        rep.error(None, "NCSD : " + parts)
        return rep
    for index, base, length in parts:
        check_partition(rep, img, index, base, length)
    return rep


# --- comparaison de deux images --------------------------------------------------

def diff_ranges(a, b):
    """Plages [debut, fin) d'octets differents ; la queue en trop d'une image compte comme differente."""
    ranges, start = [], None
    common = min(len(a), len(b))
    for pos in range(0, common, COMPARE_CHUNK):
        end = min(pos + COMPARE_CHUNK, common)
        if a[pos:end] == b[pos:end]:
            continue
        for i in range(pos, end):
            if a[i] != b[i]:
                if start is None:
                    start = i
            elif start is not None:
                ranges.append([start, i])
                start = None
    if start is not None:
        ranges.append([start, common])
    if len(a) != len(b):
        ranges.append([common, max(len(a), len(b))])
    merged = []
    for r in ranges:
        if merged and merged[-1][1] == r[0]:
            merged[-1][1] = r[1]
        else:
            merged.append(r)
    return merged


def units_hit(units, start, end):
    return ["%s[%d]/p%d" % (u["kind"], u["index"], u["partition"]) for u in units
            if u["abs_offset"] < end and start < u["abs_offset"] + u["size"]]


# --- sortie ----------------------------------------------------------------------

def print_report(rep, img_len):
    kinds = {}
    for u in rep.units:
        kinds[u["kind"]] = kinds.get(u["kind"], 0) + 1
    print("%d octets, %d unites verifiees (%s)" % (
        img_len, len(rep.units), ", ".join("%s=%d" % kv for kv in sorted(kinds.items()))))
    for e in rep.errors:
        print("ERREUR STRUCTURE partition=%s : %s" % (e["partition"], e["message"]))
    for u in rep.bad():
        print("FAUX %-10s partition=%d index=%d abs_offset=0x%X taille=0x%X attendu=%s obtenu=%s%s" % (
            u["kind"], u["partition"], u["index"], u["abs_offset"], u["size"],
            u["expected"], u["actual"], ("  [" + u["note"] + "]") if u["note"] else ""))
    print("%d unite(s) fausse(s), %d erreur(s) de structure" % (len(rep.bad()), len(rep.errors)))


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("image")
    ap.add_argument("--compare", metavar="AUTRE", help="liste aussi les plages d'octets differentes avec cette image")
    ap.add_argument("--json", action="store_true", help="sortie JSON (unites fausses, erreurs, plages)")
    args = ap.parse_args()
    with open(args.image, "rb") as f:
        img = f.read()
    rep = verify(img)
    ranges = None
    if args.compare:
        with open(args.compare, "rb") as f:
            ranges = diff_ranges(img, f.read())
    if args.json:
        out = {"bad": rep.bad(), "errors": rep.errors, "units_checked": len(rep.units)}
        if ranges is not None:
            out["diff"] = [{"start": s, "end": e, "units": units_hit(rep.units, s, e)} for s, e in ranges]
        print(json.dumps(out, indent=1))
    else:
        print_report(rep, len(img))
        for s, e in ranges or []:
            print("DIFF 0x%X-0x%X (%d octets) touche : %s" % (s, e, e - s, ", ".join(units_hit(rep.units, s, e)) or "aucune unite (trou)"))
        if ranges is not None:
            print("%d plage(s) differente(s)" % len(ranges))
    return 1 if (rep.bad() or rep.errors or ranges) else 0


if __name__ == "__main__":
    sys.exit(main())
