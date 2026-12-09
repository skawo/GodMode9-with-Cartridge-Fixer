// Cartridge Fixer: files in gm9/out/fixer/<name>/: report_<date>.txt, history.txt,
// bad.txt (retry list, built as bad_new.txt), resume.txt, debug_<date>.txt.

#include "fixer_int.h"
#include "fixerui.h"
#include "ncsd.h"
#include "command_ctr.h"
#include "rtc.h"
#include "timer.h"
#include "ui.h"

#include <stdarg.h>
#include <stdlib.h>

#define FIX_VERSION           "v" FIXER_VERSION
#define FIX_BUF_SIZE          0x2000u   // per output buffer
#define FIX_FLUSH_MS          5000      // flushed when this old (bad blocks are rare) or full
#define FIX_CHECKPOINT_MS     30000
#define FIX_RESUME_MAGIC      "fixer-resume-2"
#define FIX_MAX_LIST_FILE     (16u << 20)
// Last line of a complete bad_new.txt. bad.txt is replaced only by a list that has it,
// so a power cut while the list is being committed is caught up at the next pass start.
#define FIX_LIST_END          "# end of list"

void FixFiles_PathOf(const FixCtx* fx, char* out, const char* name) {
    snprintf(out, FIX_PATH_MAX, "%s/%s", fx->dir, name);
}

static bool ff_append(FixCtx* fx, const char* name, const char* data, u32 len) {
    char path[FIX_PATH_MAX];
    FIL f;
    UINT bw = 0;
    if (!len) return true;
    FixFiles_PathOf(fx, path, name);
    if (fvx_open(&f, path, FA_WRITE | FA_OPEN_ALWAYS) != FR_OK) { fx->sd_errors++; return false; }
    bool ok = (fvx_lseek(&f, fvx_size(&f)) == FR_OK) && (fvx_write(&f, data, len, &bw) == FR_OK) && (bw == len);
    if (fvx_close(&f) != FR_OK) ok = false;
    if (!ok) fx->sd_errors++;
    return ok;
}

bool FixFiles_Replace(FixCtx* fx, const char* path, const void* head, u32 head_len, const void* body, u32 body_len) {
    UINT bw = 0;
    bool ok = true;
    if (fvx_qsize(path) > (u64) head_len + body_len) fvx_unlink(path);
    if (head_len) ok = (fvx_qwrite(path, head, 0, head_len, &bw) == FR_OK) && (bw == head_len);
    if (ok && body_len) ok = (fvx_qwrite(path, body, head_len, body_len, &bw) == FR_OK) && (bw == body_len);
    if (!ok && fx) fx->sd_errors++;
    return ok;
}

static void ff_date(char* out, u32 size, bool for_name) {
    DsTime t;
    get_dstime(&t);
    snprintf(out, size, for_name ? "20%02lX%02lX%02lX_%02lX%02lX%02lX" : "20%02lX-%02lX-%02lX %02lX:%02lX:%02lX",
        (u32) t.bcd_Y, (u32) t.bcd_M, (u32) t.bcd_D, (u32) t.bcd_h, (u32) t.bcd_m, (u32) t.bcd_s);
}

static u64 ff_elapsed(const FixCtx* fx) {
    return fx->elapsed_before + timer_sec(fx->t_start);
}

static void ff_flush(FixCtx* fx) {
    char name[48];
    snprintf(name, sizeof(name), "report_%s.txt", fx->stamp);
    ff_append(fx, name, fx->rep_buf, fx->rep_len);
    if (!ff_append(fx, "bad_new.txt", fx->bad_buf, fx->bad_len)) fx->bad_list_lost = true;
    snprintf(name, sizeof(name), "debug_%s.txt", fx->stamp);
    ff_append(fx, name, fx->dbg_buf, fx->dbg_len);
    fx->rep_len = fx->bad_len = fx->dbg_len = 0;
    fx->t_flush = timer_start();
}

// A line for the report or the bad list. When it does not fit, the buffers are
// flushed and it is tried once more: a line is never cut.
static void PRINTF_ARGS(3) ff_out(FixCtx* fx, bool bad_list, const char* fmt, ...) {
    char* buf = bad_list ? fx->bad_buf : fx->rep_buf;
    u32* len = bad_list ? &fx->bad_len : &fx->rep_len;
    if (!bad_list && !fx->cfg.log) return;
    for (u32 i = 0; i < 2; i++) {
        va_list ap;
        u32 space = FIX_BUF_SIZE - *len;
        va_start(ap, fmt);
        int n = buf ? vsnprintf(buf + *len, space, fmt, ap) : -1;
        va_end(ap);
        if ((n >= 0) && ((u32) n < space)) {
            *len += (u32) n;
            return;
        }
        if (!i) ff_flush(fx);
    }
}

#define ff_report(fx, ...) ff_out(fx, false, __VA_ARGS__)
#define ff_bad(fx, ...)    ff_out(fx, true, __VA_ARGS__)

// Merged report line for a run of unverifiable level-3 blocks.
static void ff_flush_unver(FixCtx* fx) {
    if (!fx->unver_count) return;
    ff_report(fx, "UNVERIFIABLE l3 p%lu #%lu-%lu @%llX +%llX (their hash table block is bad)\n",
        fx->unver_part, fx->unver_first, fx->unver_first + fx->unver_count - 1, fx->unver_off, fx->unver_size);
    ff_bad(fx, "l3 %lu %lu 0x%llX 0x%llX UNVERIFIABLE\n", fx->unver_part, fx->unver_first,
        fx->unver_off, fx->unver_size);
    fx->unver_count = 0;
}

void FixFiles_Debug(FixCtx* fx, const char* fmt, ...) {
    va_list ap;
    if (!fx->dbg_buf) return;
    char line[384];
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (fx->dbg_len + sizeof(line) + 16 >= FIX_BUF_SIZE) ff_flush(fx);
    fx->dbg_len += snprintf(fx->dbg_buf + fx->dbg_len, FIX_BUF_SIZE - fx->dbg_len, "[%6llu] %s",
        ff_elapsed(fx), line);
    fx->dbg_len = min(fx->dbg_len, FIX_BUF_SIZE - 1);
}

void FixFiles_Note(FixCtx* fx, const char* fmt, ...) {
    char line[256], date[24];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    ff_flush_unver(fx); // keep the report in order
    ff_date(date, sizeof(date), false);
    ff_report(fx, "[%s] %s\n", date + 11, line);
    FixFiles_Debug(fx, "%s\n", line);
}

bool FixOff_Add(FixOffList* l, u64 off, u64 size) {
    if (l->n >= l->cap) {
        u32 cap = l->cap ? l->cap * 2 : 256;
        FixRange* r = (FixRange*) realloc(l->r, cap * sizeof(FixRange));
        if (!r) return false;
        l->r = r;
        l->cap = cap;
    }
    l->r[l->n].off = off;
    l->r[l->n].size = size ? size : 1;
    l->n++;
    l->added++;
    return true;
}

static int ff_cmp_range(const void* a, const void* b) {
    u64 x = ((const FixRange*) a)->off, y = ((const FixRange*) b)->off;
    return (x < y) ? -1 : (x > y) ? 1 : 0;
}

// Sorts and merges overlapping ranges, so FixOff_Has() can binary-search.
void FixOff_Sort(FixOffList* l) {
    if (!l->n) return;
    qsort(l->r, l->n, sizeof(FixRange), ff_cmp_range);
    u32 w = 0;
    for (u32 i = 1; i < l->n; i++) {
        FixRange* last = l->r + w;
        if (l->r[i].off <= last->off + last->size) {
            u64 end = max(last->off + last->size, l->r[i].off + l->r[i].size);
            last->size = end - last->off;
        } else l->r[++w] = l->r[i];
    }
    l->n = w + 1;
}

bool FixOff_Has(const FixOffList* l, u64 off) {
    u32 lo = 0, hi = l->n;
    while (lo < hi) { // first range starting after off
        u32 mid = (lo + hi) / 2;
        if (l->r[mid].off <= off) lo = mid + 1;
        else hi = mid;
    }
    return lo && (off < l->r[lo - 1].off + l->r[lo - 1].size);
}

void FixOff_Free(FixOffList* l) {
    free(l->r);
    memset(l, 0, sizeof(FixOffList));
}

// Lines "kind part index 0xoffset 0xsize RESULT"; the first '#' line names the
// image the list belongs to (another image: no list). `around`: also this many
// level-3 blocks on each side of each listed one.
static bool ff_load_list(const FixCtx* fx, const char* name, FixOffList* l, u32 around) {
    char path[FIX_PATH_MAX];
    FixFiles_PathOf(fx, path, name);
    u64 size = fvx_qsize(path);
    if (!size || (size > FIX_MAX_LIST_FILE)) return false;
    char* text = (char*) malloc(size + 1);
    UINT br = 0;
    if (!text || (fvx_qread(path, text, 0, size, &br) != FR_OK)) { free(text); return false; }
    text[br] = 0;
    const char* media = strstr(text, "media ");
    unsigned long long id = 0, img = 0;
    if (media && (sscanf(media, "media %llx size %llu", &id, &img) == 2) &&
        ((id != fx->media_id) || (img != fx->image_size))) {
        free(text);
        return false;
    }
    for (char* p = text; p && *p; ) {
        char* eol = strchr(p, '\n');
        if (eol) *eol = 0;
        char kind[16];
        unsigned long part, index;
        unsigned long long off, len;
        if ((*p != '#') && (sscanf(p, "%15s %lu %lu %llx %llx", kind, &part, &index, &off, &len) == 5) &&
            (off < fx->image_size)) {
            if (around && !strcmp(kind, "l3") && len && (len <= 0x10000)) {
                u64 a = (off > around * len) ? off - (around * len) : 0;
                FixOff_Add(l, a, min(off + ((around + 1) * len), fx->image_size) - a);
            } else FixOff_Add(l, off, min(len, fx->image_size - off));
        }
        p = eol ? eol + 1 : NULL;
    }
    free(text);
    FixOff_Sort(l);
    return l->n > 0;
}

bool FixFiles_LoadRetryList(FixCtx* fx) {
    FixOff_Free(&fx->retry);
    FixOff_Free(&fx->retry_core);
    if (!ff_load_list(fx, "bad.txt", &fx->retry_core, 0)) return false;
    if (!ff_load_list(fx, "bad.txt", &fx->retry, FIX_NEIGHBOUR_BLOCKS)) { // no memory: the list alone
        FixOff_Free(&fx->retry);
        for (u32 i = 0; i < fx->retry_core.n; i++) // a block left out would never be retried: no list then
            if (!FixOff_Add(&fx->retry, fx->retry_core.r[i].off, fx->retry_core.r[i].size)) return false;
    }
    return true;
}

bool FixFiles_LoadBadNew(FixCtx* fx, FixOffList* list) {
    ff_flush_unver(fx);
    ff_flush(fx);
    return ff_load_list(fx, "bad_new.txt", list, 0);
}

void FixFiles_Free(FixCtx* fx) {
    free(fx->rep_buf);
    free(fx->bad_buf);
    free(fx->dbg_buf);
    fx->rep_buf = fx->bad_buf = fx->dbg_buf = NULL;
}

static bool ff_commit_list(FixCtx* fx) {
    char path[FIX_PATH_MAX], newp[FIX_PATH_MAX], tail[sizeof(FIX_LIST_END) + 1] = { 0 };
    FixFiles_PathOf(fx, path, "bad.txt");
    FixFiles_PathOf(fx, newp, "bad_new.txt");
    u64 size = fvx_qsize(newp);
    u32 n = sizeof(tail) - 1; // the marker and its newline
    if ((size < n) || (fvx_qread(newp, tail, size - n, n, NULL) != FR_OK) ||
        strncmp(tail, FIX_LIST_END "\n", n)) return false;
    fvx_unlink(path);
    return fvx_rename(newp, path) == FR_OK;
}

void FixFiles_MakeDir(FixCtx* fx, const char* path) {
    const char* name = strrchr(path, '/');
    name = name ? name + 1 : path;
    char clean[64];
    u32 n = 0;
    for (; *name && (*name != '.') && (n < sizeof(clean) - 1); name++)
        clean[n++] = (((*name >= '0') && (*name <= '9')) || ((*name >= 'A') && (*name <= 'Z')) ||
            ((*name >= 'a') && (*name <= 'z')) || (*name == '-')) ? *name : '_';
    clean[n] = 0;
    snprintf(fx->dir, sizeof(fx->dir), "%s/%s", FIXER_DIR, n ? clean : "image");
    fvx_rmkdir(fx->dir);
}

void FixFiles_BeginPass(FixCtx* fx) {
    char date[24];
    char cfgtxt[512];
    if (!fx->rep_buf) fx->rep_buf = (char*) malloc(FIX_BUF_SIZE);
    if (!fx->bad_buf) fx->bad_buf = (char*) malloc(FIX_BUF_SIZE);
    if (fx->cfg.debug_log && !fx->dbg_buf) fx->dbg_buf = (char*) malloc(FIX_BUF_SIZE);
    fx->t_start = fx->t_checkpoint = fx->t_flush = timer_start();
    fx->refresh_start = CTR_GetRefreshCount(); // a resumed pass counts from here
    ff_date(date, sizeof(date), false);
    if (fx->resuming) {
        ff_report(fx, "\n--- resumed %s at partition %lu, ExeFS file %lu, level-3 block %lu ---\n",
            date, fx->resume_part, fx->resume_exefs, fx->resume_l3);
        ff_bad(fx, "\n"); // a power cut may have left a line without its end
        ff_flush(fx);
        return;
    }
    ff_date(fx->stamp, sizeof(fx->stamp), true);
    char path[FIX_PATH_MAX], passes[48];
    ff_commit_list(fx); // a finished list a power cut left uncommitted
    FixFiles_PathOf(fx, path, "bad_new.txt");
    fvx_unlink(path);
    fx->bad_list_lost = false;
    ff_bad(fx, "# bad blocks, pass %lu (%s), started %s, media %016llX size %llu\n", fx->pass_no,
        FixerMode_Name(fx->mode), date, fx->media_id, fx->image_size);
    FixerCfg_Format(&fx->cfg, cfgtxt, sizeof(cfgtxt));
    if (fx->pass_total) snprintf(passes, sizeof(passes), "%lu/%lu", fx->pass_no, fx->pass_total);
    else snprintf(passes, sizeof(passes), "%lu (until stable, max %lu)", fx->pass_no, (u32) FIX_STABLE_MAX_PASSES);
    ff_report(fx, "CARTRIDGE FIXER " FIX_VERSION " REPORT\nImage: %s\nMedia ID: %016llX, size %llu MiB\n"
        "Pass %s: %s\nStarted: %s\nSettings:\n%s\n", fx->path, fx->media_id, fx->image_size >> 20,
        passes, FixerMode_Name(fx->mode), date, cfgtxt);
    if (fx->ref_on) {
        FixerRef_PathOf(fx->path, path, sizeof(path));
        ff_report(fx, "Reference: %s (partitions %02X, decrypted hashes %02X)\n\n", path, fx->ref_parts,
            fx->ref_decrypt);
    }
    ff_flush(fx);
}

static bool ff_merge_unver(FixCtx* fx, const FixUnit* u) {
    if ((u->kind != UK_L3) || (u->size == 0)) return false;
    if (fx->unver_count && (fx->unver_part == u->part) && (fx->unver_off + fx->unver_size == u->off)) {
        fx->unver_size += u->size;
        fx->unver_count++;
        return true;
    }
    ff_flush_unver(fx);
    fx->unver_part = u->part;
    fx->unver_first = u->index;
    fx->unver_off = u->off;
    fx->unver_size = u->size;
    fx->unver_count = 1;
    return true;
}

void FixFiles_UnitDone(FixCtx* fx, const FixUnit* u, UnitResult r, const char* detail) {
    volatile u32 rv = r; // by value: UnitResult is one byte on the ARM9
    if (rv >= UR_COUNT) return; // never index st.n out of range
    if ((r == UR_ABORTED) || (r == UR_STOPPED)) return; // redone on resume
    fx->st.n[r]++;
    // only ExeFS files and level-3 blocks have a resume point of their own
    if (((u->kind != UK_L3) && (u->kind != UK_EXEFS_FILE)) || !u->expected) fx->redo_n[r]++;
    // only blocks with a resume point of their own: the rest is read again on resume
    if ((r == UR_OK) && (fx->mode == FIXMODE_RETRY) && u->expected && ((u->kind == UK_L3) ||
        (u->kind == UK_EXEFS_FILE))) {
        if (FixOff_Has(&fx->retry_core, u->off)) fx->st.ok_listed++;
        else if (FixOff_Has(&fx->retry, u->off)) fx->st.ok_around++;
    }
    // read wrong at least once (not a block B or a silent cartridge cut short, nor one under a bad table)
    if ((u->kind == UK_L3) && (r != UR_OK) && (r != UR_UNVERIFIABLE) && (r != UR_ABORTED) && (r != UR_STOPPED))
        FixWeak_Mark(fx, u->off, u->size);
    if (r == UR_OK) return;
    FixerUI_SetStats(&fx->st);
    if ((r == UR_UNVERIFIABLE) && ff_merge_unver(fx, u)) return;
    ff_flush_unver(fx);

    char date[24], files[160] = { 0 };
    ff_date(date, sizeof(date), false);
    if ((u->kind == UK_L3) && fx->names) FixNames_Describe(fx, u->off, u->size, files, sizeof(files));
    ff_report(fx, "[%s] %-12s %s p%lu #%lu @%llX +%lX%s%s%s%s\n", date + 11, FixResultName(r),
        FixKindName(u->kind), u->part, u->index, u->off, u->size, (detail && *detail) ? " | " : "",
        detail ? detail : "", *files ? " | files: " : "", files);
    if (r != UR_FIXED) // every verdict left here is still bad
        ff_bad(fx, "%s %lu %lu 0x%llX 0x%lX %s\n", FixKindName(u->kind), u->part, u->index, u->off,
            u->size, FixResultName(r));
    FixFiles_Debug(fx, "%s %s p%lu #%lu @%llX: %s\n", FixResultName(r), FixKindName(u->kind),
        u->part, u->index, u->off, detail ? detail : "");
    if (timer_msec(fx->t_flush) >= FIX_FLUSH_MS) ff_flush(fx);
}

// Never before the point this pass was itself resumed from: the saved counts
// already hold everything before it (else they would count those blocks twice).
static void ff_resume_point(const FixCtx* fx, u32* part, u32* exefs, u32* l3) {
    *part = fx->part;
    *exefs = fx->cur_exefs;
    *l3 = fx->cur_l3;
    bool behind = (*part < fx->resume_part) || ((*part == fx->resume_part) &&
        ((*exefs < fx->resume_exefs) || ((*exefs == fx->resume_exefs) && (*l3 < fx->resume_l3))));
    if (!behind) return;
    *part = fx->resume_part;
    *exefs = fx->resume_exefs;
    *l3 = fx->resume_l3;
}

void FixFiles_Checkpoint(FixCtx* fx, bool force) {
    if (!force && (timer_msec(fx->t_checkpoint) < FIX_CHECKPOINT_MS)) return;
    char buf[1536], date[24], path[FIX_PATH_MAX];
    u32 part, exefs, l3;
    u32 progress = fx->st.bytes_total ? (u32) min(100ull, (fx->st.bytes_done * 100) / fx->st.bytes_total) : 0;
    ff_resume_point(fx, &part, &exefs, &l3);
    ff_flush_unver(fx);
    ff_flush(fx);
    ff_date(date, sizeof(date), false);
    u32 len = (u32) snprintf(buf, sizeof(buf),
        "magic=" FIX_RESUME_MAGIC "\nmedia=%llu\nimage=%llu\nstamp=%s\nsaved=%s\nprogress=%lu\n"
        "pass_no=%lu\npass_mode=%lu\npart=%lu\nexefs=%lu\nl3=%lu\nelapsed=%llu\nbytes_done=%llu\n"
        "bytes_total=%llu\nxfer=%lu\nnear=%lu\nok_listed=%lu\nok_around=%lu\nprev_bad=%lu\nprev_unsaved=%lu\n"
        "idle_passes=%lu\n",
        fx->media_id, fx->image_size, fx->stamp, date, progress, fx->pass_no, fx->mode, part, exefs, l3,
        ff_elapsed(fx), fx->st.bytes_done - min(fx->redo_bytes, fx->st.bytes_done), fx->st.bytes_total,
        fx->st.transfer_errors, fx->st.near_misses, fx->st.ok_listed, fx->st.ok_around, fx->prev_bad, fx->prev_unsaved,
        fx->idle_passes);
    // counts without what a resume checks again (see redo_n)
    for (u32 i = 0; (i < UR_COUNT) && (len < sizeof(buf)); i++)
        len += (u32) snprintf(buf + len, sizeof(buf) - len, "n%lu=%lu\n", i,
            fx->st.n[i] - min(fx->redo_n[i], fx->st.n[i]));
    if (len < sizeof(buf)) len += FixerCfg_Format(&fx->cfg, buf + len, sizeof(buf) - len);
    // rescue map first: a power cut in between then leaves a map newer than the
    // resume point (blocks checked again), never the other way round
    FixRescue_Close(fx); // reopened on the next write
    FixWeak_Save(fx);
    FixFiles_PathOf(fx, path, "resume.txt");
    FixFiles_Replace(fx, path, buf, min(len, (u32) sizeof(buf) - 1), NULL, 0);
    fx->t_checkpoint = timer_start();
    FixerUI_Heartbeat(); // SD writes, not a silent cartridge
}

void FixFiles_DropResume(FixCtx* fx) {
    char path[FIX_PATH_MAX];
    FixFiles_PathOf(fx, path, "resume.txt");
    fvx_unlink(path);
}

static bool ff_kv(const char* text, const char* key, u64* out) {
    u32 klen = strlen(key);
    for (const char* p = text; p && *p; p = strchr(p, '\n'), p = p ? p + 1 : NULL) {
        if (!strncmp(p, key, klen) && (p[klen] == '=')) {
            *out = strtoull(p + klen + 1, NULL, 10);
            return true;
        }
    }
    return false;
}

// The resume file, if it belongs to this image and points inside it.
static char* ff_resume_for(FixCtx* fx) {
    char path[FIX_PATH_MAX];
    FixFiles_PathOf(fx, path, "resume.txt");
    u64 size = fvx_qsize(path), media = 0, image = 0, part = 0;
    char* text = (size && (size <= 4096)) ? (char*) malloc(size + 1) : NULL;
    UINT br = 0;
    if (!text || (fvx_qread(path, text, 0, size, &br) != FR_OK)) {
        free(text);
        return NULL;
    }
    text[br] = 0;
    const char* st = strstr(text, "stamp=");
    if (!strstr(text, "magic=" FIX_RESUME_MAGIC) || !ff_kv(text, "media", &media) || !ff_kv(text, "image", &image) ||
        (media != fx->media_id) || (image != fx->image_size) || !st || !isdigit((unsigned char) st[6]) ||
        !ff_kv(text, "part", &part) || (part >= countof(((NcsdHeader*) 0)->partitions))) {
        free(text);
        return NULL;
    }
    return text;
}

static bool ff_probe(FixCtx* fx, const char* path) {
    NcsdHeader ncsd;
    UINT br = 0;
    if ((fvx_qread(path, &ncsd, 0, sizeof(ncsd), &br) != FR_OK) || (br != sizeof(ncsd))) return false;
    fx->media_id = ncsd.mediaId;
    fx->image_size = (u64) ncsd.size * NCSD_MEDIA_UNIT;
    return true;
}

bool FixFiles_LoadResume(FixCtx* fx) {
    char* text = ff_resume_for(fx);
    u64 v = 0;
    if (!text) return false;
    char* st = strstr(text, "stamp=");
    if (st) sscanf(st + 6, "%23[0-9_]", fx->stamp);
    if (ff_kv(text, "pass_no", &v)) fx->pass_no = (u32) max(1ull, v);
    if (ff_kv(text, "pass_mode", &v)) fx->mode = (u32) min(v, (u64) FIXMODE_SCAN);
    if (ff_kv(text, "part", &v)) fx->resume_part = (u32) v;
    if (ff_kv(text, "exefs", &v)) fx->resume_exefs = (u32) v;
    if (ff_kv(text, "l3", &v)) fx->resume_l3 = (u32) v;
    if (ff_kv(text, "elapsed", &v)) fx->elapsed_before = v;
    if (ff_kv(text, "bytes_done", &v)) fx->st.bytes_done = v;
    if (ff_kv(text, "xfer", &v)) fx->st.transfer_errors = (u32) v;
    if (ff_kv(text, "near", &v)) fx->st.near_misses = (u32) v;
    if (ff_kv(text, "ok_listed", &v)) fx->st.ok_listed = (u32) v;
    if (ff_kv(text, "ok_around", &v)) fx->st.ok_around = (u32) v;
    if (ff_kv(text, "prev_bad", &v)) fx->prev_bad = (u32) v;
    if (ff_kv(text, "prev_unsaved", &v)) fx->prev_unsaved = (u32) v;
    if (ff_kv(text, "idle_passes", &v)) fx->idle_passes = (u32) min(v, (u64) FIX_STABLE_IDLE_PASSES);
    for (u32 i = 0; i < UR_COUNT; i++) {
        char key[8];
        snprintf(key, sizeof(key), "n%lu", i);
        if (ff_kv(text, key, &v)) fx->st.n[i] = (u32) v;
    }
    FixerCfg_Parse(&fx->cfg, text); // the interrupted pass keeps its own settings
    free(text);
    fx->resuming = *fx->stamp != 0;
    if (fx->resuming && (fx->mode == FIXMODE_RETRY)) fx->resuming = FixFiles_LoadRetryList(fx);
    return fx->resuming;
}

// For the checks made before a run.
static FixCtx* ff_ctx(const char* path) {
    FixCtx* fx = (FixCtx*) calloc(1, sizeof(FixCtx));
    if (fx) FixFiles_MakeDir(fx, path);
    return fx;
}

bool FixerHasResume(const char* path, char* desc, u32 desc_size) {
    FixCtx* fx = ff_ctx(path);
    if (!fx) return false;
    // only a resume point of this very image, that can really be resumed;
    // the cartridge is read only when there is a resume file to check
    char rpath[FIX_PATH_MAX];
    FixFiles_PathOf(fx, rpath, "resume.txt");
    char* text = (fvx_qsize(rpath) && ff_probe(fx, path)) ? ff_resume_for(fx) : NULL;
    u64 pass = 0, mode = 0, prog = 0;
    if (text && ff_kv(text, "pass_mode", &mode) && (mode == FIXMODE_RETRY) && !FixFiles_LoadRetryList(fx)) {
        free(text);
        text = NULL;
    }
    FixOff_Free(&fx->retry);
    FixOff_Free(&fx->retry_core);
    bool found = (text != NULL);
    if (found && desc) {
        char saved[24] = "?";
        char* s = strstr(text, "saved=");
        // '-' last in the set: after "0-9", newlib reads "9-:" as a range and the date stopped at the year
        if (s) sscanf(s + 6, "%23[0-9: -]", saved);
        ff_kv(text, "pass_no", &pass);
        ff_kv(text, "progress", &prog);
        snprintf(desc, desc_size, STR_FIXER_RESUME_DESC, pass, FixerMode_Label((u32) mode), prog, saved);
    }
    free(text);
    free(fx);
    return found;
}

u32 FixerRetryCount(const char* path) {
    FixCtx* fx = ff_ctx(path);
    if (!fx) return 0;
    if (ff_probe(fx, path)) FixFiles_LoadRetryList(fx);
    u32 n = fx->retry_core.added; // blocks, not the ranges they merge into
    FixOff_Free(&fx->retry);
    FixOff_Free(&fx->retry_core);
    free(fx);
    return n;
}

void FixerDropResume(const char* path) {
    FixCtx* fx = ff_ctx(path);
    if (fx) FixFiles_DropResume(fx);
    free(fx);
}

static void ff_history(FixCtx* fx, bool completed) {
    char line[480], date[24], ok[80];
    const u32* n = fx->st.n;
    u64 s = ff_elapsed(fx);
    ff_date(date, sizeof(date), false);
    // a retry pass reads the hash tables, and the blocks around its list, on top: counted apart
    if (fx->mode == FIXMODE_RETRY)
        snprintf(ok, sizeof(ok), "%lu (+%lu hash table blocks, +%lu blocks around)", fx->st.ok_listed,
            n[UR_OK] - min(fx->st.ok_listed + fx->st.ok_around, n[UR_OK]), fx->st.ok_around);
    else snprintf(ok, sizeof(ok), "%lu", n[UR_OK]);
    snprintf(line, sizeof(line), "%s | pass %lu %-16s | %3llu:%02llu:%02llu | ok %s fixed %lu rescued %lu "
        "unfixable %lu skipped %lu short %lu unreadable %lu unverifiable %lu scan_bad %lu | still bad %lu | "
        "retry limit %lu | refreshes %lu | transfer errors %lu | cart restarts %lu | near misses %lu | %s\n", date,
        fx->pass_no, FixerMode_Name(fx->mode), s / 3600, (s / 60) % 60, s % 60, ok, n[UR_FIXED], n[UR_RESCUED],
        n[UR_UNFIXABLE], n[UR_SKIPPED], n[UR_SHORT], n[UR_UNREADABLE], n[UR_UNVERIFIABLE], n[UR_SCAN_BAD],
        FixerStats_Bad(&fx->st), fx->cfg.retries_before_skip, CTR_GetRefreshCount() - fx->refresh_start,
        fx->st.transfer_errors, fx->st.cart_restarts, fx->st.near_misses,
        completed ? "completed" : fx->cart_stopped ? "CARTRIDGE STOPPED" : "aborted");
    ff_append(fx, "history.txt", line, strlen(line));
    ff_report(fx, "\n%s", line);

    // the final prompt: the first pass of the run on a line, the others summed up
    if (fx->summed) {
        if (!fx->later_first) fx->later_first = fx->pass_no;
        fx->later_fixed += n[UR_FIXED];
        fx->later_stopped = !completed;
        return;
    }
    // GodMode9 does not wrap a prompt: every line stays within the bottom screen (53 characters)
    const char* mode = (fx->mode == FIXMODE_RETRY) ? STR_FIXER_SUM_RETRY : (fx->mode == FIXMODE_SCAN) ?
        STR_FIXER_SUM_SCAN : STR_FIXER_SUM_FULL;
    u32 len = strlen(fx->summary);
    snprintf(fx->summary + len, sizeof(fx->summary) - len, STR_FIXER_SUM_FIRST, fx->pass_no, mode, n[UR_FIXED],
        FixerStats_Bad(&fx->st), completed ? "" : STR_FIXER_SUM_STOPPED);
    fx->summed = true;
}

void FixFiles_EndPass(FixCtx* fx, bool completed) {
    ff_flush_unver(fx);
    FixFiles_Debug(fx, "refreshes %lu, transfer errors %lu, slowest screen update %lu ms\n",
        CTR_GetRefreshCount() - fx->refresh_start, fx->st.transfer_errors, FixerUI_MaxTickMs());
    // B during the gap copy: the pass is not over (resumed at its very end)
    if (completed && fx->rescue_on && !FixRescue_CopyGaps(fx)) completed = false;
    ff_history(fx, completed);
    if (completed) {
        // the new list replaces the old one only once the pass looked at everything,
        // and only if all of it was written (else the old one is better than none)
        ff_flush(fx);
        if (!fx->bad_list_lost) ff_bad(fx, "%s\n", FIX_LIST_END);
        ff_flush(fx);
        FixFiles_DropResume(fx);
        if (fx->bad_list_lost || !ff_commit_list(fx)) fx->sd_errors++;
    } else FixFiles_Checkpoint(fx, true);
    ff_flush(fx);
}

// Short enough for one prompt (GodMode9 cuts at 512 characters) whatever the number
// of passes, and no line wider than the bottom screen (it does not wrap).
u32 FixFiles_History(FixCtx* fx, char* out, u32 out_size) {
    char name[48], sd[128] = { 0 }, later[192] = { 0 }, bad[160] = { 0 };
    u32 still = FixerStats_Bad(&fx->st), seen = fx->st.n[UR_RESCUED];
    snprintf(name, sizeof(name), "report_%s.txt", fx->stamp);
    char span[UTF_BUFFER_BYTESIZE(24)];
    if (fx->later_first == fx->pass_no) snprintf(span, sizeof(span), STR_FIXER_SUM_PASS, fx->pass_no);
    else snprintf(span, sizeof(span), STR_FIXER_SUM_PASSES, fx->later_first, fx->pass_no);
    if (fx->later_first) {
        u32 len = snprintf(later, sizeof(later), STR_FIXER_SUM_LATER, span, fx->later_fixed,
            fx->cfg.retries_before_skip);
        if (fx->later_stopped && (len < sizeof(later)))
            snprintf(later + len, sizeof(later) - len, "%s", STR_FIXER_SUM_LAST_STOPPED);
    }
    if (still && seen) snprintf(bad, sizeof(bad), STR_FIXER_SUM_STILL_SAVED, still, seen,
        fx->rescue_on ? STR_FIXER_SUM_IN_RESCUE : STR_FIXER_SUM_READ_ONCE);
    else if (still && fx->later_first) snprintf(bad, sizeof(bad), STR_FIXER_SUM_STILL, still);
    if (fx->sd_errors) snprintf(sd, sizeof(sd), STR_FIXER_SUM_SD, fx->sd_errors);
    u32 len = snprintf(out, out_size, "%s%s%s%s", fx->summary, later, bad, sd);
    if (len >= out_size) return len;
    return len + snprintf(out + len, out_size - len, STR_FIXER_SUM_DETAILS, fx->dir + 3,
        (fx->cfg.log && *fx->stamp) ? name : "history.txt");
}
