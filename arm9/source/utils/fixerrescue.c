// Cartridge Fixer: the rescue image (every block whose SHA-256 matched, so a
// correct copy builds up even if the chip never reads right twice in a row;
// rescue.map: one bit per sector written with trusted data) and RomFS file names.

#include "fixer_int.h"
#include "fixerui.h"

#define RES_IMAGE           "rescue.3ds"
#define RES_MAP             "rescue.map"
#define RES_INFO            "rescue.txt"
#define RES_GAP_CHUNK       0x100000u
#define RES_MAX_LISTED      1000         // missing ranges listed in rescue.txt
#define RES_INFO_SIZE       (RES_MAX_LISTED * 28 + 512)
#define NAMES_MAX           (8u << 20)   // RomFS metadata loaded for file names
#define NAMES_TRIES         3
#define NAMES_MAX_DEPTH     16

static inline bool rs_bit(const FixCtx* fx, u64 sector) {
    return fx->rescue_map[sector >> 3] & (1u << (sector & 7));
}

static inline void rs_set(FixCtx* fx, u64 sector) {
    fx->rescue_map[sector >> 3] |= (u8) (1u << (sector & 7));
}

static u64 rs_sectors(const FixCtx* fx) {
    return (fx->image_size + FIX_SECTOR - 1) / FIX_SECTOR;
}

// rescue.map starts with this, so a map is never applied to another image
// (two .3ds files on the SD card can share a folder name)
typedef struct {
    char magic[8];
    u64 media_id;
    u64 image_size;
} RsMapHeader;
#define RES_MAP_MAGIC "FXRMAP1"

static void rs_header(const FixCtx* fx, RsMapHeader* h) {
    memset(h, 0, sizeof(RsMapHeader));
    memcpy(h->magic, RES_MAP_MAGIC, sizeof(RES_MAP_MAGIC));
    h->media_id = fx->media_id;
    h->image_size = fx->image_size;
}

bool FixRescue_Open(FixCtx* fx) {
    char path[FIX_PATH_MAX];
    RsMapHeader want, have;
    fx->rescue_map_bytes = (u32) ((rs_sectors(fx) + 7) / 8);
    fx->rescue_map = (u8*) calloc(1, fx->rescue_map_bytes);
    if (!fx->rescue_map) return false;
    // keep earlier progress only if it belongs to this very image
    FixFiles_PathOf(fx, path, RES_IMAGE);
    bool image_ok = (fvx_qsize(path) == fx->image_size);
    FixFiles_PathOf(fx, path, RES_MAP);
    rs_header(fx, &want);
    if (image_ok && (fvx_qsize(path) == sizeof(RsMapHeader) + fx->rescue_map_bytes) &&
        (fvx_qread(path, &have, 0, sizeof(have), NULL) == FR_OK) && !memcmp(&want, &have, sizeof(want)) &&
        (fvx_qread(path, fx->rescue_map, sizeof(have), fx->rescue_map_bytes, NULL) != FR_OK))
        memset(fx->rescue_map, 0, fx->rescue_map_bytes);
    return true;
}

static bool rs_file(FixCtx* fx) {
    char path[FIX_PATH_MAX];
    if (fx->rescue_open) return true;
    FixFiles_PathOf(fx, path, RES_IMAGE);
    if (fvx_open(&fx->rescue, path, FA_READ | FA_WRITE | FA_OPEN_ALWAYS) != FR_OK) return false;
    fx->rescue_open = true;
    // full size from the start: a shorter file (stopped run) would get its map
    // thrown away on the next open; seeking past the end grows it (FatFs)
    if ((fvx_size(&fx->rescue) < fx->image_size) && ((fvx_lseek(&fx->rescue, fx->image_size) != FR_OK) ||
        (fvx_size(&fx->rescue) != fx->image_size))) {
        fvx_close(&fx->rescue);
        fx->rescue_open = false;
        return false;
    }
    return true;
}

static bool rs_put(FixCtx* fx, u64 off, const void* data, u32 size) {
    UINT bw = 0;
    if (!rs_file(fx) || (fvx_lseek(&fx->rescue, off) != FR_OK) ||
        (fvx_write(&fx->rescue, data, size, &bw) != FR_OK) || (bw != size)) {
        // most likely a full SD card: stop the rescue image, not the repair
        FixFiles_Debug(fx, "rescue image write failed at %llX, rescue image stopped\n", off);
        fx->rescue_on = false;
        return false;
    }
    return true;
}

// Trusted data overwrites anything; untrusted data only fills sectors that have
// no trusted data yet.
void FixRescue_Write(FixCtx* fx, u64 off, const void* data, u32 size, bool trusted) {
    if (!fx->rescue_on || !size || (off + size > fx->image_size)) return;
    u64 s0 = off / FIX_SECTOR, s1 = (off + size + FIX_SECTOR - 1) / FIX_SECTOR;
    const u8* p = (const u8*) data;
    if (trusted) {
        if (!rs_put(fx, off, p, size)) return;
        for (u64 s = s0; s < s1; s++) rs_set(fx, s);
        fx->rescue_saved = false;
        return;
    }
    for (u64 s = s0; s < s1; ) {
        if (rs_bit(fx, s)) { s++; continue; }
        u64 e = s;
        while ((e < s1) && !rs_bit(fx, e)) e++;
        u64 a = max(s * FIX_SECTOR, off), b = min(e * FIX_SECTOR, off + size);
        if (!rs_put(fx, a, p + (a - off), (u32) (b - a))) return;
        s = e;
    }
}

bool FixRescue_Has(FixCtx* fx, u64 off, u32 size) {
    if (!fx->rescue_map || (off > fx->image_size) || (size > fx->image_size - off)) return false;
    for (u64 s = off / FIX_SECTOR; s < (off + size + FIX_SECTOR - 1) / FIX_SECTOR; s++)
        if (!rs_bit(fx, s)) return false;
    return true;
}

bool FixRescue_Read(FixCtx* fx, u64 off, void* buf, u32 size) {
    UINT br = 0;
    return fx->rescue_on && FixRescue_Has(fx, off, size) && rs_file(fx) &&
        (fvx_lseek(&fx->rescue, off) == FR_OK) && (fvx_read(&fx->rescue, buf, size, &br) == FR_OK) && (br == size);
}

bool FixRescue_ReadAny(FixCtx* fx, u64 off, void* buf, u32 size) {
    UINT br = 0;
    return fx->rescue_on && (off <= fx->image_size) && (size <= fx->image_size - off) && rs_file(fx) &&
        (fvx_lseek(&fx->rescue, off) == FR_OK) && (fvx_read(&fx->rescue, buf, size, &br) == FR_OK) && (br == size);
}

u32 FixRescue_Fill(FixCtx* fx, u64 off, u8* buf, u32 nsec) {
    u64 s0 = off / FIX_SECTOR;
    u32 n = 0;
    if (!fx->rescue_on || !fx->rescue_map || (off % FIX_SECTOR) || (s0 + nsec > rs_sectors(fx))) return 0;
    for (u32 i = 0; i < nsec; ) {
        if (!rs_bit(fx, s0 + i)) { i++; continue; }
        u32 e = i;
        while ((e < nsec) && rs_bit(fx, s0 + e)) e++;
        if (!FixRescue_Read(fx, (s0 + i) * FIX_SECTOR, buf + (i * FIX_SECTOR), (e - i) * FIX_SECTOR)) return n;
        n += e - i;
        i = e;
    }
    return n;
}

// First sector >= s whose bit is `set`, a byte at a time over runs (a 4 GB
// image has 8 million sectors, and this runs at every checkpoint).
static u64 rs_next(const FixCtx* fx, u64 s, u64 n, bool set) {
    const u8 skip = set ? 0x00 : 0xFF;
    while (s < n) {
        if (!(s & 7) && (fx->rescue_map[s >> 3] == skip)) { s += 8; continue; }
        if (rs_bit(fx, s) == set) return s;
        s++;
    }
    return n;
}

static bool rs_gap(FixCtx* fx, const FixOffList* bad, u64 s) {
    return !rs_bit(fx, s) && !FixOff_Has(bad, s * FIX_SECTOR);
}

// After a complete full or scan pass every hashed block is either in the image
// (trusted) or listed as bad: whatever else is missing has no hash at all
// (headers, padding) and is copied as it reads. Returns false if B stopped it.
bool FixRescue_CopyGaps(FixCtx* fx) {
    FixOffList bad = { 0 };
    if (!fx->rescue_on || (fx->mode == FIXMODE_RETRY)) return true;
    FixFiles_LoadBadNew(fx, &bad);
    u8* buf = (u8*) malloc(RES_GAP_CHUNK);
    u64 n = rs_sectors(fx), copied = 0, done = 0, total = 0;
    for (u64 s = rs_next(fx, 0, n, false); s < n; s = rs_next(fx, s + 1, n, false))
        if (rs_gap(fx, &bad, s)) total += FIX_SECTOR; // for the progress bar
    FixerUI_SetUnit("unchecked areas", 0, 0);
    FixerUI_SetStep(STR_FIXER_COPY_GAPS, 0, total);
    for (u64 s = 0; buf && (s < n) && !FixShouldStop(fx); ) {
        if (!rs_gap(fx, &bad, s)) { s = rs_next(fx, s + 1, n, false); continue; }
        u64 e = s;
        while ((e < n) && ((e - s) * FIX_SECTOR < RES_GAP_CHUNK) && rs_gap(fx, &bad, e)) e++;
        u64 off = s * FIX_SECTOR;
        u32 len = (u32) min((e - s) * FIX_SECTOR, fx->image_size - off);
        if (FixReadPlain(fx, buf, off, len) == 0) {
            FixRescue_Write(fx, off, buf, len, true);
            copied += len;
        }
        done += len;
        FixerUI_SetStep(STR_FIXER_COPY_GAPS, min(done, total), total);
        FixerUI_Tick();
        s = e;
    }
    FixerUI_SetStep(NULL, 0, 0);
    FixFiles_Debug(fx, "rescue: %llu bytes of unhashed areas copied\n", copied);
    free(buf);
    FixOff_Free(&bad);
    return !FixShouldStop(fx);
}

static void rs_info(FixCtx* fx) {
    char path[FIX_PATH_MAX];
    const int size = RES_INFO_SIZE;
    char* text = (char*) malloc(size);
    if (!text) return; // the old rescue.txt stays: it lists more, never less
    u64 n = rs_sectors(fx), have = 0;
    for (u32 i = 0; i < fx->rescue_map_bytes; i++) have += (u64) __builtin_popcount(fx->rescue_map[i]);
    int len = snprintf(text, size, "Rescue image: %s\n%llu of %llu sectors hold verified data (%llu.%02llu%%).\n%s",
        RES_IMAGE, have, n, (have * 100) / n, ((have * 10000) / n) % 100, (have == n) ?
        "The image is complete: it can be turned into a CIA with GodMode9 and installed.\n" :
        "Missing ranges (run more passes):\n");
    u32 listed = 0;
    for (u64 s = rs_next(fx, 0, n, false); s < n; s = rs_next(fx, s, n, false)) {
        u64 e = rs_next(fx, s, n, true);
        if ((listed++ < RES_MAX_LISTED) && (len < size - 64))
            len += snprintf(text + len, size - len, "  %010llX - %010llX\n", s * FIX_SECTOR, e * FIX_SECTOR);
        s = e;
    }
    if (listed && (len < size - 48))
        len += snprintf(text + len, size - len, "  (%lu ranges in all%s)\n", listed,
            (listed > RES_MAX_LISTED) ? ", the first ones listed" : "");
    FixFiles_PathOf(fx, path, RES_INFO);
    FixFiles_Replace(fx, path, text, (u32) min(len, size - 1), NULL, 0);
    free(text);
}

void FixRescue_Close(FixCtx* fx) {
    char path[FIX_PATH_MAX];
    RsMapHeader h;
    if (!fx->rescue_map) return;
    if (fx->rescue_open) {
        fvx_close(&fx->rescue); // flushes the image before its map says it holds data
        fx->rescue_open = false;
    }
    if (fx->rescue_saved) return; // nothing new since the last save
    rs_header(fx, &h);
    FixFiles_PathOf(fx, path, RES_MAP);
    fx->rescue_saved = FixFiles_Replace(fx, path, &h, sizeof(h), fx->rescue_map, fx->rescue_map_bytes);
    rs_info(fx);
}

void FixRescue_Free(FixCtx* fx) {
    FixRescue_Close(fx);
    free(fx->rescue_map);
    fx->rescue_map = NULL;
    fx->rescue_on = false;
}

void FixNames_Free(FixCtx* fx) {
    free(fx->names);
    fx->names = NULL;
    fx->names_size = 0;
}

// Loads the level-3 header and metadata (directory and file tables), each block
// checked against level 2. Any doubt: no names, rather than wrong ones.
void FixNames_Load(FixCtx* fx, u64 lv3_off, u32 lv3_rel, u64 lv3_size, const u8* lvl2, u32 lv3_block_log) {
    u32 bs = 1u << lv3_block_log;
    RomFsLv3Header hdr;
    FixNames_Free(fx);
    if ((lv3_size < sizeof(hdr)) || (FixReadPlain(fx, &hdr, lv3_off, sizeof(hdr)) != 0)) return;
    DecryptNcch(&hdr, lv3_rel, sizeof(hdr), &fx->ncch, NULL);
    if ((ValidateLv3Header(&hdr, (u32) lv3_size) != 0) || (hdr.offset_filedata > NAMES_MAX)) return;
    u32 size = align(hdr.offset_filedata, bs);
    u8* buf = (u8*) malloc(size);
    if (!buf) return;
    for (u32 j = 0; j < size / bs; j++) {
        u8* p = buf + ((u64) j * bs);
        bool ok = false;
        for (u32 t = 0; (t < NAMES_TRIES) && !ok && !FixShouldStop(fx); t++)
            ok = (FixReadPlain(fx, p, lv3_off + ((u64) j * bs), bs) == 0) &&
                FixCheckBlock(fx, p, lv3_rel + (j * bs), bs, UK_L3, lvl2 + ((u64) j * 32));
        if (!ok) {
            FixFiles_Debug(fx, "p%lu: RomFS metadata block %lu bad, no file names in the report\n", fx->part, j);
            free(buf);
            return;
        }
        DecryptNcch(p, lv3_rel + (j * bs), bs, &fx->ncch, NULL);
    }
    fx->names = buf;
    fx->names_size = hdr.offset_filedata;
    fx->names_lv3_off = lv3_off;
}

static void nm_ascii(char* out, u32 out_size, const u16* wname, u32 name_len) {
    u32 n = min(name_len / 2, out_size - 1);
    for (u32 i = 0; i < n; i++) out[i] = ((wname[i] >= 0x20) && (wname[i] < 0x7F)) ? (char) wname[i] : '?';
    out[n] = 0;
}

// Full path of a file entry, walking the parent directories up to the root.
static void nm_path(const FixCtx* fx, const RomFsLv3Header* h, const RomFsLv3FileMeta* f, char* out, u32 out_size) {
    u32 parents[NAMES_MAX_DEPTH], depth = 0;
    const u8* dm = fx->names + h->offset_dirmeta;
    // bounds in u64: a hostile name length must not wrap around
    for (u32 off = f->offset_parent; off && ((u64) off + 0x18 <= h->size_dirmeta) && (depth < NAMES_MAX_DEPTH); ) {
        parents[depth++] = off;
        off = ((const RomFsLv3DirMeta*) (const void*) (dm + off))->offset_parent;
    }
    u32 len = 0;
    out[0] = 0;
    while (depth-- && (len + 2 < out_size)) {
        const RomFsLv3DirMeta* d = (const RomFsLv3DirMeta*) (const void*) (dm + parents[depth]);
        if ((u64) parents[depth] + 0x18 + d->name_len > h->size_dirmeta) break;
        out[len++] = '/';
        nm_ascii(out + len, out_size - len, d->wname, d->name_len);
        len += strlen(out + len);
    }
    if (len + 2 < out_size) {
        out[len++] = '/';
        nm_ascii(out + len, out_size - len, f->wname, f->name_len);
    }
}

void FixNames_Describe(FixCtx* fx, u64 off, u32 size, char* out, u32 out_size) {
    const RomFsLv3Header* h = (const RomFsLv3Header*) (const void*) fx->names;
    out[0] = 0;
    if (!fx->names || (off < fx->names_lv3_off)) return;
    if (((u64) h->offset_filemeta + h->size_filemeta > fx->names_size) ||
        ((u64) h->offset_dirmeta + h->size_dirmeta > fx->names_size)) return;
    u64 start = off - fx->names_lv3_off, end = start + size;
    const u8* fm = fx->names + h->offset_filemeta;
    u32 len = 0, more = 0;
    for (u32 pos = 0; pos + 0x20 <= h->size_filemeta; ) {
        const RomFsLv3FileMeta* f = (const RomFsLv3FileMeta*) (const void*) (fm + pos);
        u64 fs = (u64) h->offset_filedata + f->offset_data, fe = fs + f->size_data;
        if ((u64) pos + 0x20 + f->name_len > h->size_filemeta) break;
        if (f->size_data && (fs < end) && (start < fe)) {
            char path[96];
            nm_path(fx, h, f, path, sizeof(path));
            if (len + strlen(path) + 4 < out_size)
                len += snprintf(out + len, out_size - len, "%s%s", len ? ", " : "", path);
            else more++;
        }
        pos += 0x20 + align(f->name_len, 4);
    }
    if (more && (len + 12 < out_size)) snprintf(out + len, out_size - len, " +%lu more", more);
}
