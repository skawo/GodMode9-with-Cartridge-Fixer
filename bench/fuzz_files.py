#!/usr/bin/env python3
"""Entrees abimees au hasard pour chaque fichier que lit le fixer : fixer.cfg,
resume.txt, bad.txt, rescue.map, .crh, .cia, .3ds source et en-tetes NCSD/NCCH
de la cartouche. Chaque essai tourne sous ASan/UBSan ; il doit finir sans plantage,
sans fichier laisse ouvert et en moins d'une minute. Le resultat lui-meme est libre.

    bash bench/build.sh && python3 -I bench/run_bench.py --only clean   (images)
    python3 -I bench/fuzz_files.py [--iterations 40] [--seed 1]
"""
import argparse
import os
import random
import shutil
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import run_bench as rb  # noqa: E402

MAX_RUN_S = 60


def mutate(rng, data, head=None):
    """Une variante abimee de data : octets changes (surtout dans les `head` premiers),
    fichier coupe, bloc recopie ailleurs, ou octets au hasard."""
    data = bytearray(data)
    kind = rng.randrange(5)
    zone = min(len(data), head or len(data)) or 1
    if kind == 0 and data:
        for _ in range(rng.randint(1, 16)):
            data[rng.randrange(zone)] = rng.randrange(256)
    elif kind == 1:
        del data[rng.randrange(len(data) + 1):]
    elif kind == 2 and data:
        a = rng.randrange(zone)
        chunk = data[a:a + rng.randint(1, 64)]
        b = rng.randrange(zone)
        data[b:b + len(chunk)] = chunk
    elif kind == 3:
        data = bytearray(rng.randrange(256) for _ in range(rng.randint(0, 4096)))
    else:
        for _ in range(rng.randint(1, 4)):  # des valeurs extremes dans des champs de 4 octets
            if len(data) >= 4:
                o = rng.randrange(min(zone, len(data) - 3)) & ~3
                data[o:o + 4] = rng.choice([b"\xff\xff\xff\xff", b"\x00\x00\x00\x00", b"\x00\x00\x00\x80"])
    return bytes(data)


def seeds(b):
    """Des fichiers valides, faits par le fixer lui-meme, a abimer ensuite."""
    s = {}
    sd = b.fresh_sd("fuzz_seed_cfg")
    b.run(sd, cfg="retries=250;stuck=25;confirm=4;rescue=1;reference=1", args=["--no-run"])
    s["cfg"] = open(os.path.join(sd, "gm9", "out", "fixer.cfg"), "rb").read()
    u = b.unit("l3", 0, 10)
    stuck = rb.fault("stuck", u["abs_offset"], u["size"])
    sd = b.fresh_sd("fuzz_seed_pass")
    r = b.run(sd, cfg="stuck=5;rescue=1", sim=[stuck])
    s["bad"] = open(r.path("bad.txt"), "rb").read()
    s["map"] = open(r.path("rescue.map"), "rb").read()
    s["rescue"] = r.path("rescue.3ds")
    sd = b.fresh_sd("fuzz_seed_resume")
    r = b.run(sd, cfg="rescue=1", sim=[stuck], args=["--abort-after", "20"])
    s["resume"] = open(r.path("resume.txt"), "rb").read()
    sd = b.fresh_sd("fuzz_seed_crh")
    b.run(sd, args=["--make-ref", rb.put_file(sd, rb.IMG, "dump.3ds"), "--no-run"])
    s["crh"] = open(os.path.join(sd, rb.REF_FILE), "rb").read()
    cia = os.path.join(rb.OUT, "img", "fuzz.cia")
    subprocess.run([sys.executable, "-I", os.path.join(rb.ROOT, "bench", "make_cia.py"), rb.IMG, cia], check=True)
    s["cia"] = open(cia, "rb").read()
    s["img"] = open(rb.IMG, "rb").read()
    return s


def put_cart(sd, name, data):
    d = os.path.join(sd, rb.CART_DIR)
    os.makedirs(d, exist_ok=True)
    with open(os.path.join(d, name), "wb") as f:
        f.write(data)


def targets(b, s):
    """(nom, fonction(rng, sd) -> arguments de b.run)."""
    off, size = rb.code_sectors(b, 0x300, 2)
    heal = [rb.fault("stuckheal", off, size, 40)]

    def cfg(rng, sd):
        open(os.path.join(sd, "gm9", "out", "fixer.cfg"), "wb").write(mutate(rng, s["cfg"]))
        return dict(args=["--preflight", "--no-run", "--keys", "R,R,DOWN,A,R,A"])

    def resume(rng, sd):
        put_cart(sd, "resume.txt", mutate(rng, s["resume"]))
        return dict(args=["--resume"])

    def bad(rng, sd):
        put_cart(sd, "bad.txt", mutate(rng, s["bad"]))
        return dict(cfg="mode=1")

    def rescue_map(rng, sd):
        put_cart(sd, "rescue.map", mutate(rng, s["map"]))
        put_cart(sd, "rescue.3ds", open(s["rescue"], "rb").read())
        return dict(cfg="rescue=1", sim=heal)

    def crh(rng, sd):
        open(os.path.join(sd, rb.REF_FILE), "wb").write(mutate(rng, s["crh"], head=0x2400))
        return dict(cfg="reference=1", sim=heal)

    def make_ref(kind, head):
        def run(rng, sd):
            src = rb.put_file(sd, None, "src." + kind, mutate(rng, s[kind], head=head))
            return dict(args=["--make-ref", src, "--no-run"])
        return run

    def cart_headers(rng, sd):
        image = os.path.join(os.path.dirname(sd), "cart.3ds")
        data = bytearray(s["img"])
        part0, part1 = (int.from_bytes(data[o:o + 4], "little") * rb.SECTOR for o in (0x120, 0x128))
        where = rng.choice([0, part0, part1])  # NCSD, NCCH de la partition 0, NCCH de la 1
        data[where:where + 0x400] = mutate(rng, data[where:where + 0x400])[:0x400].ljust(0x400, b"\0")
        open(image, "wb").write(data)
        return dict(image=image)

    return [("fixer.cfg", cfg), ("resume.txt", resume), ("bad.txt", bad), ("rescue.map", rescue_map),
            (".crh", crh), ("make_ref .crh", make_ref("crh", 0x2400)), ("make_ref .cia", make_ref("cia", 0x3000)),
            ("make_ref .3ds", make_ref("img", 0x5000)), ("cart headers", cart_headers)]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--iterations", type=int, default=40)
    ap.add_argument("--seed", type=int, default=1)
    args = ap.parse_args()
    rb.RUN_TIMEOUT = MAX_RUN_S
    b = rb.Bench(keep=False)
    s = seeds(b)
    failures = 0
    for name, make in targets(b, s):
        rng = random.Random("%d-%s" % (args.seed, name))
        bad_runs = []
        for i in range(args.iterations):
            sd = b.fresh_sd("fuzz_%s_%d" % (name.replace(" ", "_").replace(".", ""), i))
            try:
                r = b.run(sd, **make(rng, sd))
                if r.open_files or r.overflows:
                    bad_runs.append("%d: %d fichier(s) ouvert(s), %d debordement(s)" % (i, r.open_files, r.overflows))
            except (AssertionError, subprocess.TimeoutExpired) as e:
                bad_runs.append("%d: %s" % (i, str(e)[:600]))
                continue
            shutil.rmtree(os.path.dirname(sd), ignore_errors=True)
        failures += len(bad_runs)
        print("%-14s %s  %d essais%s" % (name, "OK   " if not bad_runs else "ECHEC", args.iterations,
                                         "".join("\n    " + x for x in bad_runs)), flush=True)
    print("\n%s" % ("Aucun plantage." if not failures else "%d essai(s) en echec (dossiers gardes dans bench/out/runs)" % failures))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
