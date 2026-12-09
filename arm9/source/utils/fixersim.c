#include "fixersim.h"

#ifdef FIXER_SIM

#include "vff.h"
#include "timer.h"
#include "command_ctr.h"

// Fault injection, config file OUTPUT_PATH "/fixer_sim.cfg": `seed=1`, then one
// `fault=<mode> <offset> <size> [p1] [p2]` line per damaged range (up to
// SIM_MAX_FAULTS), e.g. `fault=heal 0x001A0000 0x2000 300 40`. Probabilities are
// per mille, per sector read. Modes:
//   stuck            the same wrong data on every read (never heals)
//   changing         different wrong data on every read (never right)
//   recover N        wrong for the first N reads of each sector, then right
//   flaky Q          wrong with probability Q, right otherwise (never heals)
//   heal Q R         like flaky, healed for good after R refreshes of the sector
//   stuckheal R      the same wrong data until R refreshes, then right
//   short Q          the card ends the transfer early (error) with probability Q
//   fail             read error (cartridge not answering)
//   slow D           wait D ms, then read error
//   weak Q R         plain reads wrong (always the same data); a read right after
//                    a refresh is right with probability Q; healed for good
//                    after R refreshes (0: never)
//   garbage          random bytes on every read (nothing to vote on)
//   noisy Q          12 weak bits per sector, each wrong with probability Q on
//                    every read (at least one wrong): what a vote can rebuild
// The v2.00 keys (mode=, offset=, size=, fail_reads=, delay_ms=) still work.
#define SIM_CFG_PATH    OUTPUT_PATH "/fixer_sim.cfg"
#define SIM_CFG_MAX     2048
#define SIM_MAX_FAULTS  8
#define SIM_SECTOR      0x200
#define SIM_MAX_SECTORS 0x40000u    // per fault range (128 MB)
#define SIM_MAX_DELAY   60000

typedef enum {
    SIM_OFF = 0, SIM_STUCK, SIM_CHANGING, SIM_RECOVER, SIM_FLAKY, SIM_HEAL,
    SIM_STUCKHEAL, SIM_SHORT, SIM_FAIL, SIM_SLOW, SIM_WEAK, SIM_GARBAGE, SIM_NOISY, SIM_MODES
} SimMode;

#define SIM_NOISY_BITS  12

static const char* sim_names[SIM_MODES] = { "off", "stuck", "changing", "recover", "flaky", "heal",
    "stuckheal", "short", "fail", "slow", "weak", "garbage", "noisy" };

typedef struct {
    SimMode mode;
    u64 offset, size;
    u32 p1, p2;
    u16* reads;         // per sector: reads seen (saturating)
    u16* refreshes;     // per sector: refreshes received (saturating)
} SimFault;

static SimFault faults[SIM_MAX_FAULTS];
static u32 n_faults = 0;
static u32 rng = 1;
static bool cfg_found = false;
static char status[96];

static u32 sim_rand(u32* r) { // xorshift32
    *r ^= *r << 13;
    *r ^= *r >> 17;
    *r ^= *r << 5;
    return *r;
}

static SimMode sim_mode_from(const char* s) {
    for (u32 i = 0; i < SIM_MODES; i++)
        if (!strncmp(s, sim_names[i], strlen(sim_names[i])) &&
            ((s[strlen(sim_names[i])] == 0) || (s[strlen(sim_names[i])] == ' '))) return (SimMode) i;
    return SIM_OFF;
}

static u64 sim_num(const char** s) {
    u64 v = 0;
    while ((**s == ' ') || (**s == '\t')) (*s)++;
    if (((*s)[0] == '0') && (((*s)[1] == 'x') || ((*s)[1] == 'X'))) {
        *s += 2;
        while (isxdigit((unsigned char) **s)) {
            u32 d = isdigit((unsigned char) **s) ? (u32) (**s - '0') : (u32) (tolower((unsigned char) **s) - 'a' + 10);
            v = (v << 4) | d;
            (*s)++;
        }
    } else while (isdigit((unsigned char) **s)) v = (v * 10) + (u64) (*(*s)++ - '0');
    return v;
}

static void sim_free(void) {
    for (u32 i = 0; i < n_faults; i++) {
        free(faults[i].reads);
        free(faults[i].refreshes);
    }
    memset(faults, 0, sizeof(faults));
    n_faults = 0;
}

static void sim_add(SimMode mode, u64 offset, u64 size, u32 p1, u32 p2) {
    if ((mode == SIM_OFF) || !size || (n_faults >= SIM_MAX_FAULTS)) return;
    SimFault* f = faults + n_faults++;
    u32 nsec = (u32) min((size + SIM_SECTOR - 1) / SIM_SECTOR, (u64) SIM_MAX_SECTORS);
    f->mode = mode;
    f->offset = offset;
    f->size = (u64) nsec * SIM_SECTOR < size ? (u64) nsec * SIM_SECTOR : size;
    f->p1 = p1;
    f->p2 = p2;
    f->reads = (u16*) calloc(nsec, sizeof(u16));
    f->refreshes = (u16*) calloc(nsec, sizeof(u16));
    if ((mode == SIM_SLOW) && (f->p1 > SIM_MAX_DELAY)) f->p1 = SIM_MAX_DELAY;
}

static void sim_parse_line(char* key, const char* val, SimFault* legacy) {
    if (!strcmp(key, "seed")) { rng = (u32) sim_num(&val); if (!rng) rng = 1; }
    else if (!strcmp(key, "fault")) {
        SimMode mode = sim_mode_from(val);
        while (*val && (*val != ' ')) val++;
        u64 off = sim_num(&val), size = sim_num(&val);
        u32 p1 = (u32) sim_num(&val), p2 = (u32) sim_num(&val);
        sim_add(mode, off, size, p1, p2);
    }
    else if (!strcmp(key, "mode")) legacy->mode = sim_mode_from(val);
    else if (!strcmp(key, "offset")) legacy->offset = sim_num(&val);
    else if (!strcmp(key, "size")) legacy->size = sim_num(&val);
    else if (!strcmp(key, "fail_reads")) legacy->p1 = (u32) sim_num(&val);
    else if (!strcmp(key, "delay_ms") && (legacy->mode == SIM_SLOW)) legacy->p1 = (u32) sim_num(&val);
}

void FixerSim_LoadConfig(void) {
    char buf[SIM_CFG_MAX];
    UINT br = 0;
    FIL file;
    SimFault legacy = { 0 };
    sim_free();
    rng = 1;
    cfg_found = (fvx_open(&file, SIM_CFG_PATH, FA_READ | FA_OPEN_EXISTING) == FR_OK);
    if (cfg_found) {
        if (fvx_read(&file, buf, sizeof(buf) - 1, &br) != FR_OK) br = 0;
        fvx_close(&file);
    }
    buf[br] = 0;
    for (char* p = buf; *p; ) {
        char* eol = strchr(p, '\n');
        if (eol) *eol = 0;
        char* eq = strchr(p, '=');
        if (eq) {
            *eq = 0;
            char* v = eq + 1;
            char* e = v + strlen(v);
            while ((e > v) && ((e[-1] == '\r') || (e[-1] == ' '))) *--e = 0;
            sim_parse_line(p, v, &legacy);
        }
        if (!eol) break;
        p = eol + 1;
    }
    sim_add(legacy.mode, legacy.offset, legacy.size, legacy.p1, 0);
    snprintf(status, sizeof(status), !cfg_found ? "config NOT FOUND" : n_faults ?
        "%lu fault range(s), first: %s" : "found, no fault", n_faults, n_faults ? sim_names[faults[0].mode] : "");
}

const char* FixerSim_Status(void) {
    return status;
}

static void sim_garble(u8* p, u32 len, u32 seed) {
    u32 r = seed | 1;
    for (u32 k = 0; k < 4; k++) { // a few flipped bits, like real NAND errors
        sim_rand(&r);
        p[r % len] ^= (u8) (1u << ((r >> 8) & 7));
    }
}

static bool sim_chance(u32 permille) {
    return (sim_rand(&rng) % 1000) < permille;
}

// What this fault does to one sector read. Returns true if the data is wrong;
// *pattern says how (0: random each time).
static bool sim_sector_bad(SimFault* f, u32 s, bool refreshed, u32* pattern) {
    if (f->reads[s] < 0xFFFF) f->reads[s]++;
    if (refreshed && (f->refreshes[s] < 0xFFFF)) f->refreshes[s]++;
    *pattern = 0;
    switch (f->mode) {
        case SIM_STUCK:     *pattern = 0x9E3779B9u * (s + 1); return true;
        case SIM_CHANGING:  return true;
        case SIM_RECOVER:   return f->reads[s] <= f->p1;
        case SIM_FLAKY:     return sim_chance(f->p1);
        case SIM_HEAL:      return (f->refreshes[s] < f->p2) && sim_chance(f->p1);
        case SIM_STUCKHEAL: *pattern = 0x85EBCA6Bu * (s + 1); return f->refreshes[s] < f->p1;
        case SIM_WEAK:      *pattern = 0xC2B2AE35u * (s + 1);
                            if (f->p2 && (f->refreshes[s] >= f->p2)) return false;
                            return !refreshed || !sim_chance(f->p1);
        case SIM_GARBAGE:   return true;
        case SIM_NOISY:     *pattern = 0x27D4EB2Fu * (s + 1); return true;
        default:            return false;
    }
}

static void sim_noisy(u8* p, u32 len, u32 seed, u32 permille) {
    bool any = false;
    for (u32 k = 0, r = seed | 1; k < SIM_NOISY_BITS; k++) {
        u32 at = sim_rand(&r); // the weak bits sit at the same place on every read
        if (!sim_chance(permille) && (any || (k + 1 < SIM_NOISY_BITS))) continue;
        p[at % len] ^= (u8) (1u << ((at >> 8) & 7));
        any = true;
    }
}

static void sim_corrupt(const SimFault* f, u8* p, u32 len, u32 pattern) {
    if (f->mode == SIM_GARBAGE) for (u32 i = 0; i < len; i++) p[i] = (u8) sim_rand(&rng);
    else if (f->mode == SIM_NOISY) sim_noisy(p, len, pattern, f->p1);
    else sim_garble(p, len, pattern ? pattern : sim_rand(&rng));
}

static int sim_apply(SimFault* f, u8* buf, u32 size, u64 off, bool refreshed, u32* flags) {
    u64 a = max(off, f->offset), b = min(off + size, f->offset + f->size);
    if (a >= b) return 0;
    if (f->mode == SIM_FAIL) return 1;
    if (f->mode == SIM_SLOW) { wait_msec(f->p1); return 1; }
    if (f->mode == SIM_SHORT) {
        if (!sim_chance(f->p1)) return 0;
        if (flags) *flags |= CTR_RF_SHORT;
        return 1;
    }
    for (u64 s = (a - f->offset) / SIM_SECTOR; f->offset + (s * SIM_SECTOR) < b; s++) {
        u32 pattern = 0;
        if (!sim_sector_bad(f, (u32) s, refreshed, &pattern)) continue;
        u64 sa = max(f->offset + (s * SIM_SECTOR), off), sb = min(f->offset + ((s + 1) * SIM_SECTOR), off + size);
        sim_corrupt(f, buf + (sa - off), (u32) (sb - sa), pattern);
    }
    return 0;
}

int FixerSim_FilterRead(int fr, void* buffer, u32 size, u64 abs_offset, bool refreshed, u32* flags) {
    if (fr != 0) return fr; // never mask a real read error
    for (u32 i = 0; i < n_faults; i++)
        if (sim_apply(faults + i, (u8*) buffer, size, abs_offset, refreshed, flags)) return 1;
    return 0;
}

#endif // FIXER_SIM
