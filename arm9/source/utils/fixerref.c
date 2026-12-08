// Cartridge Fixer: reference mode. A reference is a CRH1 hash file (format of the
// noctis fork, version 2): 0x0000 CrhHeader, 0x0200 NCSD header, 0x0400 the 8 NCCH
// headers, 0x1400 the 8 decrypted ExeFS headers, 0x2400 per 0x200-byte sector the
// first 8 bytes of its SHA-256 as the image holds it (all zero: not known). It
// says which sectors of a bad block are wrong; a block still counts as right only
// once its own SHA-256 matches.

#include "fixer_int.h"
#include "fixerui.h"
#include "ncsd.h"
#include "cia.h"
#include "ticketdb.h"
#include "gameutil.h"
#include "sha.h"
#include "ui.h"

#define CRH_MAGIC         "CRH1"
#define CRH_VERSION       2
#define CRH_HASH_SIZE     8
#define CRH_NCSD_OFFSET   0x200
#define CRH_NCCH_OFFSET   0x400
#define CRH_EXEFS_OFFSET  0x1400
#define CRH_TABLE_OFFSET  0x2400
#define RF_MAX_HASH       32
#define RF_CHUNK          0x100000u   // bytes read per step while building
#define RF_HEAD_TRIES     4           // reads of a header until two agree
#define RF_PARTS          8
#define RF_CIA_ALIGN      0x40
#define RF_FLAGS3         0x18B       // NCCH header bytes a decrypted dump changes
#define RF_FLAGS7         0x18F

typedef struct {
    char magic[4];
    u32 version;
    u32 hash_size;
    u32 table_offset;
    u64 title_id;
    u64 image_size;
    u32 sector_count;
} PACKED_STRUCT CrhHeader;

// What identifies an image: its NCSD header and each partition's NCCH header.
typedef struct {
    NcsdHeader ncsd;
    u8 ncch[RF_PARTS][0x200];   // zeros: no such partition (or not in the reference)
} RfHeads;

// A CIA as a source: where each content (content i = partition i) lies.
typedef struct {
    u64 offset[RF_PARTS];       // 0: content absent
    u64 size[RF_PARTS];
    bool encrypted[RF_PARTS];
    u8 titlekey[16];
} RfCia;

typedef struct {
    FIL file;
    bool cia;
    RfCia c;
    u64 size;                   // bytes the table covers
} RfSrc;

void FixerRef_PathOf(const char* image_path, char* out, u32 out_size) {
    const char* name = strrchr(image_path, '/');
    name = name ? name + 1 : image_path;
    const char* dot = strrchr(name, '.');
    int len = dot ? (int) (dot - name) : (int) strlen(name);
    snprintf(out, out_size, "%s/%.*s.crh", OUTPUT_PATH, len, name);
}

bool FixerRef_Exists(const char* image_path) {
    char path[FIX_PATH_MAX];
    FixerRef_PathOf(image_path, path, sizeof(path));
    return fvx_qsize(path) > CRH_TABLE_OFFSET;
}

static bool rf_zero(const u8* p, u32 n) {
    while (n--) if (*p++) return false;
    return true;
}

static bool rf_read_at(FIL* f, u64 off, void* buf, u32 size) {
    UINT br = 0;
    return (fvx_lseek(f, off) == FR_OK) && (fvx_read(f, buf, size, &br) == FR_OK) && (br == size);
}

static bool rf_write(FIL* f, const void* data, u32 size) {
    UINT bw = 0;
    return (fvx_write(f, data, size, &bw) == FR_OK) && (bw == size);
}

// Reads until two reads agree (a damaged cartridge can return other data).
static bool rf_read_stable(const char* path, void* buf, u64 off, u32 size) {
    u8* again = (u8*) malloc(size);
    UINT br = 0;
    bool ok = false;
    if (again && (fvx_qread(path, buf, off, size, &br) == FR_OK) && (br == size)) {
        for (u32 i = 1; !ok && (i < RF_HEAD_TRIES); i++) {
            if ((fvx_qread(path, again, off, size, &br) != FR_OK) || (br != size)) break;
            ok = !memcmp(again, buf, size);
            memcpy(buf, again, size);
        }
    }
    free(again);
    return ok;
}

static bool rf_image_heads(const char* path, RfHeads* h) {
    memset(h, 0, sizeof(RfHeads));
    if (!rf_read_stable(path, &h->ncsd, 0, sizeof(NcsdHeader)) || (ValidateNcsdHeader(&h->ncsd) != 0))
        return false;
    for (u32 i = 0; i < RF_PARTS; i++) {
        const NcchPartition* p = h->ncsd.partitions + i;
        if (p->size && !rf_read_stable(path, h->ncch[i], (u64) p->offset * NCSD_MEDIA_UNIT, 0x200))
            return false;
    }
    return true;
}

// Same game and version: same NCSD media ID, size and partition table (unless
// the reference is a CIA), and the same NCCH header in every partition both
// hold, crypto flags aside (a decrypted dump changes only those). *parts gets
// the partitions the reference covers; `why` says what differs.
static bool rf_same(const RfHeads* img, const RfHeads* ref, bool ncsd_too, u8* parts, char* why, u32 why_size) {
    *parts = 0;
    if (ncsd_too && (img->ncsd.mediaId != ref->ncsd.mediaId)) {
        snprintf(why, why_size, "Another game: title %016llX,\ncartridge %016llX.", ref->ncsd.mediaId,
            img->ncsd.mediaId);
        return false;
    }
    if (ncsd_too && ((img->ncsd.size != ref->ncsd.size) ||
        memcmp(img->ncsd.partitions, ref->ncsd.partitions, sizeof(img->ncsd.partitions)))) {
        snprintf(why, why_size, "Other image size or partitions:\nanother version or release.");
        return false;
    }
    for (u32 i = 0; i < RF_PARTS; i++) {
        u8 a[0x200], b[0x200];
        if (rf_zero(img->ncch[i], 0x200) || rf_zero(ref->ncch[i], 0x200)) continue;
        memcpy(a, img->ncch[i], 0x200);
        memcpy(b, ref->ncch[i], 0x200);
        a[RF_FLAGS3] = b[RF_FLAGS3] = a[RF_FLAGS7] = b[RF_FLAGS7] = 0;
        if (memcmp(a, b, 0x200)) {
            snprintf(why, why_size, "Partition %lu: other NCCH header\n(another version, or a bad dump).", i);
            return false;
        }
        // a decrypted image and an encrypted reference: its hashes would need encrypting
        if ((img->ncch[i][RF_FLAGS7] & 0x04) && !(ref->ncch[i][RF_FLAGS7] & 0x04)) {
            if (i) continue;
            snprintf(why, why_size, "The reference is encrypted,\nthe cartridge image is not.");
            return false;
        }
        *parts |= (u8) (1u << i);
    }
    if (!(*parts & 1)) {
        snprintf(why, why_size, "The reference has no game partition.");
        return false;
    }
    return true;
}

// Partitions of an encrypted cartridge with a decrypted reference: the cartridge
// data is decrypted before hashing.
static u8 rf_decrypt_bits(const RfHeads* img, const RfHeads* ref, u8 parts) {
    u8 dec = 0;
    for (u32 i = 0; i < RF_PARTS; i++) // as NCCH_ENCRYPTED(): flag 0x04 clear
        if ((parts & (1u << i)) && !(img->ncch[i][RF_FLAGS7] & 0x04) && (ref->ncch[i][RF_FLAGS7] & 0x04))
            dec |= (u8) (1u << i);
    return dec;
}

// CIA source: content i of the CIA is partition i of the cartridge.
static bool rf_cia_read(FIL* f, const RfCia* c, u32 i, u64 pos, u8* buf, u32 size) {
    u8 iv[16] = { 0 };
    if (c->encrypted[i] && pos) { // CBC: the IV of a block is the ciphertext block before it
        if (!rf_read_at(f, c->offset[i] + pos - 16, iv, 16)) return false;
    } else iv[1] = (u8) i; // first block: the content index, big endian
    if (!rf_read_at(f, c->offset[i] + pos, buf, size)) return false;
    if (c->encrypted[i]) DecryptCiaContentSequential(buf, size, iv, c->titlekey);
    return true;
}

static bool rf_cia_open(FIL* f, RfCia* c, RfHeads* h) {
    CiaHeader* hdr = (CiaHeader*) malloc(sizeof(CiaHeader));
    void* tik = NULL;
    TitleMetaData* tmd = NULL;
    bool ok = false;
    memset(c, 0, sizeof(RfCia));
    memset(h, 0, sizeof(RfHeads));
    if (!hdr || !rf_read_at(f, 0, hdr, sizeof(CiaHeader)) ||
        (hdr->size_header != sizeof(CiaHeader)) || (hdr->size_tmd < sizeof(TitleMetaData)) ||
        (hdr->size_tmd > TMD_SIZE_MAX) || (hdr->size_ticket > 0x1000) ||
        (hdr->size_ticket && (hdr->size_ticket < TICKET_MINIMUM_SIZE))) goto done; // GetTitleKey reads that much
    u64 o_tik = align(align(hdr->size_header, RF_CIA_ALIGN) + hdr->size_cert, RF_CIA_ALIGN);
    u64 o_tmd = align(o_tik + hdr->size_ticket, RF_CIA_ALIGN);
    u64 next = align(o_tmd + hdr->size_tmd, RF_CIA_ALIGN);
    tik = malloc(hdr->size_ticket + 1);
    tmd = (TitleMetaData*) malloc(hdr->size_tmd);
    if (!tik || !tmd || !rf_read_at(f, o_tik, tik, hdr->size_ticket) || !rf_read_at(f, o_tmd, tmd, hdr->size_tmd))
        goto done;
    u32 count = getbe16(tmd->content_count);
    if (sizeof(TitleMetaData) + (u64) count * sizeof(TmdContentChunk) > hdr->size_tmd) goto done;
    const TmdContentChunk* chunk = (const TmdContentChunk*) (tmd + 1);
    bool any_enc = false;
    for (u32 k = 0; k < count; k++, chunk++) {
        u32 idx = getbe16(chunk->index);
        if (!(hdr->content_index[idx / 8] & (0x80 >> (idx % 8)))) continue; // not in the file
        u64 size = getbe64(chunk->size);
        if (idx < RF_PARTS) {
            c->offset[idx] = next;
            c->size[idx] = size;
            c->encrypted[idx] = getbe16(chunk->type) & 0x1;
            any_enc |= c->encrypted[idx];
        }
        next += size; // contents follow one another (as GodMode9 reads them)
    }
    // the title key: from the CIA's ticket, else from GodMode9's ticket database
    if (any_enc && (!hdr->size_ticket || (GetTitleKey(c->titlekey, (Ticket*) tik) != 0)) &&
        (FindTitleKeyForId(c->titlekey, tmd->title_id) != 0)) goto done;
    ok = c->offset[0] != 0;
    for (u32 i = 0; ok && (i < RF_PARTS); i++)
        if (c->offset[i] && !rf_cia_read(f, c, i, 0, h->ncch[i], 0x200)) ok = false;
done:
    if (!ok) memset(c, 0, sizeof(RfCia)); // the caller tells a missing title key by offset[0]
    free(hdr);
    free(tik);
    free(tmd);
    return ok;
}

static void rf_hash_sectors(const u8* data, u32 n, u8* out) {
    u8 h[32];
    for (u32 i = 0; i < n; i++) {
        sha_init(SHA256_MODE);
        sha_update(data + (i * FIX_SECTOR), FIX_SECTOR);
        sha_get(h);
        memcpy(out + (i * CRH_HASH_SIZE), h, CRH_HASH_SIZE);
    }
}

// Hashes of the sectors [s, s+n) of the image, zeros where the source has none.
static bool rf_fill(RfSrc* src, const RfHeads* img, u8 parts, u64 s, u32 n, u8* buf, u8* tbl) {
    memset(tbl, 0, n * CRH_HASH_SIZE);
    if (!src->cia) {
        u32 size = (u32) min((u64) n * FIX_SECTOR, src->size - (s * FIX_SECTOR));
        if (!rf_read_at(&src->file, s * FIX_SECTOR, buf, size)) return false;
        rf_hash_sectors(buf, size / FIX_SECTOR, tbl);
        return true;
    }
    for (u32 i = 0; i < RF_PARTS; i++) {
        if (!(parts & (1u << i))) continue;
        u64 p0 = img->ncsd.partitions[i].offset, p1 = p0 + img->ncsd.partitions[i].size;
        u64 a = max(s, p0), b = min(s + n, p1);
        if (a >= b) continue;
        if (!rf_cia_read(&src->file, &src->c, i, (a - p0) * FIX_SECTOR, buf, (u32) (b - a) * FIX_SECTOR))
            return false;
        rf_hash_sectors(buf, (u32) (b - a), tbl + ((a - s) * CRH_HASH_SIZE));
    }
    return true;
}

// The plain ExeFS header of each decrypted (NoCrypto) partition of the source, as
// make_crh.py stores it: the noctis fork needs it to decrypt the cartridge's .code.
static bool rf_exefs_heads(RfSrc* src, const RfHeads* img, const RfHeads* ref, u8 parts, u8* out) {
    for (u32 i = 0; i < RF_PARTS; i++) {
        const u8* ncch = ref->ncch[i];
        if (!(parts & (1u << i)) || !(ncch[RF_FLAGS7] & NCCH_NOCRYPTO) || !getle32(ncch + 0x1A4)) continue;
        u64 pos = (u64) getle32(ncch + 0x1A0) * NCSD_MEDIA_UNIT;
        u8* dst = out + (i * 0x200);
        if (src->cia ? !rf_cia_read(&src->file, &src->c, i, pos, dst, 0x200) :
            !rf_read_at(&src->file, ((u64) img->ncsd.partitions[i].offset * NCSD_MEDIA_UNIT) + pos, dst, 0x200))
            return false;
    }
    return true;
}

// A new reference is written next to its place first (dst.tmp), then renamed:
// B or a power cut keeps the old one.
static bool rf_create(FIL* out, char* tmp, const char* dst) {
    snprintf(tmp, FIX_PATH_MAX, "%s.tmp", dst);
    return (fvx_rmkdir(OUTPUT_PATH) == FR_OK) && (fvx_open(out, tmp, FA_WRITE | FA_CREATE_ALWAYS) == FR_OK);
}

static bool rf_finish(const char* tmp, const char* dst, bool ok) {
    if (ok) {
        fvx_unlink(dst);
        ok = (fvx_rename(tmp, dst) == FR_OK);
    }
    if (!ok) fvx_unlink(tmp);
    return ok;
}

static bool rf_build(const char* dst, RfSrc* src, const RfHeads* img, const RfHeads* ref, u8 parts) {
    char tmp[FIX_PATH_MAX];
    u8* head = (u8*) calloc(1, CRH_TABLE_OFFSET);
    u8* buf = (u8*) malloc(RF_CHUNK);
    u8* tbl = (u8*) malloc((RF_CHUNK / FIX_SECTOR) * CRH_HASH_SIZE);
    FIL out;
    bool ok = false, opened = head && buf && tbl && rf_create(&out, tmp, dst);
    if (opened) {
        u64 n = src->size / FIX_SECTOR;
        CrhHeader* h = (CrhHeader*) (void*) head;
        memcpy(h->magic, CRH_MAGIC, 4);
        h->version = CRH_VERSION;
        h->hash_size = CRH_HASH_SIZE;
        h->table_offset = CRH_TABLE_OFFSET;
        h->title_id = img->ncsd.mediaId;
        h->image_size = src->size;
        h->sector_count = (u32) n;
        memcpy(head + CRH_NCSD_OFFSET, &img->ncsd, sizeof(NcsdHeader));
        for (u32 i = 0; i < RF_PARTS; i++)
            if (parts & (1u << i)) memcpy(head + CRH_NCCH_OFFSET + (i * 0x200), ref->ncch[i], 0x200);
        ok = rf_exefs_heads(src, img, ref, parts, head + CRH_EXEFS_OFFSET) && rf_write(&out, head, CRH_TABLE_OFFSET);
        const u32 per = RF_CHUNK / FIX_SECTOR;
        for (u64 s = 0; ok && (s < n); s += per) {
            u32 k = (u32) min((u64) per, n - s);
            ok = ShowProgress(s, n, "Making the reference") && // B: cancelled
                rf_fill(src, img, parts, s, k, buf, tbl) && rf_write(&out, tbl, k * CRH_HASH_SIZE);
        }
        if (fvx_close(&out) != FR_OK) ok = false; // a failed last flush must not replace the old reference
    }
    free(head);
    free(buf);
    free(tbl);
    return opened && rf_finish(tmp, dst, ok);
}

// Copies a .crh made elsewhere to its place in gm9/out.
static bool rf_copy(const char* dst, FIL* src) {
    char tmp[FIX_PATH_MAX];
    FIL out;
    UINT br = 0;
    u8* buf = (u8*) malloc(RF_CHUNK);
    if (!buf || (fvx_lseek(src, 0) != FR_OK) || !rf_create(&out, tmp, dst)) {
        free(buf);
        return false;
    }
    bool ok = true;
    u64 size = fvx_size(src);
    ShowProgress(0, size, "Copying the reference"); // restarts its clock: the time left was wrong
    for (u64 done = 0; ok && (done < size); done += br)
        ok = (fvx_read(src, buf, RF_CHUNK, &br) == FR_OK) && br && rf_write(&out, buf, br) &&
            ShowProgress(done + br, size, "Copying the reference");
    if (fvx_close(&out) != FR_OK) ok = false;
    free(buf);
    return rf_finish(tmp, dst, ok);
}

// Header and identifying copies of a .crh; false if it is not one.
static bool rf_crh_heads(FIL* f, CrhHeader* h, RfHeads* ref) {
    memset(ref, 0, sizeof(RfHeads));
    if (!rf_read_at(f, 0, h, sizeof(CrhHeader)) ||
        memcmp(h->magic, CRH_MAGIC, 4) || (h->version != CRH_VERSION) || !h->hash_size ||
        (h->hash_size > RF_MAX_HASH) || (h->table_offset < CRH_TABLE_OFFSET) ||
        ((u64) h->table_offset + ((u64) h->sector_count * h->hash_size) > fvx_size(f)))
        return false;
    return rf_read_at(f, CRH_NCSD_OFFSET, &ref->ncsd, sizeof(NcsdHeader)) &&
        rf_read_at(f, CRH_NCCH_OFFSET, ref->ncch, sizeof(ref->ncch));
}

typedef enum { SRC_NONE = 0, SRC_IMAGE, SRC_CIA, SRC_CRH } RfKind;

static RfKind rf_kind(FIL* f) {
    u8 head[0x200];
    if (!rf_read_at(f, 0, head, sizeof(head))) return SRC_NONE;
    if (!memcmp(head, CRH_MAGIC, 4)) return SRC_CRH;
    if (!memcmp(head + 0x100, "NCSD", 4)) return SRC_IMAGE;
    if (getle32(head) == sizeof(CiaHeader)) return SRC_CIA;
    return SRC_NONE;
}

// Checks src against the image at image_path and makes gm9/out/<name>.crh from
// it. Shows its own messages; true once the file is written.
static bool rf_make(const char* image_path, const char* src_path, const RfHeads* img, RfHeads* ref,
                    RfSrc* src) {
    char dst[FIX_PATH_MAX], why[128] = "Its headers cannot be read.", name[UTF_BUFFER_BYTESIZE(32)];
    CrhHeader crh;
    u8 parts = 0;
    FixerRef_PathOf(image_path, dst, sizeof(dst));
    TruncateString(name, src_path, 32, 8);
    bool from_cart = !strcmp(src_path, image_path);
    RfKind kind = rf_kind(&src->file);
    bool same = false;
    if ((kind == SRC_CRH) || (kind == SRC_IMAGE))
        same = ((kind == SRC_CRH) ? rf_crh_heads(&src->file, &crh, ref) : rf_image_heads(src_path, ref)) &&
            rf_same(img, ref, true, &parts, why, sizeof(why));
    else if (kind == SRC_CIA) {
        src->cia = true;
        same = rf_cia_open(&src->file, &src->c, ref) && rf_same(img, ref, false, &parts, why, sizeof(why));
        for (u32 i = 0; same && (i < RF_PARTS); i++) // each content as big as its partition
            if ((parts & (1u << i)) && (src->c.size[i] != (u64) img->ncsd.partitions[i].size * NCSD_MEDIA_UNIT)) {
                snprintf(why, sizeof(why), "Content %lu: other size\n(another version?).", i);
                same = false;
            }
        if (!src->c.offset[0]) snprintf(why, sizeof(why), "Not a CIA this fixer can read\n(no title key?).");
    } else snprintf(why, sizeof(why), "Not a .3ds, .cci, .cia or .crh file.");
    if (!same) {
        ShowPrompt(false, "%s\nCannot be used as a reference:\n%s\n \nIt must be the same game,\nsame version.",
            name, why);
        return false;
    }
    if (!strcmp(src_path, dst)) return true; // already in place
    if (kind == SRC_CRH) return rf_copy(dst, &src->file);
    src->size = src->cia ? (u64) img->ncsd.size * NCSD_MEDIA_UNIT : fvx_size(&src->file);
    if (!ShowPrompt(true, "%s\nMake the reference from it?\nReads %llu MB, a few minutes per GB.%s%s\n \nB stops it.",
        name, src->size >> 20, fvx_qsize(dst) ? "\nIt replaces the reference made before." : "", from_cart ?
        "\n \nOnly from a HEALTHY cartridge\nof the same game (Verify first):\na damaged one gives wrong hashes." : ""))
        return false;
    if (!rf_build(dst, src, img, ref, parts)) {
        ShowPrompt(false, "%s\nThe reference was not made\n(stopped, or SD card full?).", name);
        return false;
    }
    return true;
}

bool FixerRef_Make(const char* image_path, const char* src_path) {
    RfHeads* img = (RfHeads*) malloc(sizeof(RfHeads));
    RfHeads* ref = (RfHeads*) malloc(sizeof(RfHeads));
    RfSrc* src = (RfSrc*) calloc(1, sizeof(RfSrc));
    bool ok = false;
    if (!img || !ref || !src) {
        ShowPrompt(false, "Out of memory.");
    } else if (!rf_image_heads(image_path, img)) {
        ShowPrompt(false, "The cartridge headers do not read\nthe same twice: cannot check a reference.");
    } else if (fvx_open(&src->file, src_path, FA_READ | FA_OPEN_EXISTING) != FR_OK) {
        ShowPrompt(false, "Cannot open the file.");
    } else {
        ok = rf_make(image_path, src_path, img, ref, src);
        fvx_close(&src->file);
    }
    free(img);
    free(ref);
    free(src);
    return ok;
}

bool FixRef_Open(FixCtx* fx) {
    char path[FIX_PATH_MAX], why[128];
    CrhHeader h = { 0 };
    RfHeads* img = (RfHeads*) malloc(sizeof(RfHeads));
    RfHeads* ref = (RfHeads*) malloc(sizeof(RfHeads));
    u8 parts = 0;
    bool ok = false, opened = false;
    FixerRef_PathOf(fx->path, path, sizeof(path));
    if (!img || !ref) snprintf(why, sizeof(why), "Out of memory.");
    else if (!(opened = (fvx_open(&fx->ref_file, path, FA_READ | FA_OPEN_EXISTING) == FR_OK)))
        snprintf(why, sizeof(why), "There is no reference file.\nMake one on the Reference page,\nor turn reference mode off.");
    else if (!rf_crh_heads(&fx->ref_file, &h, ref)) snprintf(why, sizeof(why), "Not a valid reference file.");
    else if (!rf_image_heads(fx->path, img))
        snprintf(why, sizeof(why), "The cartridge headers do not read\nthe same twice.");
    else ok = rf_same(img, ref, true, &parts, why, sizeof(why));
    if (ok) {
        fx->ref_decrypt = rf_decrypt_bits(img, ref, parts);
        fx->ref_parts = parts;
        fx->ref_hash_size = h.hash_size;
        fx->ref_table_off = h.table_offset;
        fx->ref_sectors = h.sector_count;
        fx->ref_on = true;
    } else {
        char name[UTF_BUFFER_BYTESIZE(40)];
        TruncateString(name, path, 40, 8);
        ShowPrompt(false, "Reference mode: %s\n%s\n \nNothing was done.", name, why);
        if (opened) fvx_close(&fx->ref_file);
    }
    free(img);
    free(ref);
    return ok;
}

void FixRef_Close(FixCtx* fx) {
    if (fx->ref_on) fvx_close(&fx->ref_file);
    fx->ref_on = false;
}

bool FixRef_Hashes(FixCtx* fx, u64 off, u32 nsec, u8* out) {
    u64 s0 = off / FIX_SECTOR;
    u32 hs = fx->ref_hash_size;
    if (!fx->ref_on || !(fx->ref_parts & (1u << fx->part)) || (s0 + nsec > fx->ref_sectors) ||
        !rf_read_at(&fx->ref_file, fx->ref_table_off + (s0 * hs), out, nsec * hs))
        return false;
    for (u32 i = 0; i < nsec; i++)
        if (rf_zero(out + (i * hs), hs)) return false; // a sector the reference does not know
    return true;
}

bool FixRef_SectorRight(FixCtx* fx, const u8* raw, u32 rel, UnitKind kind, const u8* want) {
    static u8 sector[FIX_SECTOR] __attribute__((aligned(32)));
    u8 h[32];
    memcpy(sector, raw, FIX_SECTOR);
    if (fx->ref_decrypt & (1u << fx->part)) FixDecrypt(fx, sector, rel, FIX_SECTOR, kind);
    sha_init(SHA256_MODE);
    sha_update(sector, FIX_SECTOR);
    sha_get(h);
    return !memcmp(h, want, fx->ref_hash_size);
}
