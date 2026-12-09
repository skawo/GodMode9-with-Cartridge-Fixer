// Cartridge Fixer: weak blocks and the export for Luma's LayeredFS.
// weak.map holds one bit per 4 KB of the image, set for every level-3 block that
// ever read wrong. After a run, the game files over those blocks can be copied
// from the rescue image to /luma/titles/<id>/romfs, where Luma loads them
// instead of reading the worn chip. A file over those blocks that never read
// right goes from its best read (marked BEST READ in layeredfs.txt), written
// again once it reads right; any other file goes only if it is verified.

#include "fixer_int.h"
#include "fixerui.h"
#include "hid.h"
#include "fsutil.h"
#include "ncsd.h"
#include "ui.h"

#define WEAK_MAP        "weak.map"
#define WEAK_MAGIC      "FXWMAP1"
#define WEAK_BLOCK      0x1000u
#define EXP_LIST        "layeredfs.txt"
#define EXP_CHUNK       0x40000u
#define EXP_HASH_MAX    0x100000u       // RomFS hash region, read at once
#define EXP_META_MAX    (8u << 20)      // level-3 directory and file tables
#define EXP_PATH_MAX    256
#define EXP_LIST_MAX    0x20000u
#define EXP_SPARE       (16ull << 20)   // left free on the SD card
#define EXP_MAX_DEPTH   16
#define EXP_FILE_COST   0x40000u        // a file's folder scans take about as long as 256 KB

typedef struct {
    char magic[8];
    u64 media_id;
    u64 image_size;
} WkHeader;

static void wk_header(const FixCtx* fx, WkHeader* h) {
    memset(h, 0, sizeof(WkHeader));
    memcpy(h->magic, WEAK_MAGIC, sizeof(WEAK_MAGIC));
    h->media_id = fx->media_id;
    h->image_size = fx->image_size;
}

void FixWeak_Load(FixCtx* fx) {
    char path[FIX_PATH_MAX];
    WkHeader want, have;
    fx->weak_map_bytes = (u32) (((fx->image_size + WEAK_BLOCK - 1) / WEAK_BLOCK + 7) / 8);
    fx->weak_map = (u8*) calloc(1, fx->weak_map_bytes);
    if (!fx->weak_map) return;
    FixFiles_PathOf(fx, path, WEAK_MAP);
    wk_header(fx, &want);
    // a map of another image is never read; a damaged one is dropped (the map starts empty)
    if ((fvx_qsize(path) == sizeof(WkHeader) + fx->weak_map_bytes) &&
        (fvx_qread(path, &have, 0, sizeof(have), NULL) == FR_OK) && !memcmp(&want, &have, sizeof(want))) {
        if (fvx_qread(path, fx->weak_map, sizeof(have), fx->weak_map_bytes, NULL) != FR_OK)
            memset(fx->weak_map, 0, fx->weak_map_bytes);
    }
}

void FixWeak_Mark(FixCtx* fx, u64 off, u32 size) {
    if (!fx->weak_map || !size || (off >= fx->image_size)) return;
    u64 end = min(off + size, fx->image_size);
    for (u64 b = off / WEAK_BLOCK; b * WEAK_BLOCK < end; b++) {
        u8 bit = (u8) (1u << (b & 7));
        if (fx->weak_map[b >> 3] & bit) continue;
        fx->weak_map[b >> 3] |= bit;
        fx->weak_dirty = true;
    }
}

static bool wk_any(const FixCtx* fx, u64 off, u64 size) {
    u64 end = min(off + size, fx->image_size);
    for (u64 b = off / WEAK_BLOCK; b * WEAK_BLOCK < end; b++)
        if (fx->weak_map[b >> 3] & (1u << (b & 7))) return true;
    return false;
}

void FixWeak_Save(FixCtx* fx) {
    char path[FIX_PATH_MAX];
    WkHeader h;
    if (!fx->weak_map || !fx->weak_dirty) return;
    wk_header(fx, &h);
    FixFiles_PathOf(fx, path, WEAK_MAP);
    if (FixFiles_Replace(fx, path, &h, sizeof(h), fx->weak_map, fx->weak_map_bytes)) fx->weak_dirty = false;
}

void FixWeak_Free(FixCtx* fx) {
    FixWeak_Save(fx);
    free(fx->weak_map);
    fx->weak_map = NULL;
}

// --- export ---------------------------------------------------------------

typedef struct {
    u32 files;
    u64 bytes;
} ExpCount;

typedef struct {
    ExpCount weak;          // over weak blocks and not on the SD card yet
    ExpCount all;           // every verified file, and the weak ones never read right
    ExpCount unverified;    // over weak blocks, never read right: copied from their best read
    ExpCount in_update;     // left out: the installed update has its own copy
} ExpPlan;

typedef struct {
    FixCtx* fx;
    u64 data_off;           // file data, in the image
    u32 data_rel;           // file data, in the NCCH
    u8* meta;               // level-3 header and tables, decrypted
    u32 meta_size;
    bool update;            // an update is installed and mounted (G:/romfs)
    bool weak_only;         // what is being copied
    char root[64];          // 0:/luma/titles/<id>/romfs
    char* list;             // layeredfs.txt
    u32 list_len;
    char* prev;             // layeredfs.txt as the last copy left it
    u64 done, total, work;  // work: bytes plus EXP_FILE_COST a file (progress, time left)
    bool failed, cancelled, b_up;
    char dir[EXP_PATH_MAX + 64]; // the last folder made: files come folder by folder
} ExpCtx;

typedef void (*ExpFileFn)(ExpCtx* e, const RomFsLv3FileMeta* f, const char* path, void* arg);

static bool exp_verified(FixCtx* fx, u64 off, u64 size) {
    for (u64 done = 0; done < size; done += EXP_CHUNK)
        if (!FixRescue_Has(fx, off + done, (u32) min((u64) EXP_CHUNK, size - done))) return false;
    return true;
}

// best: what the image holds even where nothing read right (a file never read right)
static bool exp_read(FixCtx* fx, void* buf, u64 off, u32 size, u32 rel, bool best) {
    if (!(best ? FixRescue_ReadAny : FixRescue_Read)(fx, off, buf, size)) return false;
    FixDecrypt(fx, buf, rel, size, UK_L3);
    return true;
}

// UTF-16 name to UTF-8 (FatFs here takes UTF-8 paths); a character FAT cannot
// take, a dot name, or a name that does not fit makes the path unusable (skipped).
static bool exp_name(char* out, u32 out_size, const u16* wname, u32 name_len) {
    u32 len = 0;
    for (u32 i = 0; i < name_len / 2; i++) {
        u16 c = wname[i];
        if ((c < 0x20) || ((c < 0x80) && strchr("/\\<>:\"|?*", (char) c)) || ((c >= 0xD800) && (c <= 0xDFFF)))
            return false;
        if ((c < 0x80) && (len + 2 < out_size)) out[len++] = (char) c;
        else if ((c < 0x800) && (len + 3 < out_size)) {
            out[len++] = (char) (0xC0 | (c >> 6));
            out[len++] = (char) (0x80 | (c & 0x3F));
        } else if (len + 4 < out_size) {
            out[len++] = (char) (0xE0 | (c >> 12));
            out[len++] = (char) (0x80 | ((c >> 6) & 0x3F));
            out[len++] = (char) (0x80 | (c & 0x3F));
        } else return false;
    }
    out[len] = 0;
    return (len > 0) && (out[len - 1] != '.') && (out[len - 1] != ' '); // also rules out "." and ".."
}

// "/dir/sub/file" of a file entry; false if a name or the depth is not usable.
static bool exp_path(const ExpCtx* e, const RomFsLv3FileMeta* f, char* out, u32 out_size) {
    const RomFsLv3Header* h = (const RomFsLv3Header*) (const void*) e->meta;
    const u8* dm = e->meta + h->offset_dirmeta;
    u32 parents[EXP_MAX_DEPTH], depth = 0;
    for (u32 off = f->offset_parent; off; ) {
        if ((depth == EXP_MAX_DEPTH) || ((u64) off + 0x18 > h->size_dirmeta)) return false;
        parents[depth++] = off;
        off = ((const RomFsLv3DirMeta*) (const void*) (dm + off))->offset_parent;
    }
    u32 len = 0;
    while (depth--) {
        const RomFsLv3DirMeta* d = (const RomFsLv3DirMeta*) (const void*) (dm + parents[depth]);
        if (((u64) parents[depth] + 0x18 + d->name_len > h->size_dirmeta) || (len + 2 >= out_size)) return false;
        out[len++] = '/';
        if (!exp_name(out + len, out_size - len, d->wname, d->name_len)) return false;
        len += strlen(out + len);
    }
    if (len + 2 >= out_size) return false;
    out[len++] = '/';
    return exp_name(out + len, out_size - len, f->wname, f->name_len);
}

static void exp_walk(ExpCtx* e, ExpFileFn fn, void* arg) {
    const RomFsLv3Header* h = (const RomFsLv3Header*) (const void*) e->meta;
    const u8* fm = e->meta + h->offset_filemeta;
    char path[EXP_PATH_MAX];
    for (u32 pos = 0; (pos + 0x20 <= h->size_filemeta) && !e->failed && !e->cancelled; ) {
        const RomFsLv3FileMeta* f = (const RomFsLv3FileMeta*) (const void*) (fm + pos);
        if ((u64) pos + 0x20 + f->name_len > h->size_filemeta) break;
        if (f->size_data && exp_path(e, f, path, sizeof(path))) fn(e, f, path, arg);
        pos += 0x20 + align(f->name_len, 4);
    }
}

// The file's data lies in the image (u64 sums: the sizes come from the metadata).
static bool exp_in_image(const ExpCtx* e, const RomFsLv3FileMeta* f) {
    u64 room = e->fx->image_size - e->data_off;
    return (f->offset_data <= room) && (f->size_data <= room - f->offset_data);
}

static void exp_dest(const ExpCtx* e, const char* path, char* out, u32 out_size) {
    snprintf(out, out_size, "%s%s", e->root, path);
}

static bool exp_in_update(const char* path) {
    char upd[EXP_PATH_MAX + 16];
    snprintf(upd, sizeof(upd), "G:/romfs%s", path);
    return fvx_stat(upd, NULL) == FR_OK;
}

static void exp_add(ExpCount* c, u64 bytes) {
    c->files++;
    c->bytes += bytes;
}

// A best read needs every 4 KB block read at least once: verified, or read
// wrong (weak). A block never read holds nothing in the rescue image.
static bool exp_best_ok(FixCtx* fx, u64 off, u64 size) {
    for (u64 b = off & ~0xFFFull; b < off + size; b += 0x1000) {
        u64 s = max(b, off), t = min(b + 0x1000, off + size);
        if (!FixRescue_Has(fx, s, (u32) (t - s)) && !wk_any(fx, b, 0x1000)) return false;
    }
    return true;
}

// A file on the SD card at its size is kept, except a best read copied before
// that now reads right: it is written again.
static bool exp_keep(const ExpCtx* e, const char* path, bool verified) {
    char key[EXP_PATH_MAX + 16];
    if (!verified || !e->prev) return true;
    snprintf(key, sizeof(key), "\nBEST READ %s\n", path);
    return !strstr(e->prev, key);
}

static void exp_plan_file(ExpCtx* e, const RomFsLv3FileMeta* f, const char* path, void* arg) {
    ExpPlan* p = (ExpPlan*) arg;
    // the count can take minutes: a new press of B skips the copy (not the one that stopped the run)
    if (!CheckButton(BUTTON_B)) e->b_up = true;
    else if (e->b_up) e->cancelled = true;
    if (!exp_in_image(e, f)) return;
    u64 off = e->data_off + f->offset_data;
    bool weak = wk_any(e->fx, off, f->size_data);
    bool verified = exp_verified(e->fx, off, f->size_data);
    if (!verified && !exp_best_ok(e->fx, off, f->size_data)) return; // not all read yet: on the cartridge
    if (e->update && exp_in_update(path)) { exp_add(&p->in_update, f->size_data); return; }
    // only weak files are looked up on the SD card (each look scans its folder):
    // they decide the question; the copy skips any file already there
    char dest[EXP_PATH_MAX + 64];
    exp_dest(e, path, dest, sizeof(dest));
    if (weak && (fvx_qsize(dest) == f->size_data) && exp_keep(e, path, verified)) return;
    if (!verified) exp_add(&p->unverified, f->size_data);
    exp_add(&p->all, f->size_data);
    if (weak) exp_add(&p->weak, f->size_data);
}

static void exp_note(ExpCtx* e, const char* what, const char* path) {
    if (e->list && (e->list_len + strlen(path) + 24 < EXP_LIST_MAX))
        e->list_len += (u32) snprintf(e->list + e->list_len, EXP_LIST_MAX - e->list_len, "%s %s\n", what, path);
}

// Written under its own name: each file made in a FAT folder of thousands
// costs whole scans of it, and a .part renamed after doubled them. A copy cut
// short is deleted; one a power cut leaves half done has the wrong size, so
// the next copy writes it again. A file already there at its size is kept.
// 0: failed, 1: copied, 2: already there.
static u32 exp_copy(ExpCtx* e, const RomFsLv3FileMeta* f, const char* dest, u8* buf, bool best, bool keep) {
    FIL out;
    UINT bw = 0;
    char dir[EXP_PATH_MAX + 64];
    snprintf(dir, sizeof(dir), "%s", dest);
    *strrchr(dir, '/') = 0;
    if (strcmp(dir, e->dir)) {
        if (fvx_rmkdir(dir) != FR_OK) return 0;
        strcpy(e->dir, dir);
    }
    if (fvx_open(&out, dest, FA_WRITE | FA_OPEN_ALWAYS) != FR_OK) return 0;
    if (keep && (fvx_size(&out) == f->size_data)) {
        fvx_close(&out);
        return 2; // left out of the total too
    }
    e->work += EXP_FILE_COST + f->size_data; // counted when the file starts
    bool ok = !fvx_size(&out) || ((fvx_close(&out) == FR_OK) &&
        (fvx_open(&out, dest, FA_WRITE | FA_CREATE_ALWAYS) == FR_OK)); // another size: written again
    if (!ok) return 0;
    for (u64 at = 0; ok && (at < f->size_data); at += EXP_CHUNK) {
        u32 n = (u32) min((u64) EXP_CHUNK, f->size_data - at);
        ok = exp_read(e->fx, buf, e->data_off + f->offset_data + at, n, e->data_rel + (u32) (f->offset_data + at), best) &&
            (fvx_write(&out, buf, n, &bw) == FR_OK) && (bw == n);
        e->done += n;
        // min: never past 100% if the SD card changed between the count and the copy
        if (ok && !ShowProgress(min(e->work, e->total), e->total, dest)) e->cancelled = ok = false;
    }
    ok = (fvx_close(&out) == FR_OK) && ok;
    if (!ok) fvx_unlink(dest);
    return ok ? 1 : 0;
}

static void exp_copy_file(ExpCtx* e, const RomFsLv3FileMeta* f, const char* path, void* arg) {
    char dest[EXP_PATH_MAX + 64];
    if (!exp_in_image(e, f)) return;
    u64 off = e->data_off + f->offset_data;
    bool weak = wk_any(e->fx, off, f->size_data);
    if (e->weak_only && !weak) return;
    bool verified = exp_verified(e->fx, off, f->size_data);
    if (!verified && !exp_best_ok(e->fx, off, f->size_data)) {
        if (weak) exp_note(e, "NOT READ YET", path);
        return;
    }
    if (e->update && exp_in_update(path)) { exp_note(e, "IN UPDATE", path); return; }
    exp_dest(e, path, dest, sizeof(dest));
    // a file never read right still goes, from its best read: the cartridge
    // would only fail it again, and a read error crashes the game
    u32 r = exp_copy(e, f, dest, (u8*) arg, !verified, exp_keep(e, path, verified));
    if (r && !verified) exp_note(e, "BEST READ", path); // noted while kept: rewritten once it reads right
    else if (r == 1) exp_note(e, "COPIED", path);
    else if (!r && !e->cancelled) {
        exp_note(e, "WRITE FAILED", path);
        e->failed = true;
    }
}

// The game's partition: its NCCH header, the RomFS hash region checked against
// the header's hash (a wrong key or header shows there), then level 3's tables.
static bool exp_open_romfs(ExpCtx* e, const NcsdHeader* ncsd) {
    FixCtx* fx = e->fx;
    u64 p0 = (u64) ncsd->partitions[0].offset * NCSD_MEDIA_UNIT;
    NcchHeader* ncch = &fx->ncch;
    if (!FixRescue_Read(fx, p0, ncch, sizeof(NcchHeader)) || (ValidateNcchHeader(ncch) != 0) ||
        !ncch->size_romfs || (SetupNcchCrypto(ncch, NCCH_NOCRYPTO) != 0)) return false;
    fx->part = 0;
    fx->ncch_off = p0;
    u32 rel = ncch->offset_romfs * NCCH_MEDIA_UNIT, hsize = ncch->size_romfs_hash * NCCH_MEDIA_UNIT;
    if ((hsize < sizeof(RomFsIvfcHeader)) || (hsize > EXP_HASH_MAX)) return false;
    u8* hdr = (u8*) malloc(hsize);
    bool ok = hdr && FixRescue_Read(fx, p0 + rel, hdr, hsize) &&
        FixCheckBlock(fx, hdr, rel, hsize, UK_ROMFS_HDR, ncch->hash_romfs);
    RomFsIvfcHeader* ivfc = (RomFsIvfcHeader*) (void*) hdr;
    if (ok) {
        DecryptNcch(hdr, rel, hsize, ncch, NULL);
        ok = ValidateRomFsHeader(ivfc, (u32) ((u64) ncch->size_romfs * NCCH_MEDIA_UNIT)) == 0;
    }
    u32 lv3_rel = ok ? rel + (u32) GetRomFsLvOffset(ivfc, 3) : 0;
    u64 lv3_size = ok ? ivfc->size_lvl3 : 0;
    free(hdr);
    RomFsLv3Header lv3;
    if (!ok || !exp_read(fx, &lv3, p0 + lv3_rel, sizeof(lv3), lv3_rel, false) ||
        (ValidateLv3Header(&lv3, (u32) lv3_size) != 0) || (lv3.offset_filedata > EXP_META_MAX)) return false;
    // ValidateLv3Header adds in 32 bits: the tables must also fit in u64
    if (((u64) lv3.offset_dirmeta + lv3.size_dirmeta > lv3.offset_filedata) ||
        ((u64) lv3.offset_filemeta + lv3.size_filemeta > lv3.offset_filedata) ||
        (p0 + lv3_rel + lv3.offset_filedata >= fx->image_size)) return false;
    e->meta_size = lv3.offset_filedata;
    e->meta = (u8*) malloc(e->meta_size);
    if (!e->meta || !exp_read(fx, e->meta, p0 + lv3_rel, e->meta_size, lv3_rel, false)) return false;
    e->data_off = p0 + lv3_rel + lv3.offset_filedata;
    e->data_rel = lv3_rel + lv3.offset_filedata;
    snprintf(e->root, sizeof(e->root), "0:/luma/titles/%016llX/romfs", ncch->programId);
    return true;
}

static bool exp_is_app(const char* name) {
    u32 n = strlen(name);
    return (n > 4) && (name[n - 4] == '.') && ((name[n - 3] | 0x20) == 'a') && ((name[n - 2] | 0x20) == 'p') &&
        ((name[n - 1] | 0x20) == 'p');
}

// An installed update brings its own copy of the files it changes: the
// cartridge's older copy must not shadow it. Its RomFS is mounted to look.
// Returns false if there is an update that cannot be read. *remount: an image
// was mounted over whatever was there before.
static bool exp_mount_update(ExpCtx* e, bool* remount) {
    char dir[64], app[128] = { 0 };
    DIR d;
    FILINFO fno;
    *remount = false;
    snprintf(dir, sizeof(dir), "A:/title/0004000e/%08lx/content", (u32) (e->fx->ncch.programId & 0xFFFFFFFF));
    if (fvx_stat(dir, NULL) != FR_OK) return true; // no update
    if (fvx_opendir(&d, dir) != FR_OK) return false;
    while (!app[0] && (fvx_readdir(&d, &fno) == FR_OK) && fno.fname[0])
        if (exp_is_app(fno.fname)) snprintf(app, sizeof(app), "%s/%s", dir, fno.fname);
    fvx_closedir(&d);
    if (!app[0]) return false;
    *remount = true;
    InitImgFS(app);
    if (!(GetMountState() & GAME_NCCH) || (fvx_stat("G:/romfs", NULL) != FR_OK)) return false;
    return (e->update = true);
}

static void exp_mb(char* out, u32 size, u64 bytes) {
    snprintf(out, size, "%llu", (bytes + (1 << 20) - 1) >> 20);
}

// 0: nothing, 1: the files over weak blocks, 2: every verified file.
static u32 exp_ask(const ExpCtx* e, const ExpPlan* p) {
    char weak[UTF_BUFFER_BYTESIZE(48)], all[UTF_BUFFER_BYTESIZE(48)], mb1[24], mb2[24], mb3[24];
    exp_mb(mb1, sizeof(mb1), p->weak.bytes);
    exp_mb(mb2, sizeof(mb2), p->all.bytes);
    exp_mb(mb3, sizeof(mb3), p->unverified.bytes);
    snprintf(weak, sizeof(weak), STR_FIXER_EXPORT_OPT_WEAK, p->weak.files, mb1);
    snprintf(all, sizeof(all), STR_FIXER_EXPORT_OPT_ALL, p->all.files, mb2);
    const char* opts[3] = { weak, all, STR_FIXER_EXPORT_OPT_NONE };
    return ShowSelectPrompt(3, opts, STR_FIXER_EXPORT_ASK, p->weak.files, p->unverified.files, mb3,
        e->update ? STR_FIXER_EXPORT_UPDATE_NOTE : "");
}

static void exp_run(ExpCtx* e, u32 choice, const ExpPlan* p) {
    char path[FIX_PATH_MAX], mb[24];
    u8* buf = (u8*) malloc(EXP_CHUNK);
    e->list = (char*) malloc(EXP_LIST_MAX);
    e->weak_only = (choice == 1);
    const ExpCount* c = e->weak_only ? &p->weak : &p->all;
    e->total = c->bytes + ((u64) c->files * EXP_FILE_COST); // small files cost their folder scans
    if (e->list) e->list_len = (u32) snprintf(e->list, EXP_LIST_MAX, "# %s (%s)\n", e->root,
        e->weak_only ? "files over weak blocks" : "every verified file");
    ShowProgress(0, e->total, e->root); // starts GodMode9's clock for the time left
    if (buf) exp_walk(e, exp_copy_file, buf);
    else e->failed = true;
    free(buf);
    FixFiles_PathOf(e->fx, path, EXP_LIST);
    if (e->list) FixFiles_Replace(e->fx, path, e->list, e->list_len, NULL, 0);
    free(e->list);
    e->list = NULL;
    exp_mb(mb, sizeof(mb), e->done);
    if (e->failed) ShowPrompt(false, STR_FIXER_EXPORT_FAILED, e->root);
    else if (e->cancelled) ShowPrompt(false, "%s", STR_FIXER_EXPORT_CANCELLED);
    else ShowPrompt(false, STR_FIXER_EXPORT_DONE, mb, e->root);
}

void FixExport_Offer(FixCtx* fx, const NcsdHeader* ncsd) {
    ExpCtx e = { .fx = fx };
    ExpPlan plan = { 0 };
    char prev[256];
    bool remount;
    if (!fx->weak_map || !fx->rescue_map || !fx->rescue_on) return;
    if (!exp_open_romfs(&e, ncsd)) {
        FixFiles_Debug(fx, "export: the game's RomFS is not verified in the rescue image yet\n");
        free(e.meta);
        return;
    }
    const char* mounted = GetMountPath();
    snprintf(prev, sizeof(prev), "%s", (mounted && GetMountState()) ? mounted : "");
    bool readable = exp_mount_update(&e, &remount);
    char list[FIX_PATH_MAX];
    FixFiles_PathOf(fx, list, EXP_LIST);
    e.prev = (char*) malloc(EXP_LIST_MAX + 1);
    if (e.prev) e.prev[FileGetData(list, e.prev, EXP_LIST_MAX, 0)] = 0;
    ShowString("%s\n%s", STR_ANALYZING_DIR, STR_HOLD_B_TO_CANCEL);
    if (readable) exp_walk(&e, exp_plan_file, &plan);
    FixFiles_Debug(fx, "export: %lu weak files (%llu bytes), %lu unverified, %lu in the update, "
        "%lu verified in all\n", plan.weak.files, plan.weak.bytes, plan.unverified.files,
        plan.in_update.files, plan.all.files);
    if (e.cancelled) {
        // B while counting: no copy
    } else if (!readable) ShowPrompt(false, "%s", STR_FIXER_EXPORT_UPDATE_UNREADABLE);
    else if (plan.weak.files) {
        u32 choice = exp_ask(&e, &plan);
        bool copy = (choice == 1) || (choice == 2); // 0: B
        u64 need = (choice == 1) ? plan.weak.bytes : plan.all.bytes;
        if (copy && (GetFreeSpace("0:") < need + EXP_SPARE)) {
            char mb[24];
            exp_mb(mb, sizeof(mb), need + EXP_SPARE);
            ShowPrompt(false, STR_FIXER_EXPORT_NO_SPACE, mb);
        } else if (copy) exp_run(&e, choice, &plan);
    }
    if (remount) InitImgFS(prev[0] ? prev : NULL); // what was mounted before
    free(e.prev);
    free(e.meta);
}
