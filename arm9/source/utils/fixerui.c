#include "fixerui.h"

#include <stdarg.h>

#include "ui.h"
#include "hid.h"
#include "timer.h"
#include "command_ctr.h"
#include "language.h"

#define FIXERUI_REFRESH_MS  120
#define FIXERUI_IDLE_WARN_S 3
#define UI_ETA_MIN_TRIES    4       // tries on a block before its own pace counts in the time left
#define UI_LINE_MAX         160     // bytes: a row in UTF-8
#define UI_GAP              4       // pixels between rows: the default font is small
#define UI_BIG_X            108     // bottom screen: small text right of the big percentage
#define UI_MAP_BOXES        ((SCREEN_WIDTH_MAIN - UI_MAP_X) / UI_MAP_STEP) // sector view: boxes that fit (a box may hold several sectors)
#define UI_MAP_X            64
#define UI_MAP_BOX_W        8
#define UI_MAP_STEP         10

#define UI_GOOD             COLOR_BRIGHTGREEN
#define UI_BAD              COLOR_RED
#define UI_WARN             COLOR_BRIGHTYELLOW
#define UI_DIM              COLOR_GREY

#ifdef FIXER_SIM
#define UI_TITLE            "CARTRIDGE FIXER v" FIXER_VERSION " (SIM)"
#else
#define UI_TITLE            "CARTRIDGE FIXER v" FIXER_VERSION
#endif

// MAIN_SCREEN rows (block view)
enum { M_PART = 0, M_UNIT, M_BLANK1, M_STATUS, M_RETRY, M_INFO, M_BLANK2, M_MAP, M_LEGEND, M_BLANK3, M_SKIP,
       M_BLANK4, M_REFRESH, M_ROWS };
// ALT_SCREEN rows (dashboard), row 0 is the title bar; A_BIG and A_BIG2 hold the
// percentage in double size, with the times to its right
enum { A_PASS = 1, A_PART, A_BAR, A_BIG, A_BIG2, A_SEP1, A_OK, A_FIXED, A_RESCUED, A_BAD, A_DETAIL, A_XFER,
       A_SEP2, A_CFG, A_HELP1, A_HELP2, A_ROWS };

static bool ui_active = false;
static FixerConfig ui_cfg;
static FixerStats ui_st;
static FixerUiUnitState ui_unit;
static u8 ui_map[UI_MAP_BOXES];         // 1: right, 2: wrong
static u32 ui_map_n = 0, ui_map_per = 1;
static char ui_status[UI_LINE_MAX];
static u32 ui_pass_no = 1, ui_pass_total = 1, ui_mode = FIXMODE_FULL;
static u32 ui_part = 0;
static char ui_kind[24];
static u32 ui_index = 0, ui_total = 0;
static char ui_step[UI_LINE_MAX];       // empty: the pass itself
static u64 ui_step_done = 0, ui_step_total = 0, ui_step_start = 0;

static u64 ui_start = 0, ui_last_hb = 0, ui_last_draw = 0;
static u64 ui_bytes_base = 0;   // bytes already done when the pass (or resume) started
static u64 ui_unit_start = 0;   // when the block in hand began its repair (0: no repair)
static u64 ui_eta_end = 0;      // smoothed end of the pass or step, ms from its start (0: not known)
static u32 ui_spin = 0, ui_max_tick_ms = 0, ui_bar_pct = 0xFFFFFFFFu;
static char main_cache[M_ROWS][UI_LINE_MAX];
static char alt_cache[A_ROWS][UI_LINE_MAX];
static char big_cache[16];
static char map_cache[UI_MAP_BOXES + 1];

static u32 ui_lh(void) {
    return GetFontHeight() + UI_GAP;
}

static u32 ui_y(u32 row) {
    return 4 + (row * ui_lh());
}

// Text at twice the font size (GodMode9 has one size): each glyph goes to a
// one-character buffer, then is copied as 2x2 blocks. ASCII only, clipped.
void FixerUI_DrawBig(u16* screen, const char* str, int x, int y, u32 color, u32 bgcolor) {
    static u16 glyph[8 * SCREEN_HEIGHT];
    u32 fw = GetFontWidth(), fh = GetFontHeight();
    u32 width = (screen == TOP_SCREEN) ? SCREEN_WIDTH_TOP : SCREEN_WIDTH_BOT;
    if ((y < 0) || ((u32) y + (2 * fh) > SCREEN_HEIGHT) || (fw > 8)) return;
    for (; *str && (x >= 0) && ((u32) x + (2 * fw) <= width); str++, x += (int) (2 * fw)) {
        DrawCharacter(glyph, (u8) *str, 0, 0, 1, 0);
        for (u32 yy = 0; yy < fh; yy++)
            for (u32 xx = 0; xx < fw; xx++) {
                bool on = glyph[(xx * SCREEN_HEIGHT) + (SCREEN_HEIGHT - yy - 1)] == 1;
                DrawRectangle(screen, x + (int) (2 * xx), y + (int) (2 * yy), 2, 2, on ? color : bgcolor);
            }
    }
}

// Redraws one row (from x on) only when its text or color changed.
static void PRINTF_ARGS(7) ui_row(u16* screen, u32 width, u32 row, u32 x, u32 color, char* cache,
                                  const char* fmt, ...) {
    char buf[UI_LINE_MAX - 9];
    char key[UI_LINE_MAX];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    snprintf(key, sizeof(key), "%08lX%s", color, buf);
    if (!strcmp(key, cache)) return;
    snprintf(cache, UI_LINE_MAX, "%s", key);
    DrawRectangle(screen, x, ui_y(row), width - x, GetFontHeight(), COLOR_STD_BG);
    DrawString(screen, buf, x + 4, ui_y(row), color, COLOR_STD_BG);
}

#define MAIN_ROW(r, ...)      ui_row(MAIN_SCREEN, SCREEN_WIDTH_MAIN, (r), 0, COLOR_STD_FONT, main_cache[(r)], __VA_ARGS__)
#define MAIN_ROW_C(r, c, ...) ui_row(MAIN_SCREEN, SCREEN_WIDTH_MAIN, (r), 0, (c), main_cache[(r)], __VA_ARGS__)
#define ALT_ROW(r, ...)       ui_row(ALT_SCREEN, SCREEN_WIDTH_ALT, (r), 0, COLOR_STD_FONT, alt_cache[(r)], __VA_ARGS__)
#define ALT_ROW_C(r, c, ...)  ui_row(ALT_SCREEN, SCREEN_WIDTH_ALT, (r), 0, (c), alt_cache[(r)], __VA_ARGS__)
#define ALT_ROW_AT(r, x, c, ...) ui_row(ALT_SCREEN, SCREEN_WIDTH_ALT, (r), (x), (c), alt_cache[(r)], __VA_ARGS__)

// What a partition of a game cartridge holds.
static const char* ui_part_name(u32 part) {
    static const char* const* names[8] = { &STR_FIXER_UI_PART_GAME, &STR_FIXER_UI_PART_MANUAL,
        &STR_FIXER_UI_PART_DLP, NULL, NULL, NULL, &STR_FIXER_UI_PART_N3DS, &STR_FIXER_UI_PART_SYSTEM };
    static char other[UTF_BUFFER_BYTESIZE(24)];
    if (part >= 8) return "?";
    if (names[part]) return *names[part];
    snprintf(other, sizeof(other), STR_FIXER_UI_PART_N, part);
    return other;
}

const char* FixerMode_Label(u32 mode) {
    return (mode == FIXMODE_RETRY) ? STR_FIXER_RETRY_BAD : (mode == FIXMODE_SCAN) ? STR_FIXER_SCAN_ONLY :
        STR_FIXER_FULL_PASS;
}

// The engine's short block kinds, in words.
static const char* ui_kind_name(const char* kind) {
    static const struct { const char* kind; const char* const* name; } names[] = {
        { "exthdr", &STR_FIXER_UI_KIND_EXTHDR }, { "exefs_hdr", &STR_FIXER_UI_KIND_EXEFS_HDR },
        { "romfs_hdr", &STR_FIXER_UI_KIND_ROMFS_HDR }, { "exefs", &STR_FIXER_UI_KIND_EXEFS },
        { "l1", &STR_FIXER_UI_KIND_INDEX }, { "l2", &STR_FIXER_UI_KIND_INDEX }, { "l3", &STR_FIXER_UI_KIND_L3 },
        { "ncch", &STR_FIXER_UI_KIND_NCCH } };
    for (u32 i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        if (!strcmp(kind, names[i].kind)) return *names[i].name;
    return kind;
}

static void ui_hms(char* out, u32 size, u64 s) {
    snprintf(out, size, "%02llu:%02llu:%02llu", s / 3600, (s / 60) % 60, s % 60);
}

void FixerUI_Begin(void) {
    ui_active = true;
    memset(&ui_st, 0, sizeof(ui_st));
    memset(&ui_unit, 0, sizeof(ui_unit));
    memset(main_cache, 0, sizeof(main_cache));
    memset(alt_cache, 0, sizeof(alt_cache));
    big_cache[0] = map_cache[0] = ui_step[0] = 0;
    ui_map_n = 0;
    ui_start = ui_last_hb = timer_start();
    ui_last_draw = 0;
    ui_spin = ui_max_tick_ms = 0;
    ui_bar_pct = 0xFFFFFFFFu;
    ClearScreen(MAIN_SCREEN, COLOR_STD_BG);
    ClearScreen(ALT_SCREEN, COLOR_STD_BG);
    DrawRectangle(ALT_SCREEN, 0, 0, SCREEN_WIDTH_ALT, ui_lh() + 2, COLOR_STD_FONT);
    DrawString(ALT_SCREEN, UI_TITLE, 4, 3, COLOR_STD_BG, COLOR_STD_FONT);
}

void FixerUI_End(void) {
    if (!ui_active) return;
    ui_active = false;
    ClearScreen(MAIN_SCREEN, COLOR_STD_BG);
    ClearScreen(ALT_SCREEN, COLOR_STD_BG);
}

void FixerUI_SetConfig(const FixerConfig* cfg) { ui_cfg = *cfg; }
void FixerUI_SetStats(const FixerStats* st) { ui_st = *st; }
void FixerUI_Heartbeat(void) { ui_last_hb = timer_start(); }
u32 FixerUI_MaxTickMs(void) { return ui_max_tick_ms; }

void FixerUI_SetPass(u32 pass_no, u32 pass_total, u32 mode) {
    ui_pass_no = pass_no;
    ui_pass_total = pass_total;
    ui_mode = mode;
    ui_start = timer_start();
    ui_bytes_base = ui_st.bytes_done; // set by FixerUI_SetStats just before
    ui_eta_end = 0;
}

void FixerUI_SetPart(u32 part) { ui_part = part; }

void FixerUI_SetUnit(const char* kind, u32 index, u32 total) {
    snprintf(ui_kind, sizeof(ui_kind), "%s", kind);
    ui_index = index;
    ui_total = total;
}

void FixerUI_SetStep(const char* what, u64 done, u64 total) {
    if ((what != NULL) != (*ui_step != 0)) ui_eta_end = 0; // into or out of a step: another clock
    if (what && !*ui_step) ui_step_start = timer_start();
    snprintf(ui_step, sizeof(ui_step), "%s", what ? what : "");
    ui_step_done = done;
    ui_step_total = total;
}

// Copies what it needs: the engine's buffers change under it. The sectors go
// into at most UI_MAP_BOXES boxes, a box being wrong if any of its sectors is.
void FixerUI_SetUnitState(const FixerUiUnitState* s) {
    if (!s->active) ui_unit_start = 0;
    else if (!ui_unit.active) ui_unit_start = timer_start();
    ui_unit = *s;
    ui_map_n = 0;
    if (s->bad && s->nsec) {
        ui_map_per = (s->nsec + UI_MAP_BOXES - 1) / UI_MAP_BOXES;
        ui_map_n = (s->nsec + ui_map_per - 1) / ui_map_per;
        for (u32 g = 0; g < ui_map_n; g++) {
            ui_map[g] = 1;
            for (u32 k = g * ui_map_per; (k < (g + 1) * ui_map_per) && (k < s->nsec); k++)
                if (s->bad[k]) ui_map[g] = 2;
        }
    }
    snprintf(ui_status, sizeof(ui_status), "%s", s->status ? s->status : "");
    ui_unit.bad = NULL;
    ui_unit.status = NULL;
}

// One box per sector (or group of sectors): green right, red wrong.
static void draw_map(void) {
    char key[UI_MAP_BOXES + 1];
    for (u32 g = 0; g < ui_map_n; g++) key[g] = (char) ('0' + ui_map[g]);
    key[ui_map_n] = 0;
    if (!strcmp(key, map_cache)) return;
    snprintf(map_cache, sizeof(map_cache), "%s", key);
    u32 y = ui_y(M_MAP);
    DrawRectangle(MAIN_SCREEN, 0, y, SCREEN_WIDTH_MAIN, GetFontHeight(), COLOR_STD_BG);
    if (!ui_map_n) return;
    DrawString(MAIN_SCREEN, STR_FIXER_UI_SECTORS, 4, y, UI_DIM, COLOR_STD_BG);
    for (u32 g = 0; g < ui_map_n; g++)
        DrawRectangle(MAIN_SCREEN, UI_MAP_X + (g * UI_MAP_STEP), y, UI_MAP_BOX_W, GetFontHeight(),
            (ui_map[g] == 2) ? UI_BAD : UI_GOOD);
}

static void draw_main(void) {
    MAIN_ROW(M_PART, STR_FIXER_UI_CHECKING, ui_part_name(ui_part), ui_part);
    if (*ui_step) MAIN_ROW_C(M_UNIT, UI_WARN, "%s", ui_step);
    else if (ui_total) MAIN_ROW_C(M_UNIT, UI_WARN, STR_FIXER_UI_BLOCK_N, ui_kind_name(ui_kind), ui_index + 1, ui_total);
    else MAIN_ROW_C(M_UNIT, UI_WARN, "%s", ui_kind_name(ui_kind));
    MAIN_ROW_C(M_REFRESH, UI_DIM, STR_FIXER_UI_REFRESHES, CTR_GetRefreshCount());
    if (!ui_unit.active) {
        MAIN_ROW_C(M_STATUS, UI_DIM, "%s", STR_FIXER_UI_READING);
        for (u32 r = M_RETRY; r < M_BLANK4; r++) if (r != M_MAP) MAIN_ROW(r, " ");
        ui_map_n = 0;
        draw_map();
        return;
    }
    MAIN_ROW_C(M_STATUS, ui_unit.confirm_left ? UI_GOOD : COLOR_STD_FONT, "%s", ui_status);
    // fits the bottom screen even at the highest limits (100000 tries, 10000 identical reads)
    if (ui_unit.stuck) MAIN_ROW(M_RETRY, STR_FIXER_UI_TRIES_STUCK, ui_unit.attempt,
        ui_unit.retry_limit, ui_unit.stuck, ui_unit.stuck_max);
    else MAIN_ROW(M_RETRY, STR_FIXER_UI_TRIES, ui_unit.attempt, ui_unit.retry_limit);
    if (ui_unit.confirm_left) MAIN_ROW_C(M_INFO, UI_GOOD, STR_FIXER_UI_MAKING_SURE, ui_unit.confirm_left);
    else if (ui_map_n) MAIN_ROW_C(M_INFO, ui_unit.captured ? UI_GOOD : COLOR_STD_FONT, STR_FIXER_UI_WRONG_SECTORS,
        ui_unit.unstable, ui_unit.nsec, ui_unit.captured ? STR_FIXER_UI_RIGHT_SAVED : "");
    else MAIN_ROW_C(M_INFO, ui_unit.captured ? UI_GOOD : COLOR_STD_FONT, STR_FIXER_UI_CHANGING,
        ui_unit.unstable, ui_unit.captured ? STR_FIXER_UI_RIGHT_SAVED : "");
    draw_map();
    if (!ui_map_n) MAIN_ROW(M_LEGEND, " ");
    else if (ui_map_per > 1) MAIN_ROW_C(M_LEGEND, UI_DIM, STR_FIXER_UI_LEGEND_N, ui_map_per);
    else MAIN_ROW_C(M_LEGEND, UI_DIM, "%s", STR_FIXER_UI_LEGEND_1);
    if (ui_unit.attempt > ui_unit.retry_limit)
        MAIN_ROW_C(M_SKIP, UI_WARN, ui_cfg.autoskip ? STR_FIXER_UI_SKIPPING : STR_FIXER_UI_HOLD_Y,
            ui_unit.retry_limit);
    else MAIN_ROW(M_SKIP, " ");
}

static void draw_bar(u32 pct) {
    if (pct == ui_bar_pct) return;
    ui_bar_pct = pct;
    const u32 bx = 4, by = ui_y(A_BAR), bw = SCREEN_WIDTH_ALT - 8, bh = GetFontHeight() + 2;
    u32 fill = ((bw - 4) * pct) / 100;
    DrawRectangle(ALT_SCREEN, bx, by, bw, bh, COLOR_STD_FONT);
    DrawRectangle(ALT_SCREEN, bx + 2, by + 2, bw - 4, bh - 4, COLOR_STD_BG);
    if (fill) DrawRectangle(ALT_SCREEN, bx + 2, by + 2, fill, bh - 4, UI_GOOD);
}

// The percentage in double size: what can be read from across the room.
static void draw_big_pct(u32 pct) {
    char s[16];
    snprintf(s, sizeof(s), "%3lu%%", pct);
    if (!strcmp(s, big_cache)) return;
    snprintf(big_cache, sizeof(big_cache), "%s", s);
    FixerUI_DrawBig(ALT_SCREEN, s, 4, (int) ui_y(A_BIG) + 2, COLOR_STD_FONT, COLOR_STD_BG);
}

// Done, total and milliseconds spent for the bar: the pass, or the step under way.
static void ui_progress(u64* done, u64* total, u64* ms) {
    if (*ui_step) {
        *done = ui_step_done;
        *total = ui_step_total;
        *ms = timer_msec(ui_step_start);
        return;
    }
    // speed of this session only: bytes restored by a resume took no time here
    *done = (ui_st.bytes_done > ui_bytes_base) ? ui_st.bytes_done - ui_bytes_base : 0;
    *total = (ui_st.bytes_total > ui_bytes_base) ? ui_st.bytes_total - ui_bytes_base : 0;
    *ms = timer_msec(ui_start);
}

// What the block under repair may still take (ms): its tries left at its own pace,
// fewer when the stuck limit or the confirm reads end it sooner. *spent: its time so far.
static u64 ui_block_left_ms(u64* spent) {
    *spent = 0;
    if (*ui_step || !ui_unit.active || !ui_unit_start) return 0;
    *spent = timer_msec(ui_unit_start);
    u32 tries = ui_unit.attempt, left = 0;
    if (ui_unit.confirm_left) left = ui_unit.confirm_left;
    else if (tries < ui_unit.retry_limit) {
        left = ui_unit.retry_limit - tries;
        if (ui_unit.stuck && (ui_unit.stuck_max > ui_unit.stuck)) left = min(left, ui_unit.stuck_max - ui_unit.stuck);
    }
    // a few tries first: the first ones are mostly single-sector re-reads (a quarter each)
    return (tries >= UI_ETA_MIN_TRIES) ? (*spent / tries) * left : 0;
}

// Time left (ms, or false when not known yet): the bytes left at the pace of the blocks
// done so far, plus what the block under repair may still take. The pace leaves that
// block out (its bytes count only once it is done), so a long repair no longer swells
// the estimate. Small changes of the end time are smoothed (no jitter at each redraw);
// a change of over a quarter of the time left (a repair starts or ends) is taken at once.
static bool ui_time_left(u64 done, u64 total, u64 ms, u64* left) {
    u64 spent, block_left = ui_block_left_ms(&spent);
    u64 rest = (total > done) ? total - done : 0;
    rest -= min(rest, spent ? (u64) ui_unit.nsec * 0x200 : 0);
    u64 pace = (ms > spent) ? ms - spent : 0;
    if (!done || !pace || (total <= done)) {
        ui_eta_end = 0;
        return false;
    }
    u64 end = ms + ((rest * pace) / done) + block_left;
    u64 change = (end > ui_eta_end) ? end - ui_eta_end : ui_eta_end - end;
    u64 shown = (ui_eta_end > ms) ? ui_eta_end - ms : 0;
    ui_eta_end = (!ui_eta_end || (4 * change > shown)) ? end : ((3 * ui_eta_end) + end) / 4;
    *left = (ui_eta_end > ms) ? ui_eta_end - ms : 0;
    return true;
}

static void draw_times(u64 elapsed, u64 idle_ms) {
    static const char spin[] = "|/-\\";
    char el[16], left[16] = "--:--:--";
    u64 done, total, ms, left_ms;
    ui_progress(&done, &total, &ms);
    u64 all = *ui_step ? total : ui_st.bytes_total, all_done = *ui_step ? done : ui_st.bytes_done;
    u32 pct = all ? (u32) min(100ull, (all_done * 100) / all) : 0;
    if (ui_time_left(done, total, ms, &left_ms)) ui_hms(left, sizeof(left), (left_ms + 999) / 1000);
    ui_hms(el, sizeof(el), elapsed);
    draw_bar(pct);
    draw_big_pct(pct);
    if (idle_ms >= FIXERUI_IDLE_WARN_S * 1000) ALT_ROW_AT(A_BIG, UI_BIG_X, UI_BAD, STR_FIXER_UI_NO_ANSWER, idle_ms / 1000);
    else ALT_ROW_AT(A_BIG, UI_BIG_X, COLOR_STD_FONT, STR_FIXER_UI_TIME_LEFT, left);
    ALT_ROW_AT(A_BIG2, UI_BIG_X, UI_DIM, STR_FIXER_UI_ELAPSED, el, spin[ui_spin & 3]);
}

static void draw_alt(u64 elapsed, u64 idle_ms) {
    const u32* n = ui_st.n;
    u32 bad = FixerStats_Bad(&ui_st);
    if (*ui_step) ALT_ROW_C(A_PASS, UI_WARN, "%s", ui_step);
    else if (ui_pass_total) ALT_ROW(A_PASS, STR_FIXER_UI_PASS_N, ui_pass_no, ui_pass_total, FixerMode_Label(ui_mode));
    else ALT_ROW(A_PASS, STR_FIXER_UI_PASS_STABLE, ui_pass_no, FixerMode_Label(ui_mode));
    ALT_ROW_C(A_PART, UI_DIM, "%s, %s", ui_part_name(ui_part), ui_kind_name(ui_kind));
    draw_times(elapsed, idle_ms);
    // a retry pass reads the hash tables on top of its list: only the list counts here
    ALT_ROW_C(A_OK, UI_GOOD, STR_FIXER_UI_RIGHT_AT_ONCE, (ui_mode == FIXMODE_RETRY) ? ui_st.ok_listed : n[UR_OK]);
    ALT_ROW_C(A_FIXED, UI_GOOD, STR_FIXER_UI_REPAIRED, n[UR_FIXED]);
    ALT_ROW_C(A_RESCUED, n[UR_RESCUED] ? UI_WARN : COLOR_STD_FONT, STR_FIXER_UI_RESCUED,
        n[UR_RESCUED]);
    ALT_ROW_C(A_BAD, bad ? UI_BAD : COLOR_STD_FONT, STR_FIXER_UI_STILL_BAD, bad);
    ALT_ROW_C(A_DETAIL, UI_DIM, STR_FIXER_UI_DETAIL, n[UR_SKIPPED], n[UR_UNFIXABLE],
        n[UR_UNVERIFIABLE]);
    ALT_ROW_C(A_XFER, UI_DIM, STR_FIXER_UI_XFER, n[UR_SHORT] + n[UR_UNREADABLE] + n[UR_SCAN_BAD],
        ui_st.transfer_errors);
    ALT_ROW_C(A_CFG, UI_DIM, STR_FIXER_UI_CFG, ui_cfg.retries_before_skip,
        ui_cfg.rescue ? STR_FIXER_ON : STR_FIXER_OFF, ui_cfg.reference ? STR_FIXER_ON : STR_FIXER_OFF);
    ALT_ROW(A_HELP1, "%s", STR_FIXER_UI_HELP_B);
    ALT_ROW_C(A_HELP2, UI_DIM, "%s", STR_FIXER_UI_HELP_Y);
}

void FixerUI_Tick(void) {
    if (!ui_active || (ui_last_draw && (timer_msec(ui_last_draw) < FIXERUI_REFRESH_MS))) return;
    u64 tick = timer_start();
    ui_last_draw = tick;
    ui_spin++;
    draw_main();
    draw_alt(timer_sec(ui_start), timer_msec(ui_last_hb));
    u32 ms = (u32) timer_msec(tick);
    if (ms > ui_max_tick_ms) ui_max_tick_ms = ms;
}
