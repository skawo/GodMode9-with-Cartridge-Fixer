#!/usr/bin/env python3
"""Banc PC du Cartridge Fixer : le vrai moteur (compile par bench/build.sh) face a des
pannes simulees sur une image synthetique. Chaque scenario verifie le resultat, les
fichiers ecrits sur la "carte SD" et, avec l'image de secours, l'image reconstruite.

    python3 -I bench/run_bench.py [--only NOM[,NOM]] [--keep]

Linux ou WSL ; a lancer depuis la racine du depot apres bash bench/build.sh.
"""
import argparse
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "bench", "out")
BIN = os.path.join(OUT, "fixbench")
IMG = os.path.join(OUT, "img", "clean.3ds")
MANIFEST = os.path.join(OUT, "img", "clean.json")
ENC_IMG = os.path.join(OUT, "img", "enc.3ds")       # the same, with the bench's fake cipher
OTHER_IMG = os.path.join(OUT, "img", "other.3ds")   # same title, other contents ("another version")
REF_FILE = "gm9/out/BENCH-CART.crh"
CART = "C:/BENCH-CART.3ds"
CART_DIR = "gm9/out/fixer/BENCH-CART"
SECTOR = 0x200
FIXRES = {"stopped": 0xFFFFFFFF, "aborted": 0xFFFFFFFD, "failed": 0xFFFFFFFC}
RUN_TIMEOUT = 900


class Run:
    """Une execution de fixbench et ce qu'elle a laisse sur la carte SD."""

    def __init__(self, sd, out):
        self.sd = sd
        self.out = out
        self.result = int(re.search(r"^RESULT ([0-9A-F]+)$", out, re.M).group(1), 16)
        stats = re.search(r"^STATS (.*)$", out, re.M).group(1)
        self.stats = {k: int(v, 16) if k == "led_color" else int(v)
                      for k, v in (kv.split("=") for kv in stats.split())}
        self.overflows = int(re.search(r"^TEXT_OVERFLOWS (\d+)", out, re.M).group(1))
        self.open_files = int(re.search(r"^OPEN_FILES (-?\d+)", out, re.M).group(1))

    def path(self, name):
        return os.path.join(self.sd, CART_DIR, name)

    def text(self, name):
        p = self.path(name)
        return open(p, encoding="utf-8", errors="replace").read() if os.path.exists(p) else None

    def glob_text(self, prefix):
        d = os.path.join(self.sd, CART_DIR)
        names = sorted(n for n in os.listdir(d) if n.startswith(prefix)) if os.path.isdir(d) else []
        return "".join(open(os.path.join(d, n), encoding="utf-8", errors="replace").read() for n in names)

    def bad(self):
        """Entrees de bad.txt : (kind, part, index, off, size, result)."""
        rows = []
        for line in (self.text("bad.txt") or "").splitlines():
            f = line.split()
            if len(f) == 6 and not line.startswith("#"):
                rows.append((f[0], int(f[1]), int(f[2]), int(f[3], 16), int(f[4], 16), f[5]))
        return rows

    def history(self):
        return [l for l in (self.text("history.txt") or "").splitlines() if l.strip()]

    def counts(self, line=None):
        line = line or self.history()[-1]
        keys = ["ok", "fixed", "rescued", "unfixable", "skipped", "short", "unreadable", "unverifiable",
                "scan_bad"]
        return {k: int(re.search(r"\b%s (\d+)" % k, line).group(1)) for k in keys}


class Bench:
    def __init__(self, keep):
        self.keep = keep
        self.man = json.load(open(MANIFEST))
        self.units = {(u["kind"], u["partition"], u["index"]): u for u in self.man["units"]}
        self.failures = []
        self.lines = []

    def unit(self, kind, part, index):
        return self.units[(kind, part, index)]

    def fresh_sd(self, name):
        sd = os.path.join(OUT, "runs", name, "sd")
        shutil.rmtree(os.path.dirname(sd), ignore_errors=True)
        os.makedirs(os.path.join(sd, "gm9", "out"))
        return sd

    def run(self, sd, cfg=None, sim=None, args=(), time_base=0, image=IMG):
        simcfg = os.path.join(sd, "gm9", "out", "fixer_sim.cfg")
        if sim is not None:
            with open(simcfg, "w") as f:
                f.write("seed=7\n" + "".join("fault=%s\n" % s for s in sim))
        elif os.path.exists(simcfg):
            os.remove(simcfg)
        cmd = [BIN, "--sd", sd, "--image", image, "--path", CART, "--time-base", str(time_base)]
        if cfg:
            cmd += ["--cfg", cfg]
        cmd += list(args)
        env = dict(os.environ, ASAN_OPTIONS="detect_leaks=1:halt_on_error=1",
                   UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1")
        p = subprocess.run(cmd, capture_output=True, text=True, timeout=RUN_TIMEOUT, env=env)
        log = os.path.join(os.path.dirname(sd), "run_%d.log" % time_base)
        with open(log, "w") as f:
            f.write(" ".join(cmd) + "\n\n" + p.stdout + "\n--- stderr ---\n" + p.stderr)
        if p.returncode != 0:
            raise AssertionError("fixbench a echoue (code %d), voir %s :\n%s" %
                                 (p.returncode, log, p.stderr[-1500:]))
        return Run(sd, p.stdout)

    def check(self, name, cond, msg):
        if not cond:
            self.failures.append("%s: %s" % (name, msg))
        return cond

    def common(self, name, r):
        """Ce qui doit tenir apres toute execution."""
        self.check(name, r.open_files == 0, "%d fichier(s) laisse(s) ouverts" % r.open_files)
        self.check(name, r.overflows == 0, "texte hors de l'ecran : %s" %
                   re.search(r"^TEXT_OVERFLOWS (.*)$", r.out, re.M).group(1))

    def rescue_diff(self, r, image=IMG):
        """Plages ou rescue.3ds differe de l'image d'origine."""
        a = open(image, "rb").read()
        p = r.path("rescue.3ds")
        if not os.path.exists(p):
            return None
        b = open(p, "rb").read()
        if len(a) != len(b):
            return [("size", len(a), len(b))]
        ranges, s = [], None
        for off in range(0, len(a), SECTOR):
            same = a[off:off + SECTOR] == b[off:off + SECTOR]
            if not same and s is None:
                s = off
            if same and s is not None:
                ranges.append((s, off))
                s = None
        if s is not None:
            ranges.append((s, len(a)))
        return ranges


def fault(mode, off, size, *params):
    return " ".join([mode, "0x%X" % off, "0x%X" % size] + [str(p) for p in params])


def l3_span(b, part, first, last):
    u0, u1 = b.unit("l3", part, first), b.unit("l3", part, last)
    return u0["abs_offset"], u1["abs_offset"] + u1["size"] - u0["abs_offset"]


# ---------------------------------------------------------------------------
# scenarios: each returns a short line for the summary
# ---------------------------------------------------------------------------

def sc_clean(b, name):
    sd = b.fresh_sd(name)
    r = b.run(sd, cfg="debug=1;rescue=1")
    b.common(name, r)
    b.check(name, r.result == 0, "resultat %X" % r.result)
    b.check(name, r.bad() == [], "bad.txt non vide : %s" % r.bad()[:3])
    b.check(name, len(r.history()) == 1 and "completed" in r.history()[0], "historique : %s" % r.history())
    b.check(name, sum(r.counts().values()) == len(b.units), "unites comptees %d / %d" %
            (sum(r.counts().values()), len(b.units)))
    b.check(name, b.rescue_diff(r) == [], "image de secours differente")
    b.check(name, "complete" in (r.text("rescue.txt") or ""), "rescue.txt ne dit pas complete")
    b.check(name, r.text("resume.txt") is None, "resume.txt reste apres une passe complete")
    b.check(name, r.stats["led"] == 2 and r.stats["prompts"] == 2, "LED/messages : %s" % r.stats)
    # image de secours : un bloc juste = une ecriture SD faisait la passe complete 5 fois plus lente
    b.check(name, r.stats["sd_writes"] * 8 < len(b.units), "%d ecritures SD pour %d blocs" %
            (r.stats["sd_writes"], len(b.units)))
    return "%d unites OK, %d lectures carte, %d ecritures SD, image de secours identique" % (
        r.counts()["ok"], r.stats["reads"], r.stats["sd_writes"])


def sc_heal_l3(b, name):
    sd = b.fresh_sd(name)
    sims = []
    for i in (100, 1000):  # 70 % per sector: the first read of the 8 sectors is all but sure to fail
        u = b.unit("l3", 0, i)
        sims.append(fault("heal", u["abs_offset"], u["size"], 700, 40))
    r = b.run(sd, cfg="rescue=1", sim=sims)
    b.common(name, r)
    rep = r.glob_text("report_")
    fixed = re.findall(r"FIXED\s+l3 p0 #(\d+)", rep)
    b.check(name, sorted(int(x) for x in fixed) == [100, 1000], "blocs FIXED : %s" % fixed)
    b.check(name, r.result == 0 and r.bad() == [], "resultat %X, bad %s" % (r.result, r.bad()[:3]))
    b.check(name, "files: /" in rep, "noms de fichiers absents du rapport")
    b.check(name, b.rescue_diff(r) == [], "image de secours differente : %s" % b.rescue_diff(r)[:3])
    return "2 blocs reparés (FIXED), noms de fichiers au rapport, image de secours identique"


def sc_stuck_l3(b, name):
    sd = b.fresh_sd(name)
    u = b.unit("l3", 0, 200)
    r = b.run(sd, cfg="rescue=1", sim=[fault("stuck", u["abs_offset"], u["size"])])
    b.common(name, r)
    bad = r.bad()
    b.check(name, r.result == 1, "resultat %X" % r.result)
    b.check(name, bad == [("l3", 0, 200, u["abs_offset"], u["size"], "UNFIXABLE")], "bad.txt : %s" % bad)
    diff = b.rescue_diff(r)
    inside = all(u["abs_offset"] <= s and e <= u["abs_offset"] + u["size"] for s, e in diff)
    b.check(name, diff and inside, "image de secours : ecarts hors du bloc : %s" % diff[:3])
    info = r.text("rescue.txt") or ""
    b.check(name, "%010X" % u["abs_offset"] in info, "rescue.txt ne liste pas le bloc manquant")
    return "bloc declare UNFIXABLE apres %s, seul ecart de l'image de secours = ce bloc" % (
        re.search(r"tries \d+", r.glob_text("report_")) or ["?"])[0]


def sc_code_heal(b, name):
    sd = b.fresh_sd(name)
    u = b.unit("exefs_file", 0, 0)
    off = u["abs_offset"] + 0x80000
    off -= off % SECTOR
    r = b.run(sd, sim=[fault("heal", off, 3 * SECTOR, 400, 30)])
    b.common(name, r)
    rep = r.glob_text("report_")
    m = re.search(r"FIXED\s+exefs p0 #0 .*reads (\d+) \(whole block (\d+), single sectors (\d+)\)", rep)
    b.check(name, m is not None, "le .code n'est pas FIXED : %s" % rep[-600:])
    b.check(name, r.result == 0, "resultat %X" % r.result)
    if not m:
        return "echec"
    att, full, sect = (int(x) for x in m.groups())
    nsec = (u["size"] + SECTOR - 1) // SECTOR
    b.check(name, sect > full, "pas de relectures ciblees (full %d, secteurs %d)" % (full, sect))
    v200 = att * nsec
    return ("%d essais dont %d complets : %d lectures carte au total, contre ~%d pour v2.00 "
            "(une relecture complete de %d secteurs par essai)" % (att, full, r.stats["reads"], v200, nsec))


def sc_code_flaky(b, name):
    sd = b.fresh_sd(name)
    u = b.unit("exefs_file", 0, 0)
    off = u["abs_offset"] + 0x40000
    off -= off % SECTOR
    r = b.run(sd, cfg="rescue=1;autoskip=1;retries=60",
              sim=[fault("flaky", off, SECTOR, 500), fault("flaky", off + 0x10000, SECTOR, 500)])
    b.common(name, r)
    bad = r.bad()
    b.check(name, [x[5] for x in bad] == ["RESCUED"], "bad.txt : %s" % bad)
    diff = b.rescue_diff(r)
    b.check(name, diff == [], "le bon contenu capture n'est pas dans l'image : %s" % (diff or [])[:3])
    return "secteurs instables jamais stables : bloc RESCUED, bonne version dans l'image de secours"


def report_line(rep, verdict, unit):
    """Detail of a unit's line in the report: (attempts, full, sectors, near misses) or None."""
    m = re.search(r"%s\s+%s .*reads (\d+) \(whole block (\d+), single sectors (\d+)\).*near misses (\d+)" %
                  (verdict, re.escape(unit)), rep)
    return tuple(int(x) for x in m.groups()) if m else None


def sc_near_miss(b, name):
    u = b.unit("l3", 0, 300)
    weak = fault("weak", u["abs_offset"] + SECTOR, SECTOR, 1000, 0)  # right only right after a refresh
    r = b.run(b.fresh_sd(name), cfg="autoskip=1;retries=20", sim=[weak])
    b.common(name, r)
    line = report_line(r.glob_text("report_"), "RESCUED", "l3 p0 #300")
    b.check(name, line is not None and line[3] > 0, "pas RESCUED avec quasi-reussites : %s" % (line,))
    b.check(name, "near misses %d" % (line or [0, 0, 0, 0])[3] in r.history()[-1], "historique : %s" % r.history())
    healing = fault("weak", u["abs_offset"] + SECTOR, SECTOR, 1000, 30)
    r3 = b.run(b.fresh_sd(name + "_heal"), sim=[healing])
    line3 = report_line(r3.glob_text("report_"), "FIXED", "l3 p0 #300")
    b.check(name, r3.result == 0 and line3 is not None and line3[3] > 0, "guerison apres 30 refresh : %s" % (line3,))
    return ("juste apres refresh mais faux en lecture normale : RESCUED (%d quasi-reussites) et non FIXED "
            "comme en v2.00 ; gueri apres 30 refresh : FIXED" % (line or [0, 0, 0, 0])[3])


def sc_known_rescue(b, name):
    sd = b.fresh_sd(name)
    u = b.unit("exefs_file", 0, 0)
    off = u["abs_offset"] + 0x60000
    off -= off % SECTOR
    weak = [fault("weak", off, 2 * SECTOR, 1000, 0)]
    b.run(sd, cfg="rescue=1;autoskip=1;retries=10", sim=weak)
    r = b.run(sd, cfg="mode=1;rescue=1;autoskip=1;retries=100", sim=[fault("weak", off, 2 * SECTOR, 1000, 25)],
              time_base=3600)
    b.common(name, r)
    rep = r.glob_text("report_")
    line = report_line(rep, "FIXED", "exefs p0 #0")
    b.check(name, line is not None and "right data from rescue image" in rep, "2e passe : %s" % rep[-500:])
    att, full, sect, near = line or (0, 0, 0, 0)
    b.check(name, sect <= 2 * att and full <= 2 + 5 * (near + 1), "relectures : full %d, secteurs %d" % (full, sect))
    b.check(name, b.rescue_diff(r) is not None, "pas d'image de secours")
    return ("passe 2 : bon contenu repris de l'image de secours, seuls les 2 secteurs faux relus "
            "(%d lectures ciblees, %d completes)" % (sect, full))


def sc_short(b, name):
    sd = b.fresh_sd(name)
    off, size = l3_span(b, 0, 300, 340)
    r = b.run(sd, sim=[fault("short", off, size, 300)])
    b.common(name, r)
    errs = int(re.search(r"transfer errors (\d+)", r.history()[-1]).group(1))
    b.check(name, r.result == 0 and r.bad() == [], "resultat %X, bad %s" % (r.result, r.bad()[:3]))
    b.check(name, errs > 0, "aucune erreur de transfert comptee")
    return "%d transferts coupes relus, aucun bloc compte faux a tort" % errs


def sc_l2_stuck(b, name):
    sd = b.fresh_sd(name)
    u = b.unit("l2", 0, 3)
    r = b.run(sd, sim=[fault("stuck", u["abs_offset"], u["size"])])
    b.common(name, r)
    c = r.counts()
    bad = r.bad()
    b.check(name, c["unfixable"] == 1 and c["unverifiable"] == 128, "comptes : %s" % c)
    kinds = sorted((x[0], x[5]) for x in bad)
    b.check(name, kinds == [("l2", "UNFIXABLE"), ("l3", "UNVERIFIABLE")], "bad.txt : %s" % bad)
    l3 = [x for x in bad if x[0] == "l3"]
    first = b.unit("l3", 0, 384)
    b.check(name, l3 and l3[0][3] == first["abs_offset"] and l3[0][4] == 128 * 0x1000,
            "plage l3 : %s" % l3)
    return "bloc L2 faux : ses 128 blocs L3 marques invérifiables en une ligne"


def sc_l1_stuck(b, name):
    sd = b.fresh_sd(name)
    u = b.unit("l1", 0, 0)
    r = b.run(sd, sim=[fault("stuck", u["abs_offset"], u["size"])])
    b.common(name, r)
    c = r.counts()
    n_l2 = sum(1 for k in b.units if k[0] == "l2" and k[1] == 0)
    n_l3 = sum(1 for k in b.units if k[0] == "l3" and k[1] == 0)
    b.check(name, c["unverifiable"] == n_l2 + n_l3, "invérifiables %d, attendu %d" %
            (c["unverifiable"], n_l2 + n_l3))
    return "L1 faux : %d blocs en dessous invérifiables, partition 1 traitee" % (n_l2 + n_l3)


def sc_exefs_hdr(b, name):
    sd = b.fresh_sd(name)
    u = b.unit("exefs_hdr", 0, 0)
    r = b.run(sd, sim=[fault("stuck", u["abs_offset"], u["size"])])
    b.common(name, r)
    kinds = sorted((x[0], x[5]) for x in r.bad())
    b.check(name, kinds == [("exefs", "UNVERIFIABLE"), ("exefs_hdr", "UNFIXABLE")], "bad.txt : %s" % r.bad())
    return "en-tete ExeFS faux : fichiers ExeFS listes invérifiables, RomFS verifiee"


def sc_ncch_hdr(b, name):
    sd = b.fresh_sd(name)
    p0 = b.man["partitions"][0]
    r = b.run(sd, sim=[fault("changing", p0["abs_offset"], SECTOR)])
    b.common(name, r)
    bad = r.bad()
    b.check(name, any(x[0] == "ncch" and x[3] == p0["abs_offset"] for x in bad), "bad.txt : %s" % bad)
    n_p1 = sum(1 for k in b.units if k[1] == 1)
    b.check(name, r.counts()["ok"] == n_p1, "partition 1 : %d OK, attendu %d" % (r.counts()["ok"], n_p1))
    return "en-tete NCCH illisible : partition listee entiere, partition suivante verifiee"


def resume_faults(b):
    u1, u2 = b.unit("l3", 0, 50), b.unit("l3", 0, 900)
    code = b.unit("exefs_file", 0, 0)
    off = code["abs_offset"] + 0x20000
    return [fault("heal", u1["abs_offset"], u1["size"], 300, 40),
            fault("heal", u2["abs_offset"], u2["size"], 300, 40),
            fault("heal", off, SECTOR, 400, 30)]


def sc_resume(b, name):
    sd = b.fresh_sd(name)
    sims = resume_faults(b)
    stop_at = b.unit("l3", 0, 700)["abs_offset"]
    r1 = b.run(sd, cfg="rescue=1;debug=1", sim=sims, args=["--abort-at", str(stop_at)], time_base=0)
    b.common(name, r1)
    b.check(name, r1.result == FIXRES["aborted"], "1re execution : resultat %X" % r1.result)
    res = r1.text("resume.txt") or ""
    l3 = int(re.search(r"^l3=(\d+)", res, re.M).group(1)) if "l3=" in res else -1
    b.check(name, 600 < l3 <= 700, "point de reprise l3=%d" % l3)
    r2 = b.run(sd, sim=sims, args=["--resume"], time_base=3600)
    b.common(name, r2)
    b.check(name, r2.result == 0 and r2.bad() == [], "2e execution : resultat %X, bad %s" % (r2.result, r2.bad()))
    h = r2.history()
    b.check(name, len(h) == 2 and "aborted" in h[0] and "completed" in h[1], "historique : %s" % h)
    total = sum(r2.counts().values())
    b.check(name, total == len(b.units), "unites comptees %d / %d (doublons ?)" % (total, len(b.units)))
    b.check(name, b.rescue_diff(r2) == [], "image de secours differente apres reprise")
    return "arret par B au bloc L3 %d, reprise : %d unites comptees une fois, image de secours complete" % (
        l3, total)


def sc_cart_stopped(b, name):
    sd = b.fresh_sd(name)
    sims = resume_faults(b)
    r1 = b.run(sd, cfg="rescue=1", sim=sims, args=["--stop-after", "40"])
    b.common(name, r1)
    b.check(name, r1.result == FIXRES["stopped"], "resultat %X" % r1.result)
    b.check(name, "CARTRIDGE STOPPED" in (r1.history() or [""])[-1], "historique : %s" % r1.history())
    b.check(name, r1.text("resume.txt") is not None, "pas de point de reprise")
    r2 = b.run(sd, sim=sims, args=["--resume"], time_base=3600)
    total = sum(r2.counts().values())
    b.check(name, r2.result == 0 and total == len(b.units), "reprise : resultat %X, %d unites" % (r2.result, total))
    b.check(name, b.rescue_diff(r2) == [], "image de secours differente apres reprise")
    return "cartouche muette (3 delais depasses) : arret propre, reprise complete"


def sc_retry(b, name):
    sd = b.fresh_sd(name)
    u = b.unit("l3", 0, 200)
    sims = [fault("stuck", u["abs_offset"], u["size"])]
    b.run(sd, cfg="stuck=10", sim=sims)
    r = b.run(sd, cfg="mode=1;stuck=10", sim=sims, time_base=3600)
    b.common(name, r)
    c = r.counts()
    hdr = sum(1 for k in b.units if k[0] not in ("l3", "exefs_file"))
    b.check(name, "retry bad blocks" in r.history()[-1], "mode : %s" % r.history()[-1])
    tables = "ok 0 (+%d hash table blocks)" % hdr  # en retry, "ok" ne compte que la liste
    b.check(name, c["unfixable"] == 1 and tables in r.history()[-1], "comptes %s (attendu %s)" % (c, tables))
    return "passe de reprise : seulement le bloc liste + les %d tables/en-tetes, %d lectures carte" % (
        hdr, r.stats["reads"])


def sc_list_commit(b, name):
    # coupure de courant pendant la mise en place de bad.txt : la liste finie (bad_new.txt) est reprise
    sd = b.fresh_sd(name)
    u, v = b.unit("l3", 0, 200), b.unit("l3", 0, 900)
    sims = [fault("stuck", u["abs_offset"], u["size"])]
    r = b.run(sd, cfg="stuck=10", sim=sims)
    d = os.path.join(sd, CART_DIR)
    good = open(os.path.join(d, "bad.txt")).read()
    b.check(name, good.endswith("# end of list\n"), "bad.txt sans fin de liste : %r" % good[-80:])
    os.rename(os.path.join(d, "bad.txt"), os.path.join(d, "bad_new.txt"))
    with open(os.path.join(d, "bad.txt"), "w") as f:  # l'ancienne liste, perimee
        f.write("l3 0 900 0x%X 0x%X UNFIXABLE\n" % (v["abs_offset"], v["size"]))
    r = b.run(sd, cfg="mode=1;stuck=10", sim=sims, time_base=3600)
    b.common(name, r)
    rep = r.glob_text("report_")
    b.check(name, report_line(rep, "UNFIXABLE", "l3 p0 #200") is not None and "l3 p0 #900" not in rep,
            "la liste reprise n'est pas la bonne : %s" % rep[-400:])
    return "coupure pendant la mise en place de bad.txt : la liste finie est reprise au debut de la passe suivante"


def sc_resume_retry(b, name):
    sd = b.fresh_sd(name)
    u, v = b.unit("l3", 0, 200), b.unit("l3", 0, 900)
    sims = [fault("stuck", u["abs_offset"], u["size"]), fault("stuck", v["abs_offset"], v["size"])]
    b.run(sd, cfg="stuck=10", sim=sims)
    r = b.run(sd, cfg="mode=1;stuck=10", sim=sims, args=["--abort-at", str(v["abs_offset"])], time_base=3600)
    b.check(name, r.result == FIXRES["aborted"], "passe retry : resultat %X" % r.result)
    r = b.run(sd, sim=sims, args=["--resume"], time_base=7200)
    b.common(name, r)
    hdr = sum(1 for k in b.units if k[0] not in ("l3", "exefs_file"))
    c = r.counts()
    b.check(name, "retry bad blocks" in r.history()[-1] and "completed" in r.history()[-1],
            "historique : %s" % r.history()[-1])
    tables = "ok 0 (+%d hash table blocks)" % hdr
    b.check(name, c["unfixable"] == 2 and tables in r.history()[-1], "comptes %s (attendu %s, unfixable=2)" % (c, tables))
    return "passe retry interrompue puis reprise : reprend la liste, chaque bloc compte une fois"


def sc_resume_bad(b, name):
    sd = b.fresh_sd(name)
    d = os.path.join(sd, CART_DIR)
    os.makedirs(d)
    with open(os.path.join(d, "resume.txt"), "w") as f:
        f.write("magic=fixer-resume-2\nmedia=1\nimage=1\nstamp=20200101_000000\npass_no=3\npass_mode=1\n"
                "part=0\nl3=500\nmode=1\npasses=7\n")
    r = b.run(sd, args=["--resume"])
    b.common(name, r)
    b.check(name, "RESUME_AVAILABLE 0" in r.out, "reprise d'une autre cartouche proposee")
    h = r.history()
    b.check(name, r.result == 0 and len(h) == 1 and "pass 1 full pass" in h[0], "historique : %s" % h)
    b.check(name, sum(r.counts().values()) == len(b.units), "comptes : %s" % r.counts())
    return "fichier de reprise d'une autre cartouche : pas propose, passe complete normale"


def image_ids():
    """(media_id, taille) de l'image du banc, lus dans son en-tete NCSD."""
    with open(IMG, "rb") as f:
        hdr = f.read(0x110)
    return struct.unpack_from("<Q", hdr, 0x108)[0], struct.unpack_from("<I", hdr, 0x104)[0] * SECTOR


def sc_resume_garbage(b, name):
    media, size = image_ids()
    good = "magic=fixer-resume-2\nmedia=%d\nimage=%d\nstamp=20200101_000000\npass_no=1\npass_mode=0\n" % (
        media, size)
    cases = {
        "octets": b"\x00\xff" * 900 + b"magic=" + bytes(range(256)),
        "partition": (good + "part=99\nl3=5\n").encode(),
        "sans_date": good.replace("stamp=20200101_000000\n", "stamp=\n").encode() + b"part=0\nl3=5\n",
    }
    for case, data in cases.items():
        sd = b.fresh_sd(name + "_" + case)
        d = os.path.join(sd, CART_DIR)
        os.makedirs(d)
        with open(os.path.join(d, "resume.txt"), "wb") as f:
            f.write(data)
        r = b.run(sd, args=["--resume"])
        b.common(name, r)
        b.check(name, "RESUME_AVAILABLE 0" in r.out, "%s : reprise proposee" % case)
        b.check(name, r.result == 0 and sum(r.counts().values()) == len(b.units),
                "%s : resultat %X, comptes %s" % (case, r.result, r.counts()))
    return "fichier de reprise abime (octets au hasard, partition 99, sans date) : ignore, passe complete"


def sc_many_bad(b, name):
    sd = b.fresh_sd(name)
    units = [b.unit("l3", 0, i) for i in range(100, 500)]  # ~16 Ko de lignes : plus que le tampon de 8 Ko
    first, last = units[0], units[-1]
    span = last["abs_offset"] + last["size"] - first["abs_offset"]
    r = b.run(sd, cfg="stuck=2", sim=[fault("stuck", first["abs_offset"], span)])
    b.common(name, r)
    bad = r.bad()
    want = sorted(u["abs_offset"] for u in units)
    b.check(name, sorted(x[3] for x in bad) == want, "bad.txt : %d lignes sur %d" % (len(bad), len(want)))
    lines = [l for l in (r.text("bad.txt") or "").splitlines() if l.strip() and not l.startswith("#")]
    b.check(name, len(lines) == len(bad), "lignes coupees dans bad.txt : %s" %
            [l for l in lines if len(l.split()) != 6][:3])
    return "%d blocs faux : tous dans bad.txt, aucune ligne coupee" % len(bad)


def sc_resume_early(b, name):
    # B pendant le .code, puis la reprise coupee avant d'y revenir : rien perdu, rien compte deux fois
    u = b.unit("l3", 0, 10)
    off, size = code_sectors(b, 0x300, 2)
    sims = [fault("stuck", u["abs_offset"], u["size"]), fault("stuckheal", off, size, 40)]
    cfg = "stuck=5;retries=200"
    r0 = b.run(b.fresh_sd(name + "_etalon"), cfg=cfg, sim=sims)
    sd = b.fresh_sd(name)
    r1 = b.run(sd, cfg=cfg, sim=sims, args=["--abort-after", "20"])
    res = r1.text("resume.txt") or ""
    b.check(name, r1.result == FIXRES["aborted"] and "\nexefs=0\n" in res, "1re coupure : %X, %s" % (r1.result, res[:300]))
    r2 = b.run(sd, sim=sims, args=["--resume", "--abort-after", "3"], time_base=3600)
    b.check(name, r2.result == FIXRES["aborted"], "2e coupure : %X" % r2.result)
    r3 = b.run(sd, sim=sims, args=["--resume"], time_base=7200)
    for r in (r1, r2, r3):
        b.common(name, r)
    b.check(name, r3.counts() == r0.counts(), "comptes %s, sans coupure %s" % (r3.counts(), r0.counts()))
    b.check(name, sorted(r3.bad()) == sorted(r0.bad()), "bad.txt %s, sans coupure %s" % (r3.bad(), r0.bad()))
    return "B pendant le .code puis reprise recoupee aussitot : memes comptes et meme bad.txt que sans coupure"


def sc_cfg_shrink(b, name):
    sd = b.fresh_sd(name)
    b.run(sd, cfg="retries=10000;stuck=10000;confirm=10", args=["--no-run"])
    b.run(sd, cfg="retries=100;stuck=10;confirm=5;debug=0", args=["--no-run"], time_base=60)
    r = b.run(sd, args=["--no-run"], time_base=120)
    cfg = re.search(r"^CONFIG: (.*)$", r.out, re.M).group(1)
    for want in ("retries=100 ", "stuck=10 ", "confirm=5 ", "debug=0 "):
        b.check(name, want in cfg + " ", "%s absent de %s" % (want.strip(), cfg))
    return "fixer.cfg reecrit plus court : relu sans reste de l'ancien fichier"


def sc_retry_no_list(b, name):
    r = b.run(b.fresh_sd(name), cfg="mode=1")
    b.common(name, r)
    h = r.history()
    b.check(name, r.result == 0 and len(h) == 1 and "full pass" in h[0], "historique : %s" % h)
    b.check(name, sum(r.counts().values()) == len(b.units), "comptes : %s" % r.counts())
    return "passe retry sans liste de blocs faux : passe complete a la place"


def final_prompt(r):
    """Texte de l'ecran de fin (GodMode9 le coupe a 511 caracteres)."""
    m = re.search(r"PROMPT: ((?:Finished|Fixing|Cartridge).*?)\nBENCH: LED period 0", r.out, re.S)
    return m.group(1) if m else ""


def limits(line):
    return int(re.search(r"retry limit (\d+)", line).group(1))


def sc_until_stable(b, name):
    sd = b.fresh_sd(name)
    u = b.unit("l3", 0, 600)
    sims = [fault("stuckheal", u["abs_offset"], u["size"], 700)]
    r = b.run(sd, cfg="passes=0", sim=sims)
    b.common(name, r)
    h = r.history()
    tries = [limits(x) for x in h]
    b.check(name, r.result == 0 and 2 < len(h) < 20, "jusqu'a stabilite : %d passes, resultat %X" % (len(h), r.result))
    b.check(name, tries == sorted(tries) and tries[-1] > tries[0], "essais qui ne montent pas : %s" % tries)
    sd2 = b.fresh_sd(name + "_20")
    r2 = b.run(sd2, cfg="passes=20", sim=sims)
    b.common(name, r2)
    n = len(r2.history())
    b.check(name, r2.result == 0 and 2 < n < 20, "20 passes max : %d passes, resultat %X" % (n, r2.result))
    b.check(name, len(set(limits(x) for x in r2.history())) == 1, "nombre de passes fixe : les essais ont change")
    return "'jusqu'a stabilite' monte les essais (%s) et le bloc guerit a la passe %d ; 20 passes fixes : passe %d" % (
        "-".join(str(t) for t in sorted(set(tries))), len(h), n)


def sc_until_stable_max(b, name):
    u = b.unit("l3", 0, 600)
    r = b.run(b.fresh_sd(name), cfg="passes=0", sim=[fault("stuck", u["abs_offset"], u["size"])])
    b.common(name, r)
    h = r.history()
    b.check(name, r.result == 1 and len(h) == 7, "bloc mort : %d passes (7 attendues), resultat %X" % (len(h), r.result))
    b.check(name, limits(h[-1]) == 10000, "essais a la derniere passe : %d" % limits(h[-1]))
    text = final_prompt(r)
    for want in ("Pass 1 (full): 0 fixed, 1 bad", "Passes 2-7: 0 fixed, up to 10000 tries", "Still bad: 1",
                 "Details:"):
        b.check(name, want in text, "ecran de fin sans %r : %r" % (want, text))
    b.check(name, 0 < len(text) < 511, "ecran de fin de %d caracteres" % len(text))
    wide = [l for l in text.splitlines() if len(l) > 53]  # GodMode9 ne revient pas a la ligne (320 px / 6)
    b.check(name, not wide, "lignes plus larges que l'ecran du bas : %s" % wide)
    return "bloc mort : essais doubles jusqu'a 10000, arret apres 7 passes ; ecran de fin complet (%d car.)" % len(text)


def sc_scan(b, name):
    sd = b.fresh_sd(name)
    u = b.unit("l3", 0, 100)
    r = b.run(sd, cfg="mode=2", sim=[fault("heal", u["abs_offset"], u["size"], 1000, 40)])
    b.common(name, r)
    b.check(name, [x[5] for x in r.bad()] == ["BAD"], "bad.txt : %s" % r.bad())
    b.check(name, r.stats["refreshes"] == 0, "le scan a envoye %d refresh" % r.stats["refreshes"])
    for passes in (3, 0):  # plusieurs passes ou "jusqu'a stabilite" : un scan reste un scan
        r = b.run(b.fresh_sd("%s_p%d" % (name, passes)), cfg="mode=2;passes=%d" % passes,
                  sim=[fault("heal", u["abs_offset"], u["size"], 1000, 40)])
        b.check(name, r.stats["refreshes"] == 0 and len(r.history()) == 1,
                "scan, passes=%d : %d refresh, %d passes" % (passes, r.stats["refreshes"], len(r.history())))
    return "scan : bloc liste BAD sans aucune tentative de reparation, une seule passe meme si on en demande plus"


def sc_options(b, name):
    r = b.run(b.fresh_sd(name), cfg="refresh=1")  # the NCSD header is read before the setting applies
    b.check(name, r.stats["refreshes"] == r.stats["reads"] - 1, "refresh a chaque lecture : %s" % r.stats)
    r = b.run(b.fresh_sd(name + "_off"), cfg="on_end=2")
    b.check(name, r.stats["poweroff"] == 1 and r.stats["led"] == 0, "extinction : %s" % r.stats)
    r = b.run(b.fresh_sd(name + "_off_b"), cfg="on_end=2", args=["--abort-after", "20"])
    b.check(name, r.result == FIXRES["aborted"] and r.stats["poweroff"] == 0,
            "extinction apres B : resultat %X, %s" % (r.result, r.stats))
    u = b.unit("l3", 0, 10)
    r = b.run(b.fresh_sd(name + "_led"), cfg="stuck=5", sim=[fault("stuck", u["abs_offset"], u["size"])])
    b.check(name, r.stats["led"] == 2 and r.stats["led_color"] == 0, "LED : %s" % r.stats)
    b.check(name, "LED period 500 ms, color 00F800" in r.out, "LED rouge attendue quand il reste des blocs faux")
    return "refresh a chaque lecture, extinction, LED rouge/verte"


def sc_preflight(b, name):
    sd = b.fresh_sd(name)
    keys = "DOWN,RIGHT,DOWN,RIGHT,R,DOWN,DOWN,RIGHT,UP,UP,LEFT,A"  # L/R : curseur en haut de la page
    r = b.run(sd, args=["--preflight", "--no-run", "--keys", keys])
    b.common(name, r)
    cfg = re.search(r"^CONFIG: (.*)$", r.out, re.M).group(1)
    for want in ("passes=2", "rescue=1", "confirm=6", "retries=250"):
        b.check(name, want in cfg, "%s absent de %s" % (want, cfg))
    saved = open(os.path.join(sd, "gm9", "out", "fixer.cfg")).read()
    b.check(name, "passes=2" in saved and "retries=250" in saved, "fixer.cfg : %s" % saved)
    r = b.run(sd, args=["--preflight", "--no-run", "--keys", "B"], time_base=60)
    b.check(name, "PREFLIGHT cancel" in r.out, "B n'annule pas")
    b.check(name, "passes=2" in re.search(r"^CONFIG: (.*)$", r.out, re.M).group(1), "reglages pas relus")
    return "ecran de reglages : touches, sauvegarde dans fixer.cfg, annulation"


def put_file(sd, src, name, data=None):
    """Copie une source de reference sur la carte SD ; son chemin pour le fixer."""
    d = os.path.join(sd, "ref")
    os.makedirs(d, exist_ok=True)
    with open(os.path.join(d, name), "wb") as f:
        f.write(data if data is not None else open(src, "rb").read())
    return "0:/ref/" + name


def crh_exefs_area(image_path):
    """Zone 0x1400-0x2400 d'un .crh selon make_crh.py (fork noctis) : l'en-tete ExeFS en clair
    de chaque partition NoCrypto, des zeros sinon."""
    image = open(image_path, "rb").read()
    area = bytearray(0x1000)
    for i in range(8):
        off, size = struct.unpack_from("<II", image, 0x120 + 8 * i)
        if not size:
            continue
        ncch = image[off * SECTOR:off * SECTOR + 0x200]
        exefs_off, exefs_size = struct.unpack_from("<II", ncch, 0x1A0)
        if (ncch[0x18F] & 0x04) and exefs_size:
            pos = (off + exefs_off) * SECTOR
            area[i * 0x200:(i + 1) * 0x200] = image[pos:pos + 0x200]
    return bytes(area)


def code_sectors(b, first, n):
    """Plage de n secteurs dans le .code de la partition 0, a partir du secteur `first`."""
    u = b.unit("exefs_file", 0, 0)
    off = u["abs_offset"] + first * SECTOR
    off -= off % SECTOR
    return off, n * SECTOR


def ref_fix(b, name, src_name, src_data, image=IMG, more_cfg="", sd=None):
    """Fabrique la reference depuis une source (sauf si `sd` en a deja une), puis repare
    2 secteurs du .code qui guerissent apres 40 refresh. Retourne (execution, rapport, ligne)."""
    make = sd is None
    sd = sd or b.fresh_sd(name)
    args = ["--make-ref", put_file(sd, None, src_name, src_data)] if make else []
    off, size = code_sectors(b, 0x300, 2)
    r = b.run(sd, cfg="reference=1" + more_cfg, sim=[fault("stuckheal", off, size, 40)], args=args, image=image)
    b.common(name, r)
    b.check(name, not make or "MAKE_REF 1" in r.out, "reference non faite : %s" % r.out[:600])
    rep = r.glob_text("report_")
    line = report_line(rep, "FIXED", "exefs p0 #0")
    b.check(name, r.result == 0 and line is not None and ("reference used" in rep or "REFERENCE DOES NOT" in rep),
            "resultat %X, rapport : %s" % (r.result, rep[-500:]))
    return r, rep, line


def sc_ref_image(b, name):
    r, rep, line = ref_fix(b, name, "dump.3ds", open(IMG, "rb").read())
    off, size = code_sectors(b, 0x300, 2)
    r0 = b.run(b.fresh_sd(name + "_sans"), sim=[fault("stuckheal", off, size, 40)])
    b.check(name, r.stats["reads"] * 10 < r0.stats["reads"], "lectures avec %d, sans %d" %
            (r.stats["reads"], r0.stats["reads"]))
    return ".code repare avec la reference : %d lectures carte, contre %d sans" % (r.stats["reads"], r0.stats["reads"])


def sc_ref_encrypted(b, name):
    # le cas de Victor : cartouche chiffree, dump dechiffre du meme jeu
    r, rep, line = ref_fix(b, name, "dump_decrypted.3ds", open(IMG, "rb").read(), image=ENC_IMG)
    b.check(name, re.search(r"decrypted hashes 0[1-9]", rep) is not None, "dechiffrage non note : %s" % rep[:600])
    r2 = b.run(b.fresh_sd(name + "_clean"), cfg="rescue=1", image=ENC_IMG)
    b.common(name, r2)
    b.check(name, r2.result == 0 and r2.counts()["ok"] == len(b.units), "image chiffree saine : %s" % r2.counts())
    b.check(name, b.rescue_diff(r2, ENC_IMG) == [], "image de secours differente de la cartouche chiffree")
    ref_fix(b, name + "_enc", "dump_encrypted.3ds", open(ENC_IMG, "rb").read(), image=ENC_IMG)
    return "cartouche chiffree : dump dechiffre et dump chiffre acceptes, .code repare ; passe saine sur image chiffree"


def sc_ref_cia(b, name):
    cia = os.path.join(OUT, "img", "game.cia")
    subprocess.run([sys.executable, "-I", os.path.join(ROOT, "bench", "make_cia.py"), IMG, cia, "--parts", "0"],
                   check=True)
    r, rep, line = ref_fix(b, name, "game.cia", open(cia, "rb").read())
    b.check(name, "partitions 01" in rep, "partitions couvertes : %s" % rep[:600])
    crh = open(os.path.join(r.sd, REF_FILE), "rb").read()
    want = crh_exefs_area(IMG)[:0x200] + bytes(0xE00)  # partition 0 seulement dans la CIA
    b.check(name, crh[0x1400:0x2400] == want, "en-tete ExeFS lu dans la CIA faux")
    return "CIA (contenu 0 = partition 0) : reference faite, partition 1 absente ignoree, .code repare"


def sc_ref_crh(b, name):
    sd = b.fresh_sd(name + "_src")
    b.run(sd, args=["--make-ref", put_file(sd, IMG, "dump.3ds"), "--no-run"])
    crh = open(os.path.join(sd, REF_FILE), "rb").read()
    b.check(name, crh[:4] == b"CRH1" and struct.unpack_from("<III", crh, 4) == (2, 8, 0x2400),
            "en-tete CRH1 : %r" % crh[:16])
    b.check(name, len(crh) == 0x2400 + 8 * (os.path.getsize(IMG) // SECTOR), "taille %d" % len(crh))
    b.check(name, crh[0x1400:0x2400] == crh_exefs_area(IMG), "en-tetes ExeFS du .crh pas comme make_crh.py")
    sd = b.fresh_sd(name + "_enc")
    b.run(sd, args=["--make-ref", put_file(sd, ENC_IMG, "dump.3ds"), "--no-run"], image=ENC_IMG)
    enc = open(os.path.join(sd, REF_FILE), "rb").read()
    b.check(name, enc[0x1400:0x2400] == bytes(0x1000), "dump chiffre : zone ExeFS du .crh pas vide")
    ref_fix(b, name, "given.crh", crh)
    return "fichier .crh (format CRH1 v2) donne tel quel : copie dans gm9/out et utilise"


def sc_ref_refused(b, name):
    other_game = bytearray(open(IMG, "rb").read())
    other_game[0x108] ^= 0x10
    cia = os.path.join(OUT, "img", "locked.cia")
    subprocess.run([sys.executable, "-I", os.path.join(ROOT, "bench", "make_cia.py"), IMG, cia, "--parts", "0"],
                   check=True)
    locked = bytearray(open(cia, "rb").read())
    locked[0x2040 + 0xB04 + 7] |= 1  # contenu 0 chiffre : le banc n'a aucune cle de titre
    cases = [("other_game.3ds", bytes(other_game), "Another game"),
             ("other_version.3ds", open(OTHER_IMG, "rb").read(), "version"),
             ("notes.txt", b"rien a voir\n" * 100, "Not a .3ds"),
             ("dump_encrypted.3ds", open(ENC_IMG, "rb").read(), "the cartridge image is not"),
             ("locked.cia", bytes(locked), "no title key")]
    for fname, data, why in cases:
        sd = b.fresh_sd(name + "_" + fname.split(".")[0])
        r = b.run(sd, cfg="reference=1", args=["--make-ref", put_file(sd, None, fname, data)])
        b.check(name, "MAKE_REF 0" in r.out and why in r.out, "%s accepte ou mal explique : %s" % (fname, r.out[:500]))
        b.check(name, r.result == 0xFFFFFFFB and not os.path.exists(os.path.join(sd, REF_FILE)),
                "%s : resultat %X" % (fname, r.result))
    sd = b.fresh_sd(name + "_garbage")
    os.makedirs(os.path.join(sd, "gm9", "out"), exist_ok=True)
    open(os.path.join(sd, REF_FILE), "wb").write(b"CRH1" + bytes(0x3000))
    r = b.run(sd, cfg="reference=1")
    b.check(name, r.result == 0xFFFFFFFB and "Not a valid reference" in r.out, "crh abime : %X" % r.result)
    return ("autre jeu, autre version, fichier quelconque, dump chiffre pour une image dechiffree, CIA sans cle, "
            ".crh abime : refuses avec un message, rien de fait")


def sc_ref_bad_hash(b, name):
    sd = b.fresh_sd(name)
    src = put_file(sd, IMG, "dump.3ds")
    b.run(sd, args=["--make-ref", src, "--no-run"])
    p = os.path.join(sd, REF_FILE)
    crh = bytearray(open(p, "rb").read())
    wrong, _ = code_sectors(b, 0x302, 1)  # un secteur sain, juste apres les 2 secteurs abimes
    crh[0x2400 + 8 * (wrong // SECTOR)] ^= 0xFF
    open(p, "wb").write(crh)
    r, rep, line = ref_fix(b, name, None, None, sd=sd)
    b.check(name, "REFERENCE DOES NOT FIT" in rep, "erreur de la reference non signalee : %s" % rep[-400:])
    return "reference fausse sur un secteur : le hachage du bloc tranche, bloc FIXED, ecart signale"


def sc_ref_dead(b, name):
    """Le cas de la cartouche de Victor : des secteurs morts (toujours la meme valeur fausse) ou
    jamais justes, dont un dans un bloc de table L2. Avec la reference : les 128 blocs sous la
    table sont verifies secteur par secteur, la table est refaite, les secteurs justes sont gardes
    d'une passe a l'autre, un bloc aux secteurs figes est declare UNFIXABLE sans attendre."""
    sec = lambda kind, i, k: b.unit(kind, 0, i)["abs_offset"] + k * SECTOR
    z = b.unit("l3", 0, 900)
    pass1 = [fault("stuck", sec("l3", 700, 2), SECTOR), fault("changing", sec("l3", 700, 3), SECTOR),
             fault("stuck", sec("l3", 800, 4), 2 * SECTOR), fault("changing", sec("l3", 900, 1), SECTOR),
             fault("stuck", sec("l2", 3, 6), SECTOR), fault("changing", sec("l2", 3, 7), SECTOR)]
    sd = b.fresh_sd(name)
    cfg = "reference=1;rescue=1;autoskip=1;retries=100;debug=1"
    r = b.run(sd, cfg=cfg, sim=pass1, args=["--make-ref", put_file(sd, IMG, "dump.3ds")])
    b.common(name, r)
    rep = r.glob_text("report_")
    verdicts = {(k, int(i)): v for v, k, i in re.findall(r"\] (\w+)\s+(l[23]) p0 #(\d+) ", rep)}
    c = r.counts()
    b.check(name, c["unverifiable"] == 0, "blocs sous la table L2 non verifies : %s" % c)
    b.check(name, verdicts.get(("l3", 800)) == "UNFIXABLE", "secteurs figes : %s" % verdicts.get(("l3", 800)))
    att = report_line(rep, "UNFIXABLE", "l3 p0 #800")
    b.check(name, att is not None and att[0] <= 60, "UNFIXABLE apres %s essais" % (att,))
    sk = report_line(rep, "SKIPPED", "l3 p0 #700")
    b.check(name, sk is not None and sk[0] > 300, "2 secteurs sur 8 : un quart d'essai par tour : %s" % (sk,))
    b.check(name, "sectors 3-4 of 8 still wrong" in rep, "secteurs faux absents du rapport")
    b.check(name, re.search(r"REBUILT\s+l2 p0 #3 ", rep) is not None, "table L2 non refaite : %s" % rep[-600:])
    diff = b.rescue_diff(r) or []
    allowed = [(sec("l3", 700, 2), sec("l3", 700, 4)), (sec("l3", 800, 4), sec("l3", 800, 6)),
               (sec("l3", 900, 1), sec("l3", 900, 2))]
    b.check(name, all(any(a <= s and e <= z_ for a, z_ in allowed) for s, e in diff),
            "image de secours : ecarts hors des secteurs morts : %s" % diff[:4])
    missing = re.findall(r"^\s+([0-9A-F]{10}) - ([0-9A-F]{10})$", r.text("rescue.txt") or "", re.M)
    b.check(name, sum(int(e, 16) - int(s, 16) for s, e in missing) == 5 * SECTOR,
            "rescue.txt : manque %s" % missing)

    # passe 2 (Retry) : le secteur 1 de #900 se lit juste parfois, son voisin 2 est mort a son tour ;
    # le secteur 2 garde de la passe 1 complete le bloc
    pass2 = pass1[:3] + pass1[4:] + [fault("flaky", sec("l3", 900, 1), SECTOR, 500),
                                     fault("changing", sec("l3", 900, 2), SECTOR)]
    r2 = b.run(sd, cfg=cfg.replace("reference=1", "reference=1;mode=1"), sim=pass2, time_base=3600)
    b.common(name, r2)
    rep2 = r2.glob_text("report_")
    b.check(name, re.search(r"RESCUED\s+l3 p0 #900 .*sectors of earlier passes", rep2) is not None,
            "passe 2 : #900 pas complete avec la passe 1 : %s" % rep2[-800:])
    diff2 = b.rescue_diff(r2) or []
    b.check(name, not any(z["abs_offset"] <= s < z["abs_offset"] + z["size"] for s, e in diff2),
            "passe 2 : #900 encore faux dans l'image : %s" % diff2[:4])
    return ("table L2 morte refaite, 128 blocs verifies par la reference ; secteurs figes : UNFIXABLE en %d essais ; "
            "passe 2 : bloc complete avec un secteur de la passe 1" % (att or [0])[0])


def sc_ref_preflight(b, name):
    sd = b.fresh_sd(name)
    src = put_file(sd, IMG, "dump.3ds")
    r = b.run(sd, args=["--preflight", "--no-run", "--select", src, "--keys", "R,R,DOWN,A,UP,A"])
    b.common(name, r)
    cfg = re.search(r"^CONFIG: (.*)$", r.out, re.M).group(1)
    b.check(name, os.path.exists(os.path.join(sd, REF_FILE)), "pas de .crh apres l'ecran")
    b.check(name, "reference=1" in open(os.path.join(sd, "gm9", "out", "fixer.cfg")).read(),
            "mode reference pas enregistre (%s)" % cfg)
    return "ecran Reference : choix du fichier, reference faite, mode reference active et enregistre"


SCENARIOS = [
    ("clean", sc_clean), ("heal_l3", sc_heal_l3), ("stuck_l3", sc_stuck_l3), ("code_heal", sc_code_heal),
    ("code_flaky", sc_code_flaky), ("near_miss", sc_near_miss), ("known_rescue", sc_known_rescue),
    ("short", sc_short),
    ("l2_stuck", sc_l2_stuck), ("l1_stuck", sc_l1_stuck), ("exefs_hdr", sc_exefs_hdr), ("ncch_hdr", sc_ncch_hdr),
    ("resume", sc_resume), ("cart_stopped", sc_cart_stopped), ("retry", sc_retry),
    ("resume_retry", sc_resume_retry), ("resume_bad", sc_resume_bad), ("resume_garbage", sc_resume_garbage),
    ("resume_early", sc_resume_early), ("list_commit", sc_list_commit),
    ("many_bad", sc_many_bad), ("cfg_shrink", sc_cfg_shrink), ("retry_no_list", sc_retry_no_list),
    ("until_stable", sc_until_stable), ("scan", sc_scan), ("options", sc_options),
    ("until_stable_max", sc_until_stable_max), ("preflight", sc_preflight), ("ref_image", sc_ref_image), ("ref_encrypted", sc_ref_encrypted),
    ("ref_cia", sc_ref_cia), ("ref_crh", sc_ref_crh), ("ref_refused", sc_ref_refused),
    ("ref_bad_hash", sc_ref_bad_hash), ("ref_dead", sc_ref_dead), ("ref_preflight", sc_ref_preflight),
]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--only", help="scenarios a lancer, separes par des virgules")
    ap.add_argument("--keep", action="store_true", help="garder bench/out/runs")
    args = ap.parse_args()
    if not os.path.exists(BIN):
        sys.exit("lancer d'abord : bash bench/build.sh")
    tool = lambda name: os.path.join(ROOT, "bench", name)
    if not os.path.exists(IMG):
        os.makedirs(os.path.dirname(IMG), exist_ok=True)
        subprocess.run([sys.executable, "-I", tool("make_image.py"), "--out", IMG, "--manifest", MANIFEST], check=True)
    if not os.path.exists(ENC_IMG):
        subprocess.run([sys.executable, "-I", tool("encrypt_image.py"), IMG, ENC_IMG], check=True)
    if not os.path.exists(OTHER_IMG):
        subprocess.run([sys.executable, "-I", tool("make_image.py"), "--out", OTHER_IMG, "--seed", "2"], check=True)
    b = Bench(args.keep)
    only = set(args.only.split(",")) if args.only else None
    for name, fn in SCENARIOS:
        if only and name not in only:
            continue
        t0 = time.time()
        before = len(b.failures)
        try:
            summary = fn(b, name)
        except Exception as e:  # un plantage du scenario compte comme un echec
            b.failures.append("%s: %s" % (name, e))
            summary = "PLANTAGE"
        ok = len(b.failures) == before
        print("%-13s %-5s %5.1fs  %s" % (name, "OK" if ok else "ECHEC", time.time() - t0, summary), flush=True)
    if b.failures:
        print("\n%d echec(s) :" % len(b.failures))
        for f in b.failures:
            print("  - " + f)
        sys.exit(1)
    if not args.keep:
        shutil.rmtree(os.path.join(OUT, "runs"), ignore_errors=True)
    print("\nTous les scenarios passent.")


if __name__ == "__main__":
    main()
