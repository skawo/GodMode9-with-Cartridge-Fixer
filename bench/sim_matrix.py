#!/usr/bin/env python3
"""Matrice des reglages, avec coupures et reprises : pour chaque jeu de reglages tire
au hasard (mode, passes, image de secours, reference),
une passe sans coupure sert d'etalon, puis la meme passe est coupee (B) a des endroits
tires au hasard et reprise jusqu'au bout, une ou deux fois. A la fin, les comptes,
bad.txt et l'image de secours doivent etre ceux de l'etalon.

    python3 -I bench/sim_matrix.py [--combos 40] [--seed 1]
"""
import argparse
import itertools
import os
import random
import shutil
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import run_bench as rb  # noqa: E402

AXES = {
    "mode": [0, 2],              # passe complete, scan (le mode retry vient avec passes > 1)
    "passes": [1, 2, 0],         # 0 : jusqu'a stabilite
    "rescue": [0, 1],
    "reference": [0, 1],
}
MAX_ROUNDS = 6


def faults(b):
    """Des defauts au resultat sur, quelle que soit la coupure : un bloc RomFS qui ne
    guerit jamais (UNFIXABLE) et deux secteurs du .code qui guerissent (FIXED)."""
    u = b.unit("l3", 0, 10)
    off, size = rb.code_sectors(b, 0x300, 2)
    return [rb.fault("stuck", u["abs_offset"], u["size"]), rb.fault("stuckheal", off, size, 40)]


def outcome(b, r):
    rescue = b.rescue_diff(r)
    return {"counts": r.counts(), "bad": sorted(r.bad()), "rescue": rescue}


def prepare(b, name, crh):
    sd = b.fresh_sd(name)
    with open(os.path.join(sd, rb.REF_FILE), "wb") as f:
        f.write(crh)
    return sd


def run_cut(b, name, cfg, sims, crh, rng, cuts, reads_total):
    """Coupe la passe `cuts` fois a des lectures tirees au hasard, reprend jusqu'au bout."""
    sd = prepare(b, name, crh)
    first, rounds, r, where = True, 0, None, []
    while rounds < MAX_ROUNDS:
        args = [] if first else ["--resume"]
        if rounds < cuts:
            n = rng.randint(1, max(1, reads_total - 1))
            where.append(n)
            args += ["--abort-after", str(n)]
        r = b.run(sd, cfg=cfg if first else None, sim=sims, args=args, time_base=rounds * 3600)
        b.common(name, r)
        first, rounds = False, rounds + 1
        if r.result != rb.FIXRES["aborted"]:
            break
    return r, where


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--combos", type=int, default=40)
    ap.add_argument("--seed", type=int, default=1)
    args = ap.parse_args()
    rng = random.Random(args.seed)
    b = rb.Bench(keep=False)
    sd = b.fresh_sd("matrix_crh")
    b.run(sd, args=["--make-ref", rb.put_file(sd, rb.IMG, "dump.3ds"), "--no-run"])
    crh = open(os.path.join(sd, rb.REF_FILE), "rb").read()
    sims = faults(b)
    combos = list(itertools.product(*AXES.values()))
    rng.shuffle(combos)
    failures = 0
    for k, values in enumerate(combos[:args.combos]):
        conf = dict(zip(AXES, values))
        cfg = ";".join("%s=%d" % kv for kv in conf.items()) + ";stuck=5;retries=200"
        name = "matrix_%02d" % k
        before = len(b.failures)
        try:
            base = b.run(prepare(b, name + "_base", crh), cfg=cfg, sim=sims)
            b.common(name, base)
            want = outcome(b, base)
            for cuts in (1, 2):
                r, where = run_cut(b, "%s_cut%d" % (name, cuts), cfg, sims, crh, rng, cuts, base.stats["reads"])
                got = outcome(b, r)
                b.check(name, r.result == base.result, "coupe a %s : resultat %X, etalon %X" % (where, r.result, base.result))
                for key in want:
                    b.check(name, got[key] == want[key], "coupe a %s : %s %s, etalon %s" % (where, key, got[key], want[key]))
        except Exception as e:  # un plantage (ASan, delai) compte comme un echec
            b.failures.append("%s: %s" % (name, str(e)[:800]))
        bad = b.failures[before:]
        failures += len(bad)
        print("%s %-5s %s%s" % (name, "OK" if not bad else "ECHEC", cfg, "".join("\n    " + x for x in bad)), flush=True)
    if not failures:
        shutil.rmtree(os.path.join(rb.OUT, "runs"), ignore_errors=True)
    print("\n%s" % ("Toutes les combinaisons tiennent." if not failures else "%d ecart(s)" % failures))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
