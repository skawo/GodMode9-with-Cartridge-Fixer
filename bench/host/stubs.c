// PC bench: the fake console under the real fixer code. SD card = a host
// folder, cartridge = a host image file read like GodMode9's cart driver does
// (0xBF commands of up to 0x800 sectors, a 0xC5 refresh before a read when
// force_refresh is set or every refresh_call_every reads), a virtual clock that
// advances with every cartridge command, scripted buttons, checked drawing.

#include "bench.h"
#include "vff.h"
#include "ui.h"
#include "hid.h"
#include "timer.h"
#include "rtc.h"
#include "power.h"
#include "ncch.h"
#include "ncsd.h"
#include "command_ctr.h"
#include "protocol_ctr.h"
#include "exefs.h"
#include "fsutil.h"
#include "cia.h"
#include "ticketdb.h"
#include "gameutil.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <sys/stat.h>
#include <unistd.h>

#define CART_MAX_SECTORS   0x800u      // sectors per 0xBF command (cart driver)
#define CART_CMD_US        60          // per command
#define CART_BYTES_PER_US  6           // ~6 MB/s
#define CART_REFRESH_US    300
#define CART_TIMEOUT_US    5000000ull  // the read watchdog
#define FONT_W             6           // font_default.frf is 6x10
#define FONT_H             10

BenchCfg bench_cfg;
BenchStats bench_stats;
int bench_open_files = 0;

static u64 vt_us = 0;       // virtual clock
static u32 read_flags = 0;
static u32 read_count = 0;
static u32 refresh_count = 0;

int refresh_call_every = 10000;
bool force_refresh = false;

// ---------------------------------------------------------------------------
// clock, date, power
// ---------------------------------------------------------------------------

u64 timer_start(void) { return vt_us; }
u64 timer_ticks(u64 start) { return (vt_us - start) * (TICKS_PER_SEC / 1000000); }
u64 timer_msec(u64 start) { return (vt_us - start) / 1000; }
u64 timer_sec(u64 start) { return (vt_us - start) / 1000000; }
void wait_msec(u64 msec) { vt_us += msec * 1000; }

static u8 bcd(u32 v) { return (u8) (((v / 10) << 4) | (v % 10)); }

bool get_dstime(DsTime* t) {
    u64 s = bench_cfg.time_base_s + (vt_us / 1000000);
    memset(t, 0, sizeof(DsTime));
    t->bcd_s = bcd(s % 60);
    t->bcd_m = bcd((s / 60) % 60);
    t->bcd_h = bcd((s / 3600) % 24);
    t->bcd_D = bcd(7 + (u32) min(20ull, s / 86400));
    t->bcd_M = bcd(12);
    t->bcd_Y = bcd(26);
    return true;
}

void PowerOff(void) {
    bench_stats.poweroff++;
    printf("BENCH: PowerOff()\n");
}

// ---------------------------------------------------------------------------
// buttons, LED
// ---------------------------------------------------------------------------

u32 InputWait(u32 timeout_sec) {
    static u32 next = 0;
    (void) timeout_sec;
    return (next < bench_cfg.n_keys) ? bench_cfg.keys[next++] : BUTTON_A;
}

bool CheckButton(u32 button) {
    if ((button & BUTTON_B) && bench_cfg.abort_after_reads && (bench_stats.cart_reads >= bench_cfg.abort_after_reads))
        bench_cfg.abort_pressed = true;
    if ((button & BUTTON_B) && bench_cfg.abort_pressed) return true;
    if ((button & BUTTON_Y) && bench_cfg.hold_y) return true;
    return false;
}

void HID_SetNotificationLED(u32 period_ms, u32 rgb565_color) {
    bench_stats.led_calls++;
    bench_stats.led_last_color = rgb565_color;
    printf("BENCH: LED period %u ms, color %06X\n", (unsigned) period_ms, (unsigned) rgb565_color);
}

// ---------------------------------------------------------------------------
// screens
// ---------------------------------------------------------------------------

static void check_text(u16* screen, const char* str, int x, int y) {
    u32 width = (screen == TOP_SCREEN) ? SCREEN_WIDTH_TOP : SCREEN_WIDTH_BOT;
    u32 runes = 0;
    for (const char* p = str; *p; p++) if ((*p & 0xC0) != 0x80) runes++;
    if ((x < 0) || (y < 0) || ((u32) x + (runes * FONT_W) > width) || ((u32) y + FONT_H > SCREEN_HEIGHT)) {
        if (!bench_stats.text_overflows++)
            snprintf(bench_stats.text_overflow_example, sizeof(bench_stats.text_overflow_example),
                "%s x=%d y=%d \"%s\"", (screen == TOP_SCREEN) ? "top" : "bottom", x, y, str);
    }
}

void ClearScreen(u16* screen, u32 color) { (void) screen; (void) color; }
// GodMode9 does not clip rectangles: one past the edge writes outside the framebuffer.
void DrawRectangle(u16* screen, int x, int y, u32 width, u32 height, u32 color) {
    u32 sw = (screen == TOP_SCREEN) ? SCREEN_WIDTH_TOP : SCREEN_WIDTH_BOT;
    (void) color;
    if ((x < 0) || (y < 0) || ((u32) x + width > sw) || ((u32) y + height > SCREEN_HEIGHT)) {
        if (!bench_stats.text_overflows++)
            snprintf(bench_stats.text_overflow_example, sizeof(bench_stats.text_overflow_example),
                "%s rectangle x=%d y=%d w=%lu h=%lu", (screen == TOP_SCREEN) ? "top" : "bottom", x, y, width, height);
    }
}
void DrawString(u16* screen, const char* str, int x, int y, u32 color, u32 bgcolor) {
    (void) color; (void) bgcolor;
    check_text(screen, str, x, y);
}
u32 GetFontHeight(void) { return FONT_H; }
u32 GetFontWidth(void) { return FONT_W; }
void DrawCharacter(u16* screen, u32 character, int x, int y, u32 color, u32 bgcolor) {
    (void) screen; (void) character; (void) x; (void) y; (void) color; (void) bgcolor;
}

void TruncateString(char* dest, const char* orig, int nlength, int tpos) {
    int olen = (int) strnlen(orig, 256);
    if (nlength < 0) return;
    if ((nlength <= 3) || (nlength >= olen)) { strcpy(dest, orig); return; }
    if (tpos + 3 > nlength) tpos = nlength - 3;
    memcpy(dest, orig, (size_t) tpos);
    strcpy(dest + tpos, "...");
    strcpy(dest + tpos + 3, orig + olen - (nlength - tpos - 3));
}

bool ShowPrompt(bool ask, const char* format, ...) {
    va_list ap;
    (void) ask;
    bench_stats.prompts++;
    printf("PROMPT: ");
    va_start(ap, format);
    vprintf(format, ap);
    va_end(ap);
    printf("\n");
    return true;
}

// ---------------------------------------------------------------------------
// cartridge driver counters
// ---------------------------------------------------------------------------

void CTR_ResetRefreshCount(void) { refresh_count = 0; }
u32 CTR_GetRefreshCount(void) { return refresh_count; }
u32 CTR_TakeReadFlags(void) { u32 f = read_flags; read_flags = 0; return f; }

// One 0xBF command, with the refresh rule of CTR_CmdReadData.
static void cart_command(u32 bytes) {
    if ((read_count++ >= (u32) refresh_call_every) || force_refresh) {
        read_count = 0;
        refresh_count++;
        bench_stats.cart_refreshes++;
        vt_us += CART_REFRESH_US;
    }
    bench_stats.cart_reads++;
    bench_stats.cart_bytes += bytes;
    vt_us += CART_CMD_US + (bytes / CART_BYTES_PER_US);
}

// The cart is a read-only virtual file: past its end nothing is read.
static FRESULT cart_read(FIL* fp, void* buff, UINT btr, UINT* br) {
    *br = 0;
    if (fp->fptr >= fp->obj.objsize) return FR_OK;
    UINT n = (UINT) min((u64) btr, fp->obj.objsize - fp->fptr);
    if (bench_cfg.abort_at_offset && (fp->fptr <= bench_cfg.abort_at_offset) &&
        (fp->fptr + n > bench_cfg.abort_at_offset)) bench_cfg.abort_pressed = true;
    for (UINT done = 0; done < n; ) {
        UINT chunk = min(n - done, CART_MAX_SECTORS * 0x200u);
        if (bench_cfg.stop_after_reads && (bench_stats.cart_reads >= bench_cfg.stop_after_reads)) {
            vt_us += CART_TIMEOUT_US;
            bench_stats.timeouts++;
            read_flags |= CTR_RF_TIMEOUT;
            return FR_DISK_ERR;
        }
        cart_command(chunk);
        done += chunk;
    }
    ssize_t r = pread(fp->fd, buff, n, (off_t) fp->fptr);
    if (r != (ssize_t) n) return FR_DISK_ERR;
    fp->fptr += n;
    *br = n;
    return FR_OK;
}

// ---------------------------------------------------------------------------
// files
// ---------------------------------------------------------------------------

static bool host_path(const char* path, char* out, u32 size, bool* cart) {
    *cart = false;
    if (bench_cfg.cart_path && !strcmp(path, bench_cfg.cart_path)) {
        *cart = true;
        return snprintf(out, size, "%s", bench_cfg.image_file) < (int) size;
    }
    if (strncmp(path, "0:/", 3) != 0) return false;
    return snprintf(out, size, "%s/%s", bench_cfg.sd_root, path + 3) < (int) size;
}

static FRESULT errno_result(void) {
    if (errno == ENOENT) return FR_NO_FILE;
    if (errno == EEXIST) return FR_EXIST;
    return FR_DENIED;
}

FRESULT fvx_open(FIL* fp, const TCHAR* path, BYTE mode) {
    char host[512];
    bool cart;
    struct stat st;
    memset(fp, 0, sizeof(FIL));
    fp->fd = -1;
    if (!host_path(path, host, sizeof(host), &cart)) return FR_NO_PATH;
    if (cart && (mode & FA_WRITE)) return FR_DENIED;
    int flags = (mode & FA_WRITE) ? ((mode & FA_READ) ? O_RDWR : O_WRONLY) : O_RDONLY;
    if (mode & (FA_OPEN_ALWAYS | FA_CREATE_ALWAYS | FA_CREATE_NEW)) flags |= O_CREAT;
    if (mode & FA_CREATE_ALWAYS) flags |= O_TRUNC;
    if (mode & FA_CREATE_NEW) flags |= O_EXCL;
    int fd = open(host, flags, 0644);
    if (fd < 0) return errno_result();
    if (fstat(fd, &st) != 0) { close(fd); return FR_DISK_ERR; }
    fp->fd = fd;
    fp->cart = cart;
    fp->writable = (mode & FA_WRITE) != 0;
    fp->obj.objsize = (FSIZE_t) st.st_size;
    if ((mode & FA_OPEN_APPEND) == FA_OPEN_APPEND) fp->fptr = fp->obj.objsize;
    bench_open_files++;
    return FR_OK;
}

FRESULT fvx_read(FIL* fp, void* buff, UINT btr, UINT* br) {
    UINT dummy;
    if (!br) br = &dummy;
    *br = 0;
    if (fp->fd < 0) return FR_INVALID_OBJECT;
    if (fp->cart) return cart_read(fp, buff, btr, br);
    ssize_t r = pread(fp->fd, buff, btr, (off_t) fp->fptr);
    if (r < 0) return FR_DISK_ERR;
    fp->fptr += (FSIZE_t) r;
    *br = (UINT) r;
    return FR_OK;
}

FRESULT fvx_write(FIL* fp, const void* buff, UINT btw, UINT* bw) {
    UINT dummy;
    if (!bw) bw = &dummy;
    *bw = 0;
    if ((fp->fd < 0) || !fp->writable) return FR_DENIED;
    bench_stats.sd_writes++;
    ssize_t r = pwrite(fp->fd, buff, btw, (off_t) fp->fptr);
    if (r < 0) return FR_DISK_ERR;
    fp->fptr += (FSIZE_t) r;
    if (fp->fptr > fp->obj.objsize) fp->obj.objsize = fp->fptr;
    *bw = (UINT) r;
    return FR_OK;
}

FRESULT fvx_close(FIL* fp) {
    if (fp->fd < 0) return FR_INVALID_OBJECT;
    close(fp->fd);
    fp->fd = -1;
    bench_open_files--;
    return FR_OK;
}

// FatFs grows a file opened for writing when seeking past its end; a read-only
// file stops at its end; the cart (a virtual file) refuses.
FRESULT fvx_lseek(FIL* fp, FSIZE_t ofs) {
    if (fp->fd < 0) return FR_INVALID_OBJECT;
    if (ofs > fp->obj.objsize) {
        if (fp->cart) return FR_DENIED;
        if (!fp->writable) ofs = fp->obj.objsize;
        else if (ftruncate(fp->fd, (off_t) ofs) != 0) return FR_DISK_ERR;
        else fp->obj.objsize = ofs;
    }
    fp->fptr = ofs;
    return FR_OK;
}

FRESULT fvx_sync(FIL* fp) { return (fp->fd < 0) ? FR_INVALID_OBJECT : FR_OK; }

FRESULT fvx_stat(const TCHAR* path, FILINFO* fno) {
    char host[512];
    bool cart;
    struct stat st;
    if (!host_path(path, host, sizeof(host), &cart)) return FR_NO_PATH;
    if (stat(host, &st) != 0) return errno_result();
    if (fno) fno->fsize = (FSIZE_t) st.st_size;
    return FR_OK;
}

FRESULT fvx_rename(const TCHAR* path_old, const TCHAR* path_new) {
    char a[512], b[512];
    bool cart;
    struct stat st;
    if (!host_path(path_old, a, sizeof(a), &cart) || cart || !host_path(path_new, b, sizeof(b), &cart) || cart)
        return FR_NO_PATH;
    if (stat(b, &st) == 0) return FR_EXIST; // FatFs never overwrites
    return (rename(a, b) == 0) ? FR_OK : errno_result();
}

FRESULT fvx_unlink(const TCHAR* path) {
    char host[512];
    bool cart;
    if (!host_path(path, host, sizeof(host), &cart) || cart) return FR_NO_PATH;
    return (unlink(host) == 0) ? FR_OK : errno_result();
}

FRESULT fvx_qread(const TCHAR* path, void* buff, FSIZE_t ofs, UINT btr, UINT* br) {
    FIL fp;
    UINT brt = 0;
    FRESULT res = fvx_open(&fp, path, FA_READ | FA_OPEN_EXISTING);
    if (res != FR_OK) return res;
    res = fvx_lseek(&fp, ofs);
    if (res == FR_OK) res = fvx_read(&fp, buff, btr, &brt);
    fvx_close(&fp);
    if (br) *br = brt;
    else if ((res == FR_OK) && (brt != btr)) res = FR_DENIED;
    return res;
}

FRESULT fvx_qwrite(const TCHAR* path, const void* buff, FSIZE_t ofs, UINT btw, UINT* bw) {
    FIL fp;
    UINT bwt = 0;
    FRESULT res = fvx_open(&fp, path, FA_WRITE | FA_OPEN_ALWAYS);
    if (res != FR_OK) return res;
    res = fvx_lseek(&fp, ofs);
    if (res == FR_OK) res = fvx_write(&fp, buff, btw, &bwt);
    fvx_close(&fp);
    if (bw) *bw = bwt;
    else if ((res == FR_OK) && (bwt != btw)) res = FR_DENIED;
    return res;
}

FSIZE_t fvx_qsize(const TCHAR* path) {
    FILINFO fno;
    return (fvx_stat(path, &fno) == FR_OK) ? fno.fsize : 0;
}

FRESULT fvx_rmkdir(const TCHAR* path) {
    char host[512];
    bool cart;
    if (!host_path(path, host, sizeof(host), &cart) || cart) return FR_NO_PATH;
    for (char* p = host + strlen(bench_cfg.sd_root) + 1; ; p++) {
        if ((*p != '/') && *p) continue;
        char c = *p;
        *p = 0;
        if ((mkdir(host, 0755) != 0) && (errno != EEXIST)) return FR_DENIED;
        *p = c;
        if (!c) break;
    }
    return FR_OK;
}

// ---------------------------------------------------------------------------
// game formats. Encrypted images use a fake cipher (bench/encrypt_image.py
// makes them): a keystream XOR over the same regions as the real NCCH crypto
// (ExHeader, ExeFS, RomFS), with a second key for the ExeFS files other than
// icon and banner when flags[3] is set (7.x crypto), which needs the ExeFS
// header as in GodMode9. Validation copied from GodMode9 (game/ncch.c
// ValidateNcchHeader, game/ncsd.c ValidateNcsdHeader).
// ---------------------------------------------------------------------------

#define FAKE_KEY_ERROR (-2)
#define FAKE_PLAIN     (-1)

static u8 fake_keystream(u32 o, u32 key, u64 program_id) {
    u32 x = (o * 0x9E3779B1u) ^ (key * 0x85EBCA6Bu) ^ (u32) program_id ^ (u32) (program_id >> 32);
    x ^= x >> 15;
    x *= 0x2C1B3C6Du;
    x ^= x >> 12;
    x *= 0x297A2D39u;
    x ^= x >> 15;
    return (u8) x;
}

// Key of the byte at NCCH offset o: FAKE_PLAIN, 0, 1, or FAKE_KEY_ERROR.
static int fake_key(const NcchHeader* ncch, const ExeFsHeader* exefs, u32 o) {
    u32 exefs0 = ncch->offset_exefs * NCCH_MEDIA_UNIT, exefs1 = exefs0 + (ncch->size_exefs * NCCH_MEDIA_UNIT);
    u32 romfs0 = ncch->offset_romfs * NCCH_MEDIA_UNIT, romfs1 = romfs0 + (ncch->size_romfs * NCCH_MEDIA_UNIT);
    if (o < NCCH_EXTHDR_OFFSET) return FAKE_PLAIN;
    if (ncch->size_exthdr && (o < NCCH_EXTHDR_OFFSET + NCCH_EXTHDR_SIZE)) return 0;
    if (ncch->size_romfs && (o >= romfs0) && (o < romfs1)) return 0;
    if (!ncch->size_exefs || (o < exefs0) || (o >= exefs1)) return FAKE_PLAIN;
    if ((o < exefs0 + 0x200) || !ncch->flags[3]) return 0;
    if (!exefs) return FAKE_KEY_ERROR;
    u32 rel = o - exefs0 - 0x200;
    for (u32 i = 0; i < 10; i++) {
        const ExeFsFileHeader* f = exefs->files + i;
        if (!f->size || (rel < f->offset) || (rel >= f->offset + f->size)) continue;
        return (!strncmp(f->name, "icon", 8) || !strncmp(f->name, "banner", 8)) ? 0 : 1;
    }
    return 0;
}

u32 CryptNcch(void* data, u32 offset, u32 size, NcchHeader* ncch, ExeFsHeader* exefs, u16 crypt_to) {
    u8* p = (u8*) data;
    if (!NCCH_ENCRYPTED(ncch) || (crypt_to != NCCH_NOCRYPTO)) return 0;
    for (u32 i = 0; i < size; i++) {
        int key = fake_key(ncch, exefs, offset + i);
        if (key == FAKE_KEY_ERROR) return 1;
        if (key != FAKE_PLAIN) p[i] ^= fake_keystream(offset + i, (u32) key, ncch->programId);
    }
    return 0;
}

u32 SetupNcchCrypto(NcchHeader* ncch, u16 crypt_to) {
    (void) ncch; (void) crypt_to;
    return 0;
}

// ---------------------------------------------------------------------------
// reference mode: file picker, progress, CIA titlekeys (none: the bench only
// builds CIAs whose contents are not encrypted)
// ---------------------------------------------------------------------------

bool FileSelector(char* result, const char* text, const char* path, const char* pattern, u32 flags, bool new_style) {
    (void) text; (void) path; (void) pattern; (void) flags; (void) new_style;
    if (!bench_cfg.select_path) return false;
    snprintf(result, 256, "%s", bench_cfg.select_path);
    return true;
}

bool ShowProgress(u64 current, u64 total, const char* opstr) {
    (void) current; (void) total; (void) opstr;
    return !CheckButton(BUTTON_B);
}

u32 GetTitleKey(u8* titlekey, Ticket* ticket) { (void) titlekey; (void) ticket; return 1; }
u32 FindTitleKeyForId(u8* titlekey, u8* title_id) { (void) titlekey; (void) title_id; return 1; }
u32 DecryptCiaContentSequential(void* data, u32 size, u8* ctr, const u8* titlekey) {
    (void) data; (void) size; (void) ctr; (void) titlekey;
    return 1;
}

u32 ValidateNcchHeader(NcchHeader* header) {
    if (memcmp(header->magic, "NCCH", 4) != 0) return 1;
    u32 ncch_units = (NCCH_EXTHDR_OFFSET + header->size_exthdr) / NCCH_MEDIA_UNIT;
    if (header->size_plain) {
        if (header->offset_plain < ncch_units) return 1;
        ncch_units = (header->offset_plain + header->size_plain);
    }
    if (header->size_exefs) {
        if (header->offset_exefs < ncch_units) return 1;
        ncch_units = (header->offset_exefs + header->size_exefs);
    }
    if (header->size_romfs) {
        if (header->offset_romfs < ncch_units) return 1;
        ncch_units = (header->offset_romfs + header->size_romfs);
    }
    return (ncch_units > header->size) ? 1 : 0;
}

u32 ValidateNcsdHeader(NcsdHeader* header) {
    static const u8 zeroes[16] = { 0 };
    if ((memcmp(header->magic, "NCSD", 4) != 0) || (memcmp(header->partitions_fs_type, zeroes, 8) != 0) ||
        !header->mediaId) return 1;
    u32 data_units = 0;
    for (u32 i = 0; i < 8; i++) {
        NcchPartition* partition = header->partitions + i;
        if ((i == 0) && !partition->size) return 1;
        else if (!partition->size) continue;
        if (partition->offset < data_units) return 1;
        data_units = partition->offset + partition->size;
    }
    return (data_units > header->size) ? 1 : 0;
}

u64 bench_virtual_ms(void) {
    return vt_us / 1000;
}
