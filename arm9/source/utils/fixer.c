// Cartridge Fixer: settings, passes, and the walk through NCSD / NCCH / ExeFS /
// RomFS. The per-block repair lives in fixerunit.c, files in fixerfiles.c.

#include "fixer_int.h"
#include "fixerui.h"
#include "fixersim.h"
#include "command_ctr.h"
#include "ncsd.h"
#include "ui.h"
#include "hid.h"
#include "power.h"
#include "timer.h"

extern int refresh_call_every;

#define FIX_REFRESH_DEFAULT   10000   // what Process9 does: one refresh every 10000 reads
#define FIX_STABLE_READS      8       // tries to get two identical reads of an unhashed header

FixerConfig fixer_cfg;

void FixerCfg_Defaults(FixerConfig* cfg) {
    memset(cfg, 0, sizeof(FixerConfig));
    cfg->mode = FIXMODE_FULL;
    cfg->passes = 1;
    cfg->on_end = FIXEND_LED;
    cfg->log = true;
    cfg->retries_before_skip = FIXER_CFG_DEFAULT_RETRIES;
    cfg->stuck_limit = FIXER_CFG_DEFAULT_STUCK;
    cfg->confirm_reads = FIXER_CFG_DEFAULT_CONFIRM;
}

static u32 cfg_num(const char* s) {
    u32 v = 0;
    while ((*s >= '0') && (*s <= '9')) v = (v * 10) + (u32) (*s++ - '0');
    return v;
}

static char* cfg_trim(char* s) {
    while ((*s == ' ') || (*s == '\t')) s++;
    char* e = s + strlen(s);
    while ((e > s) && ((e[-1] == ' ') || (e[-1] == '\t') || (e[-1] == '\r'))) *--e = 0;
    return s;
}

typedef struct {
    const char* key;
    u32 offset;
    bool is_bool;
} CfgKey;

#define CFG_U32(k, f)  { k, offsetof(FixerConfig, f), false }
#define CFG_BOOL(k, f) { k, offsetof(FixerConfig, f), true }

static const CfgKey cfg_keys[] = {
    CFG_U32("mode", mode), CFG_U32("passes", passes), CFG_U32("on_end", on_end), CFG_BOOL("rescue", rescue),
    CFG_BOOL("autoskip", autoskip), CFG_BOOL("log", log), CFG_U32("retries", retries_before_skip),
    CFG_U32("stuck", stuck_limit), CFG_U32("confirm", confirm_reads), CFG_BOOL("refresh", refresh_every_read),
    CFG_BOOL("debug", debug_log), CFG_BOOL("reference", reference),
};

// A hand-edited file must not set absurd values.
static void cfg_clamp(FixerConfig* cfg) {
    if (cfg->mode >= FIXMODE_COUNT) cfg->mode = FIXMODE_FULL;
    if (cfg->on_end >= FIXEND_COUNT) cfg->on_end = FIXEND_LED;
    if (cfg->passes > FIXER_CFG_MAX_PASSES) cfg->passes = FIXER_CFG_MAX_PASSES;
    if (cfg->retries_before_skip < 1) cfg->retries_before_skip = FIXER_CFG_DEFAULT_RETRIES;
    if (cfg->retries_before_skip > FIXER_CFG_MAX_RETRIES) cfg->retries_before_skip = FIXER_CFG_MAX_RETRIES;
    if (cfg->stuck_limit < 1) cfg->stuck_limit = FIXER_CFG_DEFAULT_STUCK;
    if (cfg->stuck_limit > FIXER_CFG_MAX_STUCK) cfg->stuck_limit = FIXER_CFG_MAX_STUCK;
    if (cfg->confirm_reads < 1) cfg->confirm_reads = 1;
    if (cfg->confirm_reads > FIXER_CFG_MAX_CONFIRM) cfg->confirm_reads = FIXER_CFG_MAX_CONFIRM;
}

void FixerCfg_Parse(FixerConfig* cfg, char* text) {
    for (char* p = text; p && *p; ) {
        char* eol = strchr(p, '\n');
        if (eol) *eol = 0;
        char* eq = strchr(p, '=');
        if (eq) {
            *eq = 0;
            const char* k = cfg_trim(p);
            u32 v = cfg_num(cfg_trim(eq + 1));
            for (u32 i = 0; i < countof(cfg_keys); i++) {
                if (strcmp(k, cfg_keys[i].key) != 0) continue;
                u8* field = ((u8*) cfg) + cfg_keys[i].offset;
                if (cfg_keys[i].is_bool) *(bool*) field = (v != 0);
                else *(u32*) (void*) field = v;
            }
        }
        p = eol ? eol + 1 : NULL;
    }
    cfg_clamp(cfg);
}

u32 FixerCfg_Format(const FixerConfig* cfg, char* out, u32 out_size) {
    u32 len = 0;
    for (u32 i = 0; (i < countof(cfg_keys)) && (len < out_size); i++) {
        const u8* field = ((const u8*) cfg) + cfg_keys[i].offset;
        u32 v = cfg_keys[i].is_bool ? (*(const bool*) field ? 1 : 0) : *(const u32*) (const void*) field;
        int n = snprintf(out + len, out_size - len, "%s=%lu\n", cfg_keys[i].key, v);
        if (n < 0) break;
        len += (u32) n;
    }
    return min(len, out_size ? out_size - 1 : 0);
}

void FixerCfg_Load(FixerConfig* cfg) {
    char buf[512];
    UINT br = 0;
    FixerCfg_Defaults(cfg);
    if (fvx_qread(FIXER_CFG_PATH, buf, 0, sizeof(buf) - 1, &br) != FR_OK) return;
    buf[br] = 0;
    FixerCfg_Parse(cfg, buf);
}

void FixerCfg_Save(const FixerConfig* cfg) {
    char buf[512];
    u32 len = FixerCfg_Format(cfg, buf, sizeof(buf));
    if (!len || (fvx_rmkdir(OUTPUT_PATH) != FR_OK)) return;
    FixFiles_Replace(NULL, FIXER_CFG_PATH, buf, len, NULL, 0);
}

// The NCCH header has no hash (only an RSA signature): two identical reads in a
// row are taken as right.
static u32 fx_read_stable(FixCtx* fx, void* buf, u64 off, u32 size) {
    u8* prev = (u8*) malloc(size);
    u32 res = 1;
    bool have_prev = false;
    if (!prev) return 1;
    for (u32 i = 0; (i < FIX_STABLE_READS) && !FixShouldStop(fx); i++) {
        if (FixReadPlain(fx, buf, off, size) != 0) continue;
        if (have_prev && !memcmp(prev, buf, size)) { res = 0; break; }
        memcpy(prev, buf, size);
        have_prev = true;
    }
    free(prev);
    return res;
}

// A region nothing below could be checked in: all of it goes to the retry list.
static void fx_region_bad(FixCtx* fx, UnitKind kind, u32 rel, u64 size, UnitResult r, const char* why) {
    FixUnit u = { kind, fx->part, 0, fx->ncch_off + rel, (u32) min(size, 0xFFFFFFFFull), rel, NULL, false };
    FixFiles_UnitDone(fx, &u, r, why);
}

static bool fx_part_error(FixCtx* fx, u64 size, const char* what) {
    if (!fx->cart_stopped && !fx->aborted) fx_region_bad(fx, UK_NCCH, 0, size, UR_UNREADABLE, what);
    return false;
}

// Reads and checks the NCCH header and the (not yet verified) ExeFS header the
// ExeFS hash block needs for decryption. Bad crypto flags are worked around in
// memory, as GodMode9's verify does (the image itself is never written).
static bool fx_ncch_header(FixCtx* fx, u64 size) {
    NcchHeader* ncch = &fx->ncch;
    if (fx_read_stable(fx, ncch, fx->ncch_off, sizeof(NcchHeader)) != 0)
        return fx_part_error(fx, size, "NCCH header unreadable");
    if ((ValidateNcchHeader(ncch) != 0) || (size < (u64) ncch->size * NCCH_MEDIA_UNIT))
        return fx_part_error(fx, size, "NCCH header invalid");
    memset(&fx->exefs, 0, sizeof(ExeFsHeader));
    if (ncch->size_exefs) {
        ExeFsHeader raw;
        u32 rel = ncch->offset_exefs * NCCH_MEDIA_UNIT;
        u32 exefs_size = ncch->size_exefs * NCCH_MEDIA_UNIT;
        if (fx_read_stable(fx, &raw, fx->ncch_off + rel, sizeof(ExeFsHeader)) != 0)
            return fx_part_error(fx, size, "ExeFS header unreadable");
        memcpy(&fx->exefs, &raw, sizeof(ExeFsHeader));
        DecryptNcch(&fx->exefs, rel, sizeof(ExeFsHeader), ncch, NULL);
        // a decrypted dump with crypto flags left on: its header reads right as it
        // is. A header wrong both ways is damage, for the ExeFS header block to fix.
        if ((ValidateExeFsHeader(&fx->exefs, exefs_size) != 0) && NCCH_ENCRYPTED(ncch) &&
            (ValidateExeFsHeader(&raw, exefs_size) == 0)) {
            ncch->flags[3] = 0x00;
            ncch->flags[7] = (ncch->flags[7] & ~0x21) | 0x04;
            memcpy(&fx->exefs, &raw, sizeof(ExeFsHeader));
            FixFiles_Debug(fx, "p%lu: bad crypto flags, treated as unencrypted\n", fx->part);
        }
    }
    if (SetupNcchCrypto(ncch, NCCH_NOCRYPTO) != 0) return fx_part_error(fx, size, "crypto not set up (missing keys?)");
    return true;
}

static UnitResult fx_run(FixCtx* fx, UnitKind kind, u32 index, u32 rel, u32 size, const u8* hash, void* out) {
    FixUnit u = { kind, fx->part, index, fx->ncch_off + rel, size, rel, hash, false };
    FixerUI_SetUnit(FixKindName(kind), index, 0);
    UnitResult r = FixUnitRun(fx, &u, (u8*) out);
    FixAddBytes(fx, kind, u.off, size);
    return r;
}

static void fx_exefs(FixCtx* fx, bool exthdr_is_p9) {
    NcchHeader* ncch = &fx->ncch;
    u32 rel = ncch->offset_exefs * NCCH_MEDIA_UNIT;
    u32 hsize = ncch->size_exefs_hash * NCCH_MEDIA_UNIT;
    u8* hdr = (u8*) malloc(max(hsize, (u32) sizeof(ExeFsHeader)));
    if (!hdr) return;
    UnitResult r = fx_run(fx, UK_EXEFS_HDR, 0, rel, hsize, ncch->hash_exefs, hdr);
    bool ok = FixGood(r) && (ValidateExeFsHeader((ExeFsHeader*) (void*) hdr, ncch->size_exefs * NCCH_MEDIA_UNIT) == 0);
    if (ok) memcpy(&fx->exefs, hdr, sizeof(ExeFsHeader));
    free(hdr);
    if (exthdr_is_p9 || FixShouldStop(fx)) return; // Process9: GodMode9's verify skips its files too
    if (!ok) {
        fx_region_bad(fx, UK_EXEFS_FILE, rel, (u64) ncch->size_exefs * NCCH_MEDIA_UNIT, UR_UNVERIFIABLE,
            "ExeFS header bad: its files were not checked");
        return;
    }
    u32 start = (fx->resuming && (fx->part == fx->resume_part)) ? fx->resume_exefs : 0;
    for (u32 i = start; (i < 10) && !FixShouldStop(fx); i++) {
        ExeFsFileHeader* file = fx->exefs.files + i;
        fx->cur_exefs = i; // resume point: the first file not finished yet
        u32 frel = rel + sizeof(ExeFsHeader) + file->offset;
        if (!file->size || ((fx->mode == FIXMODE_RETRY) && !FixOff_Has(&fx->retry, fx->ncch_off + frel))) {
            fx->cur_exefs = i + 1;
            continue;
        }
        UnitResult r = fx_run(fx, UK_EXEFS_FILE, i, frel, file->size, fx->exefs.hashes[9 - i], NULL);
        if ((r != UR_ABORTED) && (r != UR_STOPPED)) fx->cur_exefs = i + 1;
        FixFiles_Checkpoint(fx, false);
    }
    if (!FixShouldStop(fx)) fx->cur_exefs = 10; // else the resume point stays on the unfinished file
}

// One RomFS hash level: blocks of `log` bits, checked against the level above.
typedef struct {
    u32 rel;        // offset in the NCCH
    u32 log;
    u32 n;          // blocks
    u8* data;       // verified, decrypted level data (NULL for level 3)
    u8* ok;         // per block: verified
} RomfsLevel;

static bool fx_level_alloc(RomfsLevel* lv, RomFsIvfcHeader* ivfc, u32 romfs_rel, u32 level, bool keep) {
    u64 size = (level == 1) ? ivfc->size_lvl1 : (level == 2) ? ivfc->size_lvl2 : ivfc->size_lvl3;
    lv->log = (level == 1) ? ivfc->log_lvl1 : (level == 2) ? ivfc->log_lvl2 : ivfc->log_lvl3;
    lv->rel = romfs_rel + (u32) GetRomFsLvOffset(ivfc, level);
    lv->n = (u32) (align(size, 1u << lv->log) >> lv->log);
    lv->data = keep ? (u8*) malloc((u64) lv->n << lv->log) : NULL;
    lv->ok = (u8*) malloc(lv->n);
    return lv->ok && (!keep || lv->data);
}

// Per child block: was the hash table entry it is checked against verified?
static u8* fx_child_flags(const RomfsLevel* parent, const RomfsLevel* child) {
    u8* flags = (u8*) malloc(child->n);
    if (!flags) return NULL;
    for (u32 i = 0; i < child->n; i++)
        flags[i] = parent->ok[((u64) i * 32) >> parent->log];
    return flags;
}

static void fx_level_run(FixCtx* fx, UnitKind kind, RomfsLevel* lv, const u8* hashes, const u8* parent_ok, u32 start) {
    FixBatchRun(fx, kind, start, lv->n - start, fx->ncch_off + lv->rel + ((u64) start << lv->log),
        lv->rel + (start << lv->log), 1u << lv->log, hashes + ((u64) start * 32),
        lv->data ? lv->data + ((u64) start << lv->log) : NULL,
        parent_ok ? parent_ok + start : NULL, lv->ok ? lv->ok + start : NULL);
}

// One hash table block that never read right, rebuilt from the blocks it hashes:
// when all of them are right in the rescue image (the reference checked them),
// its content is their hashes. Kept only if it matches its entry one level up.
static bool fx_rebuild_block(FixCtx* fx, const RomfsLevel* lv, UnitKind kind, const RomfsLevel* child,
                             UnitKind child_kind, u32 j, const u8* hashes, u8* table, u8* blk) {
    u32 bs = 1u << lv->log, bc = 1u << child->log, c0 = j * (bs / 32);
    u32 c1 = min(c0 + (bs / 32), child->n);
    u64 coff = fx->ncch_off + child->rel + ((u64) c0 << child->log);
    if ((c0 >= child->n) || !FixRescue_Has(fx, coff, (c1 - c0) * bc)) return false;
    memset(table, 0, bs);
    for (u32 c = c0; c < c1; c++)
        if (!FixRescue_Read(fx, coff + ((u64) (c - c0) * bc), blk, bc) ||
            !FixHashBlock(fx, blk, child->rel + (c << child->log), bc, child_kind, table + ((c - c0) * 32)))
            return false;
    u32 rel = lv->rel + (j << lv->log);
    FixDecrypt(fx, table, rel, bs, kind); // as on the cartridge (the cipher works both ways)
    if (!FixCheckBlock(fx, table, rel, bs, kind, hashes + ((u64) j * 32))) return false;
    FixRescue_Write(fx, fx->ncch_off + rel, table, bs, true);
    if (!FixRescue_Has(fx, fx->ncch_off + rel, bs)) return false; // not written (SD card full)
    FixFiles_Note(fx, "REBUILT      %s p%lu #%lu @%llX +%lX | made from its %lu blocks, each checked by the reference",
        FixKindName(kind), fx->part, j, fx->ncch_off + rel, bs, c1 - c0);
    return true;
}

// `trusted`: per block of lv, is its entry in `hashes` verified (NULL: all are).
static void fx_rebuild_level(FixCtx* fx, const RomfsLevel* lv, UnitKind kind, const RomfsLevel* child,
                             UnitKind child_kind, const u8* hashes, const u8* trusted) {
    u8* table = (u8*) malloc(1u << lv->log);
    u8* blk = (u8*) malloc(1u << child->log);
    for (u32 j = 0; table && blk && (j < lv->n) && !FixShouldStop(fx); j++)
        if (!lv->ok[j] && (!trusted || trusted[j]) &&
            fx_rebuild_block(fx, lv, kind, child, child_kind, j, hashes, table, blk)) lv->ok[j] = 1;
    free(table);
    free(blk);
}

static void fx_romfs_levels(FixCtx* fx, RomFsIvfcHeader* ivfc, const u8* master, u32 romfs_rel) {
    RomfsLevel l1 = { 0 }, l2 = { 0 }, l3 = { 0 };
    u8 *ok2 = NULL, *ok3 = NULL;
    if (!fx_level_alloc(&l1, ivfc, romfs_rel, 1, true) || !fx_level_alloc(&l2, ivfc, romfs_rel, 2, true) ||
        !fx_level_alloc(&l3, ivfc, romfs_rel, 3, false)) {
        FixFiles_Debug(fx, "p%lu: out of memory for the RomFS hash levels\n", fx->part);
        goto done;
    }
    fx_level_run(fx, UK_L1, &l1, master, NULL, 0);
    if (FixShouldStop(fx) || !(ok2 = fx_child_flags(&l1, &l2))) goto done;
    fx_level_run(fx, UK_L2, &l2, l1.data, ok2, 0);
    if (FixShouldStop(fx) || !(ok3 = fx_child_flags(&l2, &l3))) goto done;
    FixNames_Load(fx, fx->ncch_off + l3.rel, l3.rel, ivfc->size_lvl3, l2.data, l3.log);
    u32 start = (fx->resuming && (fx->part == fx->resume_part)) ? min(fx->resume_l3, l3.n) : 0;
    free(l3.ok);
    l3.ok = NULL; // level 3 needs no flags
    fx_level_run(fx, UK_L3, &l3, l2.data, ok3, start);
    FixNames_Free(fx);
    if (fx->ref_on && fx->rescue_on && !FixShouldStop(fx)) { // hash tables the reference can stand in for
        fx_rebuild_level(fx, &l2, UK_L2, &l3, UK_L3, l1.data, ok2);
        fx_rebuild_level(fx, &l1, UK_L1, &l2, UK_L2, master, NULL);
    }
done:
    free(l1.data); free(l1.ok); free(l2.data); free(l2.ok); free(l3.ok); free(ok2); free(ok3);
}

static void fx_romfs(FixCtx* fx) {
    NcchHeader* ncch = &fx->ncch;
    u32 rel = ncch->offset_romfs * NCCH_MEDIA_UNIT;
    u32 hsize = ncch->size_romfs_hash * NCCH_MEDIA_UNIT;
    u64 rsize = (u64) ncch->size_romfs * NCCH_MEDIA_UNIT;
    u8* hdr = (u8*) malloc(max(hsize, (u32) sizeof(RomFsIvfcHeader)));
    if (!hdr) return;
    UnitResult r = fx_run(fx, UK_ROMFS_HDR, 0, rel, hsize, ncch->hash_romfs, hdr);
    RomFsIvfcHeader* ivfc = (RomFsIvfcHeader*) (void*) hdr;
    bool ok = FixGood(r) && (ValidateRomFsHeader(ivfc, (u32) rsize) == 0) &&
        (sizeof(RomFsIvfcHeader) + ivfc->size_masterhash <= hsize);
    if (ok) fx_romfs_levels(fx, ivfc, hdr + sizeof(RomFsIvfcHeader), rel);
    else if (!FixShouldStop(fx))
        fx_region_bad(fx, UK_L3, rel, rsize, UR_UNVERIFIABLE, "RomFS header bad: RomFS not checked");
    free(hdr);
}

static void fx_ncch(FixCtx* fx, u32 part, u64 offset, u64 size) {
    fx->part = part;
    fx->ncch_off = offset;
    fx->cur_exefs = fx->cur_l3 = 0;
    memset(fx->redo_n, 0, sizeof(fx->redo_n));
    fx->redo_bytes = 0;
    FixerUI_SetPart(part);
    if (!fx_ncch_header(fx, size)) return;
    NcchHeader* ncch = &fx->ncch;
    bool is_p9 = false;
    if (ncch->size_exthdr) {
        // checked like any block (counted and listed if bad); out gets it decrypted
        NcchExtHeader* exthdr = (NcchExtHeader*) calloc(1, sizeof(NcchExtHeader));
        UnitResult r = fx_run(fx, UK_EXTHDR, 0, NCCH_EXTHDR_OFFSET, 0x400, ncch->hash_exthdr, exthdr);
        is_p9 = exthdr && FixGood(r) && (memcmp(exthdr->name, "Process9", 8) == 0);
        free(exthdr);
    }
    if (ncch->size_exefs && !FixShouldStop(fx)) fx_exefs(fx, is_p9 || !ncch->size_exthdr);
    if (ncch->size_romfs && !FixShouldStop(fx)) fx_romfs(fx);
    fx->resuming = false; // the resume point only applies to its own partition
}

static void fx_pass(FixCtx* fx, const NcsdHeader* ncsd) {
    // hashed bytes this pass will handle, for the time estimate: every partition,
    // also those a resume skips (bytes_done counts them)
    fx->st.bytes_total = 0;
    if (fx->mode == FIXMODE_RETRY)
        for (u32 i = 0; i < fx->retry_core.n; i++) fx->st.bytes_total += fx->retry_core.r[i].size;
    else for (u32 i = 0; i < 8; i++) fx->st.bytes_total += (u64) ncsd->partitions[i].size * NCSD_MEDIA_UNIT;
    FixFiles_BeginPass(fx);
    FixerUI_SetStats(&fx->st); // counts restored by a resume, base of the time estimate
    FixerUI_SetPass(fx->pass_no, fx->pass_total, fx->mode);
    for (u32 i = 0; (i < 8) && !FixShouldStop(fx); i++) {
        u64 offset = (u64) ncsd->partitions[i].offset * NCSD_MEDIA_UNIT;
        u64 size = (u64) ncsd->partitions[i].size * NCSD_MEDIA_UNIT;
        if (!size) continue;
        if (fx->resuming && (i < fx->resume_part)) continue;
        if (fx->resuming && (i > fx->resume_part)) fx->resuming = false;
        fx_ncch(fx, i, offset, size);
    }
    fx->resuming = false; // also when the resumed partition was the last one, or failed
}

static bool fx_open_image(FixCtx* fx, const char* path, NcsdHeader* ncsd) {
    UINT br = 0;
    snprintf(fx->path, sizeof(fx->path), "%s", path);
    if (fvx_open(&fx->file, path, FA_READ | FA_OPEN_EXISTING) != FR_OK) return false;
    if ((fvx_read(&fx->file, ncsd, sizeof(NcsdHeader), &br) != FR_OK) || (br != sizeof(NcsdHeader)) ||
        (ValidateNcsdHeader(ncsd) != 0)) {
        fvx_close(&fx->file);
        return false;
    }
    fx->media_id = ncsd->mediaId;
    fx->cart_id = FixCart_Id(path);
    fx->image_size = (u64) ncsd->size * NCSD_MEDIA_UNIT;
    FixFiles_MakeDir(fx, path);
    return true;
}

// What a pass gained: blocks the cartridge now reads right (its FIXED count
// even if a flaky block elsewhere went bad again), plus blocks whose right
// data was found for the first time.
static u32 fx_gain(const FixCtx* fx) {
    u32 bad = FixerStats_Bad(&fx->st), unsaved = bad - fx->st.n[UR_RESCUED];
    u32 drop = (fx->prev_bad > bad) ? fx->prev_bad - bad : 0;
    u32 found = (fx->prev_unsaved > unsaved) ? fx->prev_unsaved - unsaved : 0;
    return max(fx->st.n[UR_FIXED], drop) + ((found > drop) ? found - drop : 0);
}

// "Until stable" after a pass that gained little: twice the tries per block.
// False once both limits are at their top already.
static bool fx_escalate(FixCtx* fx) {
    FixerConfig* c = &fx->cfg;
    if ((c->retries_before_skip >= FIX_STABLE_MAX_RETRIES) && (c->stuck_limit >= FIX_STABLE_MAX_STUCK)) return false;
    c->retries_before_skip = max(c->retries_before_skip, min(c->retries_before_skip * 2, (u32) FIX_STABLE_MAX_RETRIES));
    c->stuck_limit = max(c->stuck_limit, min(c->stuck_limit * 2, (u32) FIX_STABLE_MAX_STUCK));
    FixerUI_SetConfig(c);
    return true;
}

// Should another pass follow? "Until stable" goes on while passes gain, with
// more tries each time a pass gains little, and stops when even the most
// tries bring nothing several passes in a row.
static bool fx_next_pass(FixCtx* fx) {
    u32 bad = FixerStats_Bad(&fx->st);
    if (fx->aborted || fx->cart_stopped || !bad || (fx->mode == FIXMODE_SCAN)) return false; // a scan repairs nothing
    if (fx->pass_total) return fx->pass_no < fx->pass_total;
    if (fx->pass_no >= FIX_STABLE_MAX_PASSES) return false;
    if (fx->prev_bad == FIX_NONE) return true; // nothing to compare with yet
    u32 gain = fx_gain(fx);
    if (gain) fx->idle_passes = 0;
    if (gain >= max(1u, fx->prev_bad / FIX_STALL_SHARE)) return true;
    if (fx_escalate(fx) || gain) return true;
    return ++fx->idle_passes < FIX_STABLE_IDLE_PASSES;
}

static void fx_end_signal(FixCtx* fx, u32 res) {
    char hist[512];
    u32 bad = FixerStats_Bad(&fx->st);
    FixFiles_History(fx, hist, sizeof(hist));
    // B means someone is there: no power off then
    if ((fx->cfg.on_end == FIXEND_POWEROFF) && (res != FIXRES_ABORTED)) PowerOff();
    if (fx->cfg.on_end == FIXEND_LED) HID_SetNotificationLED(500, bad ? COLOR_RED : COLOR_GREEN);
    const char* head = (res == FIXRES_CART_STOPPED) ? STR_FIXER_END_CART_STOPPED :
        (res == FIXRES_ABORTED) ? STR_FIXER_END_ABORTED :
        (fx->mode == FIXMODE_SCAN) ? (bad ? STR_FIXER_END_SCAN_BAD : STR_FIXER_END_SCAN_OK) :
        bad ? STR_FIXER_END_BAD : STR_FIXER_END_OK;
    ShowPrompt(false, "%s\n \n%s", head, hist); // GodMode9 drops an empty line, not one holding a space
    if (fx->cfg.on_end == FIXEND_LED) HID_SetNotificationLED(0, 0);
}

static u32 fx_run_passes(FixCtx* fx, const NcsdHeader* ncsd, bool resume) {
    while (true) {
        if (!resume) {
            fx->resume_part = fx->resume_exefs = fx->resume_l3 = 0; // a new pass starts at the beginning
            if (fx->pass_no > 1) fx->mode = FIXMODE_RETRY;
            if ((fx->mode == FIXMODE_RETRY) && !FixFiles_LoadRetryList(fx)) {
                // no list (SD error, or never made): the last counts stand,
                // or a first pass reads everything instead
                FixFiles_Debug(fx, "pass %lu: no retry list (bad.txt)\n", fx->pass_no);
                if (fx->pass_no > 1) break;
                fx->mode = FIXMODE_FULL;
            }
            if (fx->pass_no > 1) memset(&fx->st, 0, sizeof(FixerStats));
        }
        resume = false;
        fx_pass(fx, ncsd);
        FixFiles_EndPass(fx, !fx->aborted && !fx->cart_stopped);
        bool more = fx_next_pass(fx);
        fx->prev_bad = FixerStats_Bad(&fx->st);
        fx->prev_unsaved = fx->prev_bad - fx->st.n[UR_RESCUED];
        if (!more) break;
        fx->pass_no++;
    }
    if (fx->cart_stopped) return FIXRES_CART_STOPPED;
    if (fx->aborted) return FIXRES_ABORTED;
    return FixerStats_Bad(&fx->st) ? 1 : 0;
}

static void fx_settings(FixCtx* fx, const FixerConfig* cfg) {
    fx->cfg = *cfg;
    cfg_clamp(&fx->cfg);
    fx->pass_no = 1;
    fx->mode = fx->cfg.mode;
    fx->prev_bad = fx->prev_unsaved = FIX_NONE;
    fx->idle_passes = 0;
}

u32 FixerRun(const char* path, const FixerConfig* cfg, bool resume) {
    NcsdHeader ncsd;
    FixCtx* fx = (FixCtx*) calloc(1, sizeof(FixCtx));
    if (!fx) return FIXRES_FAILED;
    fx_settings(fx, cfg);
    if (!fx_open_image(fx, path, &ncsd)) {
        free(fx);
        return FIXRES_FAILED;
    }
    if (resume && !FixFiles_LoadResume(fx)) {
        // a resume file that does not fit (other cartridge, no retry list):
        // start afresh with the settings given, nothing half-loaded
        resume = false;
        fx_settings(fx, cfg);
        fx->resuming = false;
        fx->stamp[0] = 0;
        fx->elapsed_before = 0;
        memset(&fx->st, 0, sizeof(FixerStats));
    }
    fx->pass_total = fx->cfg.passes;

    FixerSim_LoadConfig();
#ifdef FIXER_SIM
    ShowPrompt(false, "%s\nSIM BUILD: %s", fx->path, FixerSim_Status());
#endif
    u32 res = FIXRES_REFERENCE;
    FixWeak_Load(fx);
    if (!fx->cfg.reference || FixRef_Open(fx)) {
        if (fx->cfg.rescue && (fx->image_size > 0xFFFFFFFFull)) {
            // FAT32 (FatFs here without exFAT) cannot hold a file of 4 GB: say so before hours of work
            fx->cfg.rescue = false;
            snprintf(fx->summary, sizeof(fx->summary), "%s", STR_FIXER_NO_RESCUE_4GB_SUMMARY);
            ShowPrompt(false, "%s", STR_FIXER_NO_RESCUE_4GB);
        }
        FixerUI_Begin();
        CTR_ResetRefreshCount();
        CTR_TakeReadFlags();
        refresh_call_every = fx->cfg.refresh_every_read ? 0 : FIX_REFRESH_DEFAULT;
        FixerUI_SetConfig(&fx->cfg);
        if (fx->cfg.rescue) fx->rescue_on = FixRescue_Open(fx);
        res = fx_run_passes(fx, &ncsd, resume);
        FixRescue_Close(fx); // saved before the end screen, which may wait for hours
        FixWeak_Save(fx);
        FixRef_Close(fx);
        refresh_call_every = FIX_REFRESH_DEFAULT;
    }
    fvx_close(&fx->file);
    FixerUI_End(); // nothing to do if it never began
    if (res != FIXRES_REFERENCE) fx_end_signal(fx, res);
    // whenever the console is still on (fx_end_signal powers it off unless B was
    // pressed), stops included: the copy reads only the rescue image, which a stop leaves whole
    if ((res != FIXRES_REFERENCE) && ((fx->cfg.on_end != FIXEND_POWEROFF) || (res == FIXRES_ABORTED)))
        FixExport_Offer(fx, &ncsd);
    FixRescue_Free(fx);
    FixWeak_Free(fx);
    FixOff_Free(&fx->retry);
    FixOff_Free(&fx->retry_core);
    FixFiles_Free(fx);
    free(fx);
    return res;
}
