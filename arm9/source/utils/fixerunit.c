// Cartridge Fixer: reading, checking and repairing one block. A bad block is
// re-read with a cartridge refresh (0xC5) before every sector, which lets the
// chip rewrite data its error correction can still recover.

#include "fixer_int.h"
#include "fixerui.h"
#include "fixersim.h"
#include "command_ctr.h"
#include "sha.h"
#include "hid.h"
#include "timer.h"

extern bool force_refresh;

#define FIX_CHUNK              0x100000u  // largest plain read (the cart driver's own unit)
#define FIX_HASH_CHUNK         0x10000u   // decrypt + hash scratch
#define FIX_MAX_TIMEOUTS       3          // watchdog hits before the cart is restarted
#define FIX_FORGIVE_AFTER      200        // good reads that forgive earlier timeouts (and restarts)
#define FIX_MAX_RESTARTS       3          // slot restarts in a row before the cart counts as gone
#define FIX_RESTART_PAUSE_MS   2000       // rest before a restart, longer each time
#define FIX_MAX_XFER_ERRORS    32         // short/failed transfers in a row: unreadable
#define FIX_MAX_UNSTABLE       32         // sectors whose values are tracked
#define FIX_MAX_VARIANTS       4          // values kept per tracked sector
#define FIX_TARGETED_PER_FULL  16         // targeted re-reads between two full re-reads
#define FIX_MAX_COMBOS         256
#define FIX_MAX_COMBO_BYTES    (64u << 20)
#define FIX_MAX_BUDGET_RESETS  3
#define FIX_BATCH_BYTES        0x40000u   // batched read for runs of small blocks
#define FIX_RETRY_SECTORS      8          // re-reading this many sectors costs one retry
#define FIX_OVERRULE_EVERY     64         // rounds between two checks that the reference is not wrong
#define FIX_KEYSTREAM_MAX      0x10000u   // spans up to this size get their keystream cached
#define FIX_VOTE_SECTORS       8          // blocks up to this many sectors are put to the vote
#define FIX_VOTE_FIRST         16         // first vote after this many wrong reads, then at each doubling
#define FIX_VOTE_JUDGE         64         // wrong reads before a vote can be given up
#define FIX_VOTE_HOPELESS      64         // doubtful bits past which wrong reads are not a few weak bits

typedef enum {
    RD_OK = 0,
    RD_EOF,         // fewer bytes than asked without an error: past the image end
    RD_UNREADABLE,  // transfer errors on every try
    RD_STOP,        // cartridge stopped responding, or B pressed
} ReadStatus;

typedef struct {
    u32 timeouts;
    u32 goods;
} ReadGuard;

typedef struct {
    u32 sector;
    u32 n;
    u8 data[FIX_MAX_VARIANTS][FIX_SECTOR];
} SectorValues;

typedef struct {
    const FixUnit* u;
    u64 span_off;       // sector-aligned read range
    u32 span_len;
    u32 head;           // u->off - span_off
    u32 nsec;
    u8* raw;            // last data read (encrypted, as on the cartridge)
    u8* prev;           // previous full read (NULL: no sector tracking)
    SectorValues* vals; // tracked unstable sectors
    u32 n_vals;
    bool overflow;      // too many unstable sectors to track
    bool new_value;     // a tracked sector showed a value not seen before
    ReadGuard guard;
    u32 attempts;
    u32 tries;          // counted against the retry limit, over all its fresh starts
    u32 full_reads, targeted_reads, combos_tried;
    bool captured;
    u8* good;           // right data of the span, as on the cartridge (NULL: not known)
    u8* refh;           // else, the reference's hash of each sector of the span
    u8* bad;            // with either: per sector, 1 until it reads right
    u16* same;          // with either: per sector, the same wrong data this many times in a row
    bool marked;        // `bad` was filled from a read
    u32 n_bad;
    bool good_saved;    // `good` came from the rescue image (an earlier pass)
    bool from_rescue;   // some sectors an earlier pass read right came from the rescue image
    bool ref_used, ref_unfit;
    u32 near_misses;
    u32 found_at;       // the read that completed the right data (0: not found by reading)
    u32 changes;        // re-reads of a wrong sector that gave other wrong data
    u8* ks;             // reference of decrypted data: the span's keystream (checks without the cipher)
    FixVote** votes;    // per sector: its wrong reads bit by bit (NULL: no voting)
    u32 voted;          // sectors (with the reference) or blocks rebuilt by vote
    u32 vote_tried;     // candidates the votes checked
    u32 vote_last;      // reads of the last whole-block vote (no reference)
} FixWork;

typedef struct {
    FixCtx* fx;
    const FixWork* w;
    u32 s;
} VoteCtx;

static u8* scratch = NULL;

static bool fx_scratch(void) {
    if (!scratch) scratch = (u8*) malloc(FIX_HASH_CHUNK);
    return scratch != NULL;
}

const char* FixKindName(UnitKind kind) {
    static const char* names[UK_COUNT] = { "exthdr", "exefs_hdr", "romfs_hdr", "exefs", "l1", "l2", "l3", "ncch" };
    volatile u32 k = kind; // LTO drops a plain range check; corrupted values were seen on a console
    return (k < UK_COUNT) ? names[k] : "?";
}

const char* FixResultName(UnitResult r) {
    static const char* names[UR_COUNT] = { "OK", "FIXED", "RESCUED", "UNFIXABLE", "SKIPPED",
        "SHORT", "UNREADABLE", "UNVERIFIABLE", "BAD", "ABORTED", "STOPPED" };
    volatile u32 v = r; // same: never index with an unchecked value
    return (v < UR_COUNT) ? names[v] : "?";
}

void FixDecrypt(FixCtx* fx, void* buf, u32 rel, u32 size, UnitKind kind) {
    // ExeFS file keys depend on the file names, so those need the ExeFS header
    ExeFsHeader* exefs = ((kind == UK_EXEFS_HDR) || (kind == UK_EXEFS_FILE)) ? &fx->exefs : NULL;
    DecryptNcch(buf, rel, size, &fx->ncch, exefs);
}

bool FixShouldStop(FixCtx* fx) {
    if (!fx->aborted && CheckButton(BUTTON_B)) fx->aborted = true;
    return fx->aborted || fx->cart_stopped;
}

// A stalled cartridge is restarted (see fixercart.c), a few times in a row at
// most; it must come back with the same ID and this image's header.
static bool fx_cart_restart(FixCtx* fx) {
    NcsdHeader h;
    while (fx->cart_id && (fx->restarts_in_row < FIX_MAX_RESTARTS) && !FixShouldStop(fx)) {
        UINT br = 0;
        fx->restarts_in_row++;
        fx->restart_goods = 0;
        FixFiles_Debug(fx, "cartridge not answering: slot restart %lu of %lu\n", fx->restarts_in_row,
            (u32) FIX_MAX_RESTARTS);
        FixerUI_SetStep(STR_FIXER_CART_RESTART, fx->restarts_in_row, FIX_MAX_RESTARTS);
        FixerUI_Heartbeat();
        FixerUI_Tick();
        wait_msec(FIX_RESTART_PAUSE_MS * fx->restarts_in_row);
        bool back = (FixCart_Restart() == fx->cart_id) && (fvx_lseek(&fx->file, 0) == FR_OK) &&
            (fvx_read(&fx->file, &h, sizeof(h), &br) == FR_OK) && (br == sizeof(h)) && (h.mediaId == fx->media_id);
        CTR_TakeReadFlags();
        FixerUI_SetStep(NULL, 0, 0);
        if (back) {
            fx->st.cart_restarts++;
            return true;
        }
    }
    return false;
}

// Retries transfer errors. Timeouts (5 s each) are only forgiven after a long run
// of good reads, so a cartridge that alternates good and dead reads still ends the pass.
static ReadStatus fu_read(FixCtx* fx, ReadGuard* g, void* buf, u64 off, u32 size, bool refresh) {
    u32 xfer_errors = 0;
    while (!FixShouldStop(fx)) {
        UINT br = 0;
        FixerUI_Heartbeat();
        CTR_TakeReadFlags();
        force_refresh = refresh;
        FRESULT fr = fvx_lseek(&fx->file, off);
        if (fr == FR_OK) fr = fvx_read(&fx->file, buf, size, &br);
        force_refresh = false;
        u32 flags = CTR_TakeReadFlags();
        if (FixerSim_FilterRead((int) fr, buf, size, off, refresh, &flags) == FR_OK) {
            if (g->timeouts && (++g->goods >= FIX_FORGIVE_AFTER)) g->timeouts = g->goods = 0;
            if (fx->restarts_in_row && (++fx->restart_goods >= FIX_FORGIVE_AFTER)) fx->restarts_in_row = 0;
            return (br != size) ? RD_EOF : RD_OK;
        }
        fx->st.transfer_errors++;
        if ((flags & CTR_RF_SHORT) && !(flags & CTR_RF_TIMEOUT)) {
            if (++xfer_errors >= FIX_MAX_XFER_ERRORS) return RD_UNREADABLE;
            continue;
        }
        g->goods = 0;
        FixerUI_Tick();
        if (++g->timeouts >= FIX_MAX_TIMEOUTS) {
            if (fx_cart_restart(fx)) {
                g->timeouts = g->goods = 0;
                continue;
            }
            if (!fx->aborted) fx->cart_stopped = true;
            break;
        }
    }
    return RD_STOP;
}

u32 FixReadPlain(FixCtx* fx, void* buf, u64 off, u32 size) {
    ReadGuard g = { 0 };
    for (u32 done = 0; done < size; done += FIX_CHUNK) {
        u32 n = min(FIX_CHUNK, size - done);
        if (fu_read(fx, &g, (u8*) buf + done, off + done, n, false) != RD_OK) return 1;
        FixerUI_Tick();
    }
    return 0;
}

bool FixHashBlock(FixCtx* fx, const u8* data, u32 rel, u32 size, UnitKind kind, u8* out) {
    if (!fx_scratch()) return false;
    sha_init(SHA256_MODE);
    for (u32 i = 0; i < size; i += FIX_HASH_CHUNK) {
        u32 n = min(FIX_HASH_CHUNK, size - i);
        memcpy(scratch, data + i, n);
        FixDecrypt(fx, scratch, rel + i, n, kind);
        sha_update(scratch, n);
    }
    sha_get(out);
    return true;
}

bool FixCheckBlock(FixCtx* fx, const u8* data, u32 rel, u32 size, UnitKind kind, const u8* expected) {
    u8 h[32];
    return FixHashBlock(fx, data, rel, size, kind, h) && (memcmp(h, expected, 32) == 0);
}

// Sector s of the span holding `data` (as on the cartridge): does it match the reference?
static bool fx_ref_right(FixCtx* fx, const FixWork* w, u32 s, const u8* data) {
    static u8 plain[FIX_SECTOR] __attribute__((aligned(32)));
    if (!w->ks) return FixRef_SectorRight(fx, data, w->u->ncch_rel - w->head + (s * FIX_SECTOR), w->u->kind,
        w->refh + (s * fx->ref_hash_size));
    const u8* k = w->ks + (s * FIX_SECTOR);
    for (u32 i = 0; i < FIX_SECTOR; i++) plain[i] = data[i] ^ k[i];
    return FixRef_PlainRight(fx, plain, w->refh + (s * fx->ref_hash_size));
}

// With the right data, only the bytes of the block count (the span can run past
// its end); with reference hashes, the whole sector (see fx_settle_edges).
static bool fx_sector_right(FixCtx* fx, const FixWork* w, u32 s) {
    if (!w->good) return fx_ref_right(fx, w, s, w->raw + (s * FIX_SECTOR));
    u32 a = max(s * FIX_SECTOR, w->head), b = min((s + 1) * FIX_SECTOR, w->head + w->u->size);
    return (a >= b) || !memcmp(w->raw + a, w->good + a, b - a);
}

static bool fx_matches(FixCtx* fx, FixWork* w) {
    if (w->u->ref_only) { // its hash entry cannot be trusted: every sector must match the reference
        if (!w->refh) return false;
        for (u32 s = 0; s < w->nsec; s++)
            if (!fx_sector_right(fx, w, s)) return false;
        return true;
    }
    return FixCheckBlock(fx, w->raw + w->head, w->u->ncch_rel, w->u->size, w->u->kind, w->u->expected);
}

static SectorValues* fx_values_of(FixWork* w, u32 sector, bool create) {
    for (u32 i = 0; i < w->n_vals; i++)
        if (w->vals[i].sector == sector) return w->vals + i;
    if (!create) return NULL;
    if (!w->vals || (w->n_vals >= FIX_MAX_UNSTABLE)) {
        w->overflow = true;
        return NULL;
    }
    SectorValues* v = w->vals + w->n_vals++;
    v->sector = sector;
    v->n = 0;
    return v;
}

static void fx_keep_value(FixWork* w, SectorValues* v, const u8* data) {
    if (!v) return;
    for (u32 i = 0; i < v->n; i++)
        if (!memcmp(v->data[i], data, FIX_SECTOR)) return;
    if (v->n >= FIX_MAX_VARIANTS) return;
    memcpy(v->data[v->n++], data, FIX_SECTOR);
    w->new_value = true;
}

// Sectors that differ from the previous full read become tracked, with both
// values (either may be the right one). True if nothing changed.
static bool fx_compare_full(FixWork* w) {
    if (!w->prev) return false;
    bool same = true;
    for (u32 s = 0; s < w->nsec; s++) {
        u8* cur = w->raw + (s * FIX_SECTOR);
        u8* old = w->prev + (s * FIX_SECTOR);
        SectorValues* v = fx_values_of(w, s, false);
        if (v) fx_keep_value(w, v, cur);
        if (!memcmp(cur, old, FIX_SECTOR)) continue;
        same = false;
        if (!v) {
            v = fx_values_of(w, s, true);
            fx_keep_value(w, v, old);
            fx_keep_value(w, v, cur);
        }
        memcpy(old, cur, FIX_SECTOR);
    }
    return same;
}

static ReadStatus fx_read_sector(FixCtx* fx, FixWork* w, u32 s) {
    return fu_read(fx, &w->guard, w->raw + (s * FIX_SECTOR), w->span_off + (s * FIX_SECTOR), FIX_SECTOR, true);
}

static ReadStatus fx_full_read(FixCtx* fx, FixWork* w, bool refresh) {
    // with a refresh before every sector, as the original fixer did
    if (!refresh) return fu_read(fx, &w->guard, w->raw, w->span_off, w->span_len, false);
    for (u32 s = 0; s < w->nsec; s++) {
        ReadStatus st = fx_read_sector(fx, w, s);
        if (st != RD_OK) return st;
        if (!(s & 0x3F)) FixerUI_Tick();
    }
    return RD_OK;
}

static ReadStatus fx_targeted_read(FixCtx* fx, FixWork* w) {
    for (u32 i = 0; i < w->n_vals; i++) {
        ReadStatus st = fx_read_sector(fx, w, w->vals[i].sector);
        if (st != RD_OK) return st;
        fx_keep_value(w, w->vals + i, w->raw + (w->vals[i].sector * FIX_SECTOR));
    }
    return RD_OK;
}

// On a match the combination stays in w->raw.
static bool fx_try_combos(FixCtx* fx, FixWork* w) {
    if (!w->new_value || !w->n_vals || w->overflow) return false;
    w->new_value = false;
    u32 total = 1;
    for (u32 i = 0; i < w->n_vals; i++) {
        total *= w->vals[i].n;
        if (total > FIX_MAX_COMBOS) return false;
    }
    if ((total < 2) || ((u64) total * w->u->size > FIX_MAX_COMBO_BYTES)) return false;
    for (u32 c = 0; c < total; c++) {
        u32 k = c;
        for (u32 i = 0; i < w->n_vals; i++) {
            SectorValues* v = w->vals + i;
            memcpy(w->raw + (v->sector * FIX_SECTOR), v->data[k % v->n], FIX_SECTOR);
            k /= v->n;
        }
        w->combos_tried++;
        if (fx_matches(fx, w)) return true;
        if (!(c & 0xF)) {
            FixerUI_Heartbeat(); // hashing, not waiting on the cartridge
            FixerUI_Tick();
        }
    }
    return false;
}

static void fx_output(FixCtx* fx, const FixUnit* u, const u8* data, u8* out) {
    if (!out) return;
    memcpy(out, data, u->size);
    FixDecrypt(fx, out, u->ncch_rel, u->size, u->kind);
}

static void fx_capture(FixCtx* fx, FixWork* w, u8* out) {
    fx_output(fx, w->u, w->raw + w->head, out);
    FixRescue_Write(fx, w->span_off, w->raw, w->span_len, true);
    w->captured = true;
    w->found_at = w->attempts;
}

static bool fx_alloc_good(FixWork* w) {
    if (!w->good) w->good = (u8*) malloc(w->span_len);
    if (!w->bad) w->bad = (u8*) malloc(w->nsec);
    return w->good && w->bad;
}

// The right data from an earlier pass, checked against the block's hash first.
static bool fx_good_from_rescue(FixCtx* fx, FixWork* w, u8* out) {
    if (!fx->rescue_on || !FixRescue_Has(fx, w->span_off, w->span_len)) return false;
    if (!fx_alloc_good(w) || !FixRescue_Read(fx, w->span_off, w->good, w->span_len) ||
        !FixCheckBlock(fx, w->good + w->head, w->u->ncch_rel, w->u->size, w->u->kind, w->u->expected)) {
        free(w->good);
        free(w->bad);
        w->good = w->bad = NULL;
        return false;
    }
    fx_output(fx, w->u, w->good + w->head, out);
    w->captured = w->good_saved = true;
    return true;
}

// Reference hashes of decrypted data: the cipher is a keystream XOR, so the
// span's keystream is made once and every sector check is a hash alone (the
// cipher set up for each of the thousands of re-reads cost more than the read).
// Checked once against the cipher itself; no keystream if they differ.
static void fx_keystream(FixCtx* fx, FixWork* w) {
    static u8 test[FIX_SECTOR] __attribute__((aligned(32)));
    u32 rel = w->u->ncch_rel - w->head;
    if (!FixRef_Decrypts(fx) || (w->span_len > FIX_KEYSTREAM_MAX) || !(w->ks = (u8*) calloc(1, w->span_len))) return;
    FixDecrypt(fx, w->ks, rel, w->span_len, w->u->kind);
    for (u32 i = 0; i < FIX_SECTOR; i++) test[i] = (u8) (i * 7 + 1);
    FixDecrypt(fx, test, rel, FIX_SECTOR, w->u->kind);
    for (u32 i = 0; i < FIX_SECTOR; i++) {
        if (test[i] == (u8) ((i * 7 + 1) ^ w->ks[i])) continue;
        FixFiles_Debug(fx, "keystream check failed at %llX: sector checks go through the cipher\n", w->span_off);
        free(w->ks);
        w->ks = NULL;
        return;
    }
}

static bool fx_ref_hashes(FixCtx* fx, FixWork* w) {
    if (w->refh) return true;
    if (!fx->ref_on) return false;
    w->refh = (u8*) malloc(w->nsec * fx->ref_hash_size);
    if (!w->bad) w->bad = (u8*) malloc(w->nsec);
    if (w->refh && w->bad && FixRef_Hashes(fx, w->span_off, w->nsec, w->refh)) {
        fx_keystream(fx, w);
        return (w->ref_used = true);
    }
    free(w->refh);
    w->refh = NULL;
    return false;
}

// With reference hashes, a sector the block only partly covers also holds
// bytes of its neighbour: when only such sectors differ, the block's hash decides.
static void fx_settle_edges(FixCtx* fx, FixWork* w) {
    if (w->good || !w->n_bad || w->u->ref_only) return; // without a trusted hash, edges stay wrong
    for (u32 s = 0; s < w->nsec; s++)
        if (w->bad[s] && ((s * FIX_SECTOR) >= w->head) && (((s + 1) * FIX_SECTOR) <= w->head + w->u->size)) return;
    if (!fx_matches(fx, w)) return;
    memset(w->bad, 0, w->nsec);
    w->n_bad = 0;
}

static void fx_mark_bad(FixCtx* fx, FixWork* w) {
    w->n_bad = 0;
    for (u32 s = 0; s < w->nsec; s++) {
        w->bad[s] = !fx_sector_right(fx, w, s);
        w->n_bad += w->bad[s];
        if (w->same && !w->bad[s]) w->same[s] = 0;
    }
    w->marked = true;
    fx_settle_edges(fx, w);
}

// The reference may be wrong on a sector: the block's own hash overrules it.
static bool fx_hash_overrules(FixCtx* fx, FixWork* w) {
    if (!fx_matches(fx, w)) return false;
    w->ref_unfit = true;
    memset(w->bad, 0, w->nsec);
    w->n_bad = 0;
    return true;
}

// Counting a read's bits costs about as much as the read: not done once the
// right data is known.
static void fx_vote_add(FixWork* w, u32 s, const u8* data) {
    if (!w->votes || w->good) return;
    if (!w->votes[s]) w->votes[s] = FixVote_New();
    if (w->votes[s]) FixVote_Add(w->votes[s], data);
}

// Re-reads the sectors not right yet. *moved: one read right or showed new data;
// *turned: one read right.
static ReadStatus fx_bad_read(FixCtx* fx, FixWork* w, bool* moved, bool* turned) {
    *moved = *turned = false;
    for (u32 s = 0, done = 0; s < w->nsec; s++) {
        if (!w->bad[s]) continue;
        u8* dst = w->raw + (s * FIX_SECTOR);
        ReadStatus st = fx_read_sector(fx, w, s);
        if (st != RD_OK) return st;
        if (!(++done & 0x3F)) FixerUI_Tick();
        if (fx_sector_right(fx, w, s)) {
            w->bad[s] = 0;
            w->n_bad--;
            if (w->same) w->same[s] = 0;
            *moved = *turned = true;
            continue;
        }
        fx_vote_add(w, s, dst);
        if (w->prev) {
            u8* old = w->prev + (s * FIX_SECTOR);
            bool changed = memcmp(dst, old, FIX_SECTOR) != 0;
            if (changed) {
                *moved = true;
                w->changes++;
            }
            if (w->same) w->same[s] = changed ? 0 : (u16) min(w->same[s] + 1u, 0xFFFFu);
            memcpy(old, dst, FIX_SECTOR);
        }
    }
    fx_settle_edges(fx, w);
    return RD_OK;
}

static u32 fx_min_same(const FixWork* w) {
    u32 m = 0xFFFFFFFFu;
    for (u32 s = 0; s < w->nsec; s++)
        if (w->bad[s] && (w->same[s] < m)) m = w->same[s];
    return (m == 0xFFFFFFFFu) ? 0 : m;
}

// Counters of the repair loop (the original v2.00 rules: the stuck limit grows
// when the data moves again or the block reads right).
typedef struct {
    u32 stuck, stuck_max, stuck_cap;
    u32 retries, budget_resets;
    u32 confirm_left, targeted_since_full;
    u32 sector_reads;   // sectors re-read that did not add up to a retry yet
    bool confirming;
} RepairState;

static void fx_show(FixCtx* fx, FixWork* w, const RepairState* r, const char* status) {
    bool known = w->good || w->refh;
    FixerUiUnitState s = {
        .active = true, .attempt = r->retries, .retry_limit = fx->cfg.retries_before_skip,
        .stuck = r->confirm_left ? 0 : r->stuck, .stuck_max = r->stuck_max,
        .unstable = (known && w->marked) ? w->n_bad : w->n_vals, .confirm_left = r->confirm_left,
        .captured = w->captured, .bad = (known && w->marked) ? w->bad : NULL, .nsec = w->nsec,
        .status = status,
    };
    FixerUI_SetUnitState(&s);
    FixerUI_Tick();
}

static bool fx_alloc_work(FixWork* w, const FixUnit* u) {
    memset(w, 0, sizeof(FixWork));
    w->u = u;
    w->span_off = u->off & ~((u64) FIX_SECTOR - 1);
    w->head = (u32) (u->off - w->span_off);
    w->span_len = align(w->head + u->size, FIX_SECTOR);
    w->nsec = w->span_len / FIX_SECTOR;
    w->raw = (u8*) malloc(w->span_len);
    return (w->raw != NULL) && fx_scratch();
}

static void fx_free_work(FixWork* w) {
    free(w->raw);
    free(w->prev);
    free(w->vals);
    free(w->good);
    free(w->refh);
    free(w->bad);
    free(w->same);
    free(w->ks);
    for (u32 s = 0; w->votes && (s < w->nsec); s++) free(w->votes[s]);
    free(w->votes);
}

// The right data, if already saved, stays. RD_STOP: the caller tells aborted from stopped.
static UnitResult fx_read_failed(const FixWork* w, ReadStatus st) {
    if (w->captured && (st != RD_STOP)) return UR_RESCUED;
    return (st == RD_EOF) ? UR_SHORT : (st == RD_UNREADABLE) ? UR_UNREADABLE : UR_ABORTED;
}

// A wrong read: `skip` past the retry limit with autoskip (or Y held), else UR_COUNT (go on).
static UnitResult fx_retry_limit(FixCtx* fx, FixWork* w, RepairState* r, UnitResult skip, const char* status) {
    r->confirming = false;
    r->confirm_left = 0;
    if ((r->retries > fx->cfg.retries_before_skip) && (fx->cfg.autoskip || CheckButton(BUTTON_Y))) return skip;
    fx_show(fx, w, r, status);
    return UR_COUNT;
}

static UnitResult fx_on_mismatch(FixCtx* fx, FixWork* w, RepairState* r, bool full, bool same) {
    r->retries++;
    w->tries++;
    if (full && same) {
        if (++r->stuck >= r->stuck_max) return w->captured ? UR_RESCUED : UR_UNFIXABLE;
    } else if (full) {
        if (r->stuck && (r->stuck_max < r->stuck_cap)) r->stuck_max += 5;
        r->stuck = 0;
    }
    return fx_retry_limit(fx, w, r, w->captured ? UR_RESCUED : UR_SKIPPED,
        r->stuck ? STR_FIXER_UI_SAME_AGAIN : STR_FIXER_UI_WRONG_AGAIN);
}

// A round of sector re-reads left some sectors wrong. It costs the share of a
// retry it read (2 sectors: a quarter), never more than one; the block is stuck
// once every wrong sector gave the same data `stuck_max` times in a row.
static UnitResult fx_sectors_wrong(FixCtx* fx, FixWork* w, RepairState* r, u32 reread, bool moved) {
    r->sector_reads += min(reread, FIX_RETRY_SECTORS);
    r->retries += r->sector_reads / FIX_RETRY_SECTORS;
    w->tries += r->sector_reads / FIX_RETRY_SECTORS;
    r->sector_reads %= FIX_RETRY_SECTORS;
    r->stuck = w->same ? fx_min_same(w) : (moved ? 0 : r->stuck + 1);
    if (r->stuck >= r->stuck_max) return w->captured ? UR_RESCUED : UR_UNFIXABLE;
    return fx_retry_limit(fx, w, r, w->captured ? UR_RESCUED : UR_SKIPPED,
        r->stuck ? STR_FIXER_UI_SAME_AGAIN : STR_FIXER_UI_SECTORS_AGAIN);
}

// Voting, the way out for a sector the chip never gives right: at 16 wrong reads,
// then at each doubling, the bits' majority is checked, then its most doubtful
// bits both ways (more of them as the reads add up and the vote gets sharper).
static u32 fx_vote_doubt(u32 reads, bool cheap_check) {
    u32 k = (reads < 64) ? 0 : (reads < 128) ? 8 : (reads < 256) ? 10 : (reads < 512) ? 12 : 14;
    return cheap_check ? k : min(k, 8u); // a block hash (or the cipher) per candidate costs more
}

static inline bool fx_vote_due(u32 reads) {
    return (reads >= FIX_VOTE_FIRST) && !(reads & (reads - 1));
}

// Many doubtful bits after enough reads: the chip gives other data, not the right
// data with a few weak bits. Only the majority is checked, then the vote is over.
static inline bool fx_vote_hopeless(u32 reads, u32 doubtful) {
    return (reads >= FIX_VOTE_JUDGE) && (doubtful > FIX_VOTE_HOPELESS);
}

static void fx_vote_tick(void) {
    static u32 n = 0;
    if (++n & 0xFF) return;
    FixerUI_Heartbeat(); // hashing, not waiting on the cartridge
    FixerUI_Tick();
}

static bool fx_vote_check_sector(void* ctx, const u8* data) {
    const VoteCtx* c = (const VoteCtx*) ctx;
    fx_vote_tick();
    return fx_ref_right(c->fx, c->w, c->s, data);
}

static bool fx_vote_check_block(void* ctx, const u8* data) {
    const VoteCtx* c = (const VoteCtx*) ctx;
    fx_vote_tick();
    return FixCheckBlock(c->fx, data + c->w->head, c->w->u->ncch_rel, c->w->u->size, c->w->u->kind,
        c->w->u->expected);
}

// With the reference: each wrong sector on its own, against its hash.
static bool fx_vote_sectors(FixCtx* fx, FixWork* w) {
    static u8 cand[FIX_SECTOR] __attribute__((aligned(32)));
    bool any = false;
    if (!w->votes || w->good || !w->refh) return false;
    bool cheap = w->ks || !FixRef_Decrypts(fx);
    for (u32 s = 0; s < w->nsec; s++) {
        u32 n = FixVote_Reads(w->votes[s]);
        if (!w->bad[s] || !FixVote_Open(w->votes[s]) || !fx_vote_due(n)) continue;
        VoteCtx c = { fx, w, s };
        u32 doubtful = FixVote_Doubtful(w->votes[s]);
        bool hopeless = fx_vote_hopeless(n, doubtful);
        if (!FixVote_Solve(w->votes + s, 1, hopeless ? 0 : fx_vote_doubt(n, cheap), fx_vote_check_sector, &c, cand,
                &w->vote_tried)) {
            if (!hopeless) continue;
            FixVote_Shut(w->votes[s]);
            FixFiles_Debug(fx, "vote: sector %lu of the block at %llX given up after %lu wrong reads "
                "(%lu doubtful bits)\n", s + 1, w->u->off, n, doubtful);
            continue;
        }
        memcpy(w->raw + (s * FIX_SECTOR), cand, FIX_SECTOR);
        w->bad[s] = 0;
        w->n_bad--;
        if (w->same) w->same[s] = 0;
        w->voted++;
        FixFiles_Debug(fx, "vote: sector %lu of the block at %llX rebuilt from %lu wrong reads\n", s + 1, w->u->off, n);
        any = true;
    }
    if (any) fx_settle_edges(fx, w);
    return any;
}

// Without known data: the whole block, against its own hash, each time the most
// re-read sector (the targeted reads count) reaches a milestone. On a hit w->raw holds it.
static bool fx_vote_block(FixCtx* fx, FixWork* w) {
    u32 peak = 0, doubtful = 0;
    for (u32 s = 0; w->votes && (s < w->nsec); s++)
        if (FixVote_Open(w->votes[s])) peak = max(peak, FixVote_Reads(w->votes[s]));
    if (!fx_vote_due(peak) || (peak == w->vote_last)) return false;
    w->vote_last = peak;
    for (u32 s = 0; s < w->nsec; s++) doubtful += FixVote_Open(w->votes[s]) ? FixVote_Doubtful(w->votes[s]) : 0;
    u8* cand = (u8*) malloc(w->span_len);
    if (!cand) return false;
    memcpy(cand, w->raw, w->span_len);
    VoteCtx c = { fx, w, 0 };
    bool hopeless = fx_vote_hopeless(peak, doubtful);
    bool hit = FixVote_Solve(w->votes, w->nsec, hopeless ? 0 : fx_vote_doubt(peak, false), fx_vote_check_block, &c,
        cand, &w->vote_tried);
    if (hit) {
        memcpy(w->raw, cand, w->span_len);
        w->voted++;
        FixFiles_Debug(fx, "vote: block at %llX rebuilt from %lu reads\n", w->u->off, peak);
    } else if (hopeless) {
        for (u32 s = 0; s < w->nsec; s++) FixVote_Shut(w->votes[s]);
        FixFiles_Debug(fx, "vote: block at %llX given up after %lu reads (%lu doubtful bits)\n", w->u->off, peak,
            doubtful);
    }
    free(cand);
    return hit;
}

static void fx_vote_alloc(FixWork* w) {
    if (!w->votes && (w->nsec <= FIX_VOTE_SECTORS)) w->votes = (FixVote**) calloc(w->nsec, sizeof(FixVote*));
}

// Repair with the right data known (or the reference's hashes): only the sectors
// still wrong are re-read, with a refresh, until each has read right once; then
// plain full reads (the way the game reads) must match `confirm_reads` times.
static UnitResult fx_repair_known(FixCtx* fx, FixWork* w, RepairState* r, u8* out) {
    if (w->prev) memcpy(w->prev, w->raw, w->span_len);
    if (w->prev && !w->same) w->same = (u16*) calloc(w->nsec, sizeof(u16)); // NULL: whole-block rule
    fx_mark_bad(fx, w);
    // with sectors from the rescue image the block may already be right even
    // though the reference says otherwise
    if (w->n_bad && w->from_rescue && !w->good && !w->u->ref_only) fx_hash_overrules(fx, w);
    while (true) {
        bool confirm = !w->n_bad, moved = false, turned = false;
        u32 reread = w->n_bad;
        if (confirm && !w->captured) { // every sector has read right once
            // reference hashes say right, the block's own hash must agree
            if (!w->good && !fx_matches(fx, w)) return UR_COUNT;
            fx_capture(fx, w, out);
            if (!w->good && fx_alloc_good(w)) memcpy(w->good, w->raw, w->span_len); // the cartridge's own data
        }
        if (confirm && !r->confirming) {
            // a fresh retry budget: the confirmation is never skipped at once
            // because the block had needed more than the retry limit
            r->confirming = true;
            r->confirm_left = fx->cfg.confirm_reads;
            if (r->stuck_max < r->stuck_cap) r->stuck_max += 10;
            if (r->budget_resets < FIX_MAX_BUDGET_RESETS) {
                r->retries = 0;
                r->budget_resets++;
            }
        }
        if (confirm) fx_show(fx, w, r, STR_FIXER_UI_CONFIRMING);
        ReadStatus st = confirm ? fx_full_read(fx, w, false) : fx_bad_read(fx, w, &moved, &turned);
        if (st != RD_OK) return fx_read_failed(w, st);
        w->attempts++;
        if (confirm) {
            w->full_reads++;
            fx_mark_bad(fx, w);
            if (w->prev) memcpy(w->prev, w->raw, w->span_len);
            if (!w->n_bad && !--r->confirm_left) return UR_FIXED;
        } else w->targeted_reads++;
        if (!confirm && fx_vote_sectors(fx, w)) moved = turned = true;
        if (!w->n_bad) continue; // every sector right now: confirmation next
        // the reference wrong on a sector only shows once the others are right:
        // the block's hash is checked when a sector turns right (and now and then),
        // not on every round (it cost more than the reads themselves)
        if (!confirm && w->refh && !w->good && (turned || !(w->targeted_reads % FIX_OVERRULE_EVERY)) &&
            fx_hash_overrules(fx, w)) continue;
        UnitResult verdict;
        if (confirm) { // a near miss: no proof of a stuck block, only the retry limit applies
            w->near_misses++;
            fx->st.near_misses++;
            r->retries++;
            w->tries++;
            verdict = fx_retry_limit(fx, w, r, UR_RESCUED, STR_FIXER_UI_REFRESH_ONLY);
        } else verdict = fx_sectors_wrong(fx, w, r, reread, moved);
        if (verdict != UR_COUNT) return verdict;
    }
}

// The repair loop proper, once the first read was wrong.
static UnitResult fx_repair(FixCtx* fx, FixWork* w, u8* out) {
    RepairState r = { .stuck_max = fx->cfg.stuck_limit, .stuck_cap = fx->cfg.stuck_limit * 4 };
    w->prev = (u8*) malloc(w->span_len);
    w->vals = (SectorValues*) malloc(FIX_MAX_UNSTABLE * sizeof(SectorValues));
    if (w->prev) memcpy(w->prev, w->raw, w->span_len);
    else w->overflow = true; // no memory to compare reads: plain full re-reads
    fx_vote_alloc(w);
    if (!w->u->ref_only && fx_good_from_rescue(fx, w, out)) return fx_repair_known(fx, w, &r, out);
    if (fx_ref_hashes(fx, w)) {
        // sectors an earlier pass already read right (kept in the rescue image)
        if (FixRescue_Fill(fx, w->span_off, w->raw, w->nsec)) w->from_rescue = true;
        UnitResult v = fx_repair_known(fx, w, &r, out);
        if ((v != UR_COUNT) || w->u->ref_only) return (v != UR_COUNT) ? v : UR_UNVERIFIABLE;
        // every sector matched the reference, the block's hash did not
        FixFiles_Debug(fx, "reference does not fit the %s block at %llX: repaired without it\n",
            FixKindName(w->u->kind), w->u->off);
        w->ref_unfit = true;
        free(w->refh);
        w->refh = NULL;
    }
    if (w->u->ref_only) return UR_UNVERIFIABLE; // no reference for it after all

    while (true) {
        bool targeted = w->n_vals && !w->overflow && (r.targeted_since_full < FIX_TARGETED_PER_FULL);
        ReadStatus st = targeted ? fx_targeted_read(fx, w) : fx_full_read(fx, w, true);
        if (st != RD_OK) return fx_read_failed(w, st);
        w->attempts++;
        if (targeted) { w->targeted_reads++; r.targeted_since_full++; }
        else { w->full_reads++; r.targeted_since_full = 0; }
        if (targeted) { // the tracked sectors' reads count in their vote
            for (u32 i = 0; i < w->n_vals; i++)
                fx_vote_add(w, w->vals[i].sector, w->raw + (w->vals[i].sector * FIX_SECTOR));
        } else for (u32 s = 0; s < w->nsec; s++) fx_vote_add(w, s, w->raw + (s * FIX_SECTOR));

        bool match = fx_matches(fx, w);
        bool same = !targeted && fx_compare_full(w);
        if (match || fx_try_combos(fx, w) || fx_vote_block(fx, w)) {
            // the right data is known: the rest is confirmation and, if a plain
            // read goes wrong again, only the sectors that differ
            fx_capture(fx, w, out);
            if (!fx_alloc_good(w)) return UR_RESCUED; // no memory left to compare
            memcpy(w->good, w->raw, w->span_len);
            return fx_repair_known(fx, w, &r, out);
        }
        UnitResult verdict = fx_on_mismatch(fx, w, &r, !targeted, same);
        if (verdict != UR_COUNT) return verdict;
    }
}

// A block whose hash entry could not be verified: no point in hammering it.
// Its data still goes to the rescue image (untrusted) so the image has no hole.
static UnitResult fx_unverifiable(FixCtx* fx, const FixUnit* u) {
    if (fx->rescue_on && !FixRescue_Has(fx, u->off, u->size)) {
        u8* tmp = (u8*) malloc(u->size);
        if (tmp && (FixReadPlain(fx, tmp, u->off, u->size) == 0))
            FixRescue_Write(fx, u->off, tmp, u->size, false);
        free(tmp);
    }
    FixFiles_UnitDone(fx, u, UR_UNVERIFIABLE, "its hash table entry is bad");
    return UR_UNVERIFIABLE;
}

// With the reference, the sectors that read right are kept even when the block
// is not: a later pass only has to get the others right.
static void fx_keep_right_sectors(FixCtx* fx, const FixWork* w) {
    for (u32 s = 0; s < w->nsec; ) {
        if (w->bad[s]) { s++; continue; }
        u32 e = s;
        while ((e < w->nsec) && !w->bad[e]) e++;
        FixRescue_Write(fx, w->span_off + (s * FIX_SECTOR), w->raw + (s * FIX_SECTOR), (e - s) * FIX_SECTOR, true);
        s = e;
    }
}

// ", sectors 3-4 of 8 still wrong": which sectors never read right, counted
// from 1 (first ranges only).
static void fx_wrong_sectors(const FixWork* w, char* out, u32 size) {
    u32 len = snprintf(out, size, ", sector%s ", (w->n_bad > 1) ? "s" : "");
    u32 ranges = 0;
    for (u32 s = 0; (s < w->nsec) && (len + 24 < size); ) {
        if (!w->bad[s]) { s++; continue; }
        u32 e = s;
        while ((e + 1 < w->nsec) && w->bad[e + 1]) e++;
        if (ranges++ == 3) { len += snprintf(out + len, size - len, ",..."); break; }
        len += (s == e) ? snprintf(out + len, size - len, "%s%lu", (ranges > 1) ? "," : "", s + 1) :
            snprintf(out + len, size - len, "%s%lu-%lu", (ranges > 1) ? "," : "", s + 1, e + 1);
        s = e + 1;
    }
    snprintf(out + len, size - len, " of %lu still wrong", w->nsec);
}

// The report's account of a block. Tries: what the retry limit counts (re-reading
// 2 sectors of 8 is a quarter); the count starts again (3 times at most) whenever
// the block reads right.
static void fx_detail(FixCtx* fx, const FixWork* w, bool kept_sectors, u64 ms, char* out, u32 size) {
    char wrong[64] = { 0 }, found[40] = { 0 }, changed[48] = { 0 }, voted[64] = { 0 };
    if (kept_sectors && w->n_bad) fx_wrong_sectors(w, wrong, sizeof(wrong));
    if (w->found_at) snprintf(found, sizeof(found), ", right data at read %lu", w->found_at);
    // "unstable" only counts in the search without known data: here, is the wrong data stuck or moving?
    if (w->same) snprintf(changed, sizeof(changed), ", wrong data changed %lu times", w->changes);
    if (w->voted) snprintf(voted, sizeof(voted), ", %lu rebuilt by vote", w->voted);
    if (w->vote_tried) snprintf(voted + strlen(voted), sizeof(voted) - strlen(voted), ", %lu vote candidates",
        w->vote_tried);
    snprintf(out, size, "tries %lu (limit %lu), reads %lu (whole block %lu, single sectors %lu), "
        "unstable %lu%s, combos %lu, near misses %lu%s%s%s%s%s%s%s, %llu ms", w->tries, fx->cfg.retries_before_skip,
        w->attempts, w->full_reads, w->targeted_reads, w->n_vals,
        w->overflow ? "+" : "", w->combos_tried, w->near_misses, found, changed, voted,
        w->good_saved ? ", right data from rescue image" :
        w->ref_unfit ? ", REFERENCE DOES NOT FIT" : w->ref_used ? ", reference used" : "",
        w->u->ref_only ? " (alone: hash table block bad)" : "", w->from_rescue ? ", sectors of earlier passes" : "",
        wrong, ms);
}

UnitResult FixUnitRun(FixCtx* fx, const FixUnit* u, u8* out) {
    FixWork w;
    UnitResult r;
    u64 t0 = timer_start();
    if (!fx_alloc_work(&w, u)) {
        fx_free_work(&w);
        FixFiles_UnitDone(fx, u, UR_UNREADABLE, "out of memory");
        return UR_UNREADABLE;
    }
    // under a bad hash table block only the reference can tell right from wrong
    if (u->ref_only && !fx_ref_hashes(fx, &w)) {
        fx_free_work(&w);
        return fx_unverifiable(fx, u);
    }

    ReadStatus st = fu_read(fx, &w.guard, w.raw, w.span_off, w.span_len, false);
    if (st != RD_OK) r = fx_read_failed(&w, st);
    else if (fx_matches(fx, &w)) { fx_capture(fx, &w, out); r = UR_OK; }
    else if (fx->mode == FIXMODE_SCAN) r = UR_SCAN_BAD;
    else r = fx_repair(fx, &w, out);

    // a bool byte seen != 0/1 on a console gave r out of range: recheck what LTO trusts
    // by value: UnitResult is one byte on the ARM9 (short enums), a u32 read takes 3 more bytes
    volatile u32 rv = r;
    if (*(volatile u8*) &fx->cart_stopped > 1) fx->cart_stopped = true;
    if (rv >= UR_COUNT) r = UR_ABORTED;
    if (r == UR_ABORTED && fx->cart_stopped) r = UR_STOPPED;
    bool stopped = (r == UR_ABORTED) || (r == UR_STOPPED);
    bool kept_sectors = !w.captured && w.refh && w.marked && !stopped;
    if (kept_sectors) fx_keep_right_sectors(fx, &w);
    // keep whatever was read for blocks never captured: better than a hole
    // (never a buffer no read ever filled)
    if (!w.captured && (st == RD_OK) && !stopped) FixRescue_Write(fx, w.span_off, w.raw, w.span_len, false);

    char detail[384] = { 0 };
    if (r != UR_OK) fx_detail(fx, &w, kept_sectors, timer_msec(t0), detail, sizeof(detail));
    FixFiles_UnitDone(fx, u, r, detail);
    FixerUI_SetUnitState(&(FixerUiUnitState) { .active = false });
    fx_free_work(&w);
    return r;
}

// Right blocks in a row go to the rescue image in one write: one SD card write
// per 4 KB block made a full pass several times slower.
static void fx_save_run(FixCtx* fx, u64 boff, const u8* buf, u32 block_size, u32 first, u32* n) {
    if (*n) FixRescue_Write(fx, boff + ((u64) first * block_size), buf + ((u64) first * block_size),
        *n * block_size, true);
    *n = 0;
}

// Blocks a batch could not verify are re-checked one by one, so a single bad
// block never costs its neighbours more than one read. In a retry pass only the
// listed level-3 blocks are read (the hash tables above them always are).
void FixBatchRun(FixCtx* fx, UnitKind kind, u32 first, u32 n, u64 off, u32 rel,
                 u32 block_size, const u8* hashes, u8* out, const u8* parent_ok, u8* ok_out) {
    bool filtered = (fx->mode == FIXMODE_RETRY) && (kind == UK_L3);
    u32 per_batch = max(1u, FIX_BATCH_BYTES / block_size);
    u8* buf = filtered ? NULL : (u8*) malloc(min(n, per_batch) * block_size);
    if (!fx_scratch()) { free(buf); return; }
    for (u32 b = 0; (b < n) && !FixShouldStop(fx); b += per_batch) {
        u32 cnt = min(per_batch, n - b);
        u64 boff = off + ((u64) b * block_size);
        bool batch_ok = buf && (FixReadPlain(fx, buf, boff, cnt * block_size) == 0);
        u32 run = 0, run_n = 0; // right blocks in a row, not saved yet
        for (u32 i = 0; (i < cnt) && !FixShouldStop(fx); i++) {
            u32 idx = b + i;
            FixUnit u = { kind, fx->part, first + idx, boff + ((u64) i * block_size), block_size,
                rel + (u32) ((u64) idx * block_size), hashes + ((u64) idx * 32), false };
            const u8* p = batch_ok ? buf + ((u64) i * block_size) : NULL;
            // resume point: the first level-3 block not finished yet
            if (kind == UK_L3) fx->cur_l3 = first + idx;
            if (filtered && !FixOff_Has(&fx->retry, u.off)) { fx->cur_l3 = first + idx + 1; continue; }
            FixerUI_SetUnit(FixKindName(kind), first + idx, first + n);
            u8* dst = out ? out + ((u64) idx * block_size) : NULL;
            bool parent_bad = parent_ok && !parent_ok[idx], ok = true, done = true;
            if (!parent_bad && p && FixCheckBlock(fx, p, u.ncch_rel, block_size, kind, u.expected)) {
                fx_output(fx, &u, p, dst);
                FixFiles_UnitDone(fx, &u, UR_OK, NULL);
                if (!run_n) run = i;
                run_n++;
            } else {
                fx_save_run(fx, boff, buf, block_size, run, &run_n);
                u.ref_only = parent_bad; // under a bad hash table block only the reference can check it
                UnitResult r = (parent_bad && !fx->ref_on) ? fx_unverifiable(fx, &u) : FixUnitRun(fx, &u, dst);
                ok = FixGood(r);
                done = (r != UR_ABORTED) && (r != UR_STOPPED);
            }
            if (ok_out) ok_out[idx] = ok ? 1 : 0;
            if (done && (kind == UK_L3)) fx->cur_l3 = first + idx + 1;
            FixAddBytes(fx, kind, u.off, block_size);
        }
        fx_save_run(fx, boff, buf, block_size, run, &run_n);
        FixerUI_SetStats(&fx->st);
        FixerUI_Tick();
        FixFiles_Checkpoint(fx, false);
    }
    free(buf);
}
