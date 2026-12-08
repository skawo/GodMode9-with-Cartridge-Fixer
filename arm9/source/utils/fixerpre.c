// Cartridge Fixer: the pre-flight screen (three pages of settings).

#include "fixerui.h"
#include "fixer_int.h"

#include "ui.h"
#include "hid.h"
#include "fsutil.h"
#include "language.h"

#define PF_ROWS  6
#define PF_PAGES 3
#define PF_REF   2      // the Reference page
#define NO_BOOL  0xFFFF

// The texts are GodMode9 language strings (STR_*), set at run time: the tables
// hold their addresses.
typedef const char* const* PfText;

typedef struct {
    PfText label;       // NULL: no such row on this page
    PfText help1;
    PfText help2;
    u16 bool_at;        // its checkbox in FixerConfig, else NO_BOOL
    bool action;        // A does it
} PfRow;

#define BOOL(f) offsetof(FixerConfig, f), false
#define LIST    NO_BOOL, false
#define ACTION  NO_BOOL, true
#define ROW(k)  &STR_FIXER_##k, &STR_FIXER_##k##_HELP1, &STR_FIXER_##k##_HELP2

static const u32 retry_presets[] = { 100, 250, 500, 1000, 2500, 10000 };
static const PfText retry_labels[] = { &STR_FIXER_FAST, NULL, &STR_FIXER_DEFAULT, &STR_FIXER_PATIENT,
    &STR_FIXER_VERY_PATIENT, &STR_FIXER_EXTREME };
static const u32 stuck_presets[] = { 25, 50, 100, 200 };
static const PfText stuck_labels[] = { NULL, &STR_FIXER_DEFAULT, NULL, NULL };
static const u32 pass_presets[] = { 1, 2, 3, 5, 10, 0 };

static const PfText page_names[PF_PAGES] = { &STR_FIXER_PAGE_PASS, &STR_FIXER_PAGE_ADVANCED, &STR_FIXER_PAGE_REFERENCE };

static const PfRow page_rows[PF_PAGES][PF_ROWS] = { {
    { ROW(MODE), LIST },
    { ROW(PASSES), LIST },
    { ROW(RESCUE), BOOL(rescue) },
    { ROW(AUTOSKIP), BOOL(autoskip) },
    { ROW(LOG), BOOL(log) },
    { ROW(ON_END), LIST },
}, {
    { ROW(RETRIES), LIST },
    { ROW(STUCK), LIST },
    { ROW(CONFIRM), LIST },
    { ROW(REFRESH), BOOL(refresh_every_read) },
    { ROW(DEBUG), BOOL(debug_log) },
}, {
    { ROW(REF_MODE), LIST },
    { ROW(REF_FILE), ACTION },
    { ROW(REF_CART), ACTION },
} };

static int n_rows(int page) {
    int n = 0;
    while ((n < PF_ROWS) && page_rows[page][n].label) n++;
    return n;
}

static bool* row_bool(FixerConfig* cfg, int page, int row) {
    u16 at = page_rows[page][row].bool_at;
    return (at == NO_BOOL) ? NULL : (bool*) ((u8*) cfg + at);
}

static int preset_index(const u32* arr, int n, u32 val) {
    int best = 0;
    u32 bestd = 0xFFFFFFFFu;
    for (int i = 0; i < n; i++) {
        u32 d = (val > arr[i]) ? (val - arr[i]) : (arr[i] - val);
        if (d < bestd) { bestd = d; best = i; }
    }
    return best;
}

// The value in use, even when fixer.cfg holds one that is not a preset.
static void preset_value(char* out, u32 size, u32 val, const u32* presets, const PfText* labels, int n) {
    int i = preset_index(presets, n, val);
    if (val != presets[i]) snprintf(out, size, STR_FIXER_CUSTOM, val);
    else if (labels[i]) snprintf(out, size, "%lu (%s)", val, *labels[i]);
    else snprintf(out, size, "%lu", val);
}

static u32 cycle(u32 v, u32 n, int dir) {
    return (v + n + (u32) dir) % n;
}

static u32 next_preset(const u32* presets, int n, u32 val, int dir) {
    return presets[cycle(preset_index(presets, n, val), n, dir)];
}

static void row_value(const FixerConfig* cfg, int page, int row, u32 retry_count, bool ref_file, char* out, u32 size) {
    static const PfText ends[] = { &STR_FIXER_END_NOTHING, &STR_FIXER_END_LED, &STR_FIXER_END_POWEROFF };
    *out = 0;
    if ((page == 0) && (row == 0)) {
        if (cfg->mode == FIXMODE_RETRY) snprintf(out, size, "%s (%lu)", FixerMode_Label(cfg->mode), retry_count);
        else snprintf(out, size, "%s", FixerMode_Label(cfg->mode));
    } else if ((page == 0) && (row == 1)) {
        if (cfg->passes) snprintf(out, size, "%lu", cfg->passes);
        else snprintf(out, size, "%s", STR_FIXER_UNTIL_STABLE);
    } else if ((page == 0) && (row == 5)) snprintf(out, size, "%s", *ends[cfg->on_end]);
    else if ((page == 1) && (row == 0))
        preset_value(out, size, cfg->retries_before_skip, retry_presets, retry_labels, countof(retry_presets));
    else if ((page == 1) && (row == 1))
        preset_value(out, size, cfg->stuck_limit, stuck_presets, stuck_labels, countof(stuck_presets));
    else if ((page == 1) && (row == 2)) snprintf(out, size, "%lu", cfg->confirm_reads);
    else if (page == PF_REF) snprintf(out, size, "%s%s", cfg->reference ? STR_FIXER_ON : STR_FIXER_OFF,
        ref_file ? "" : STR_FIXER_NO_FILE_YET);
}

static void row_change(FixerConfig* cfg, int page, int row, int dir, u32 retry_count) {
    bool* b = row_bool(cfg, page, row);
    if (b) *b = !*b;
    else if ((page == 0) && (row == 0)) {
        cfg->mode = cycle(cfg->mode, FIXMODE_COUNT, dir);
        if ((cfg->mode == FIXMODE_RETRY) && !retry_count) cfg->mode = cycle(cfg->mode, FIXMODE_COUNT, dir);
    } else if ((page == 0) && (row == 1)) {
        int i = cfg->passes ? preset_index(pass_presets, countof(pass_presets), cfg->passes) : (int) countof(pass_presets) - 1;
        cfg->passes = pass_presets[cycle(i, countof(pass_presets), dir)];
    } else if ((page == 0) && (row == 5)) cfg->on_end = cycle(cfg->on_end, FIXEND_COUNT, dir);
    else if ((page == 1) && (row == 0))
        cfg->retries_before_skip = next_preset(retry_presets, countof(retry_presets), cfg->retries_before_skip, dir);
    else if ((page == 1) && (row == 1))
        cfg->stuck_limit = next_preset(stuck_presets, countof(stuck_presets), cfg->stuck_limit, dir);
    else if ((page == 1) && (row == 2))
        cfg->confirm_reads = 1 + cycle(cfg->confirm_reads ? cfg->confirm_reads - 1 : 0, FIXER_CFG_MAX_CONFIRM, dir);
    else if ((page == PF_REF) && (row == 0)) cfg->reference = !cfg->reference;
}

// The actions of the Reference page: make gm9/out/<name>.crh.
static void row_action(const char* path, FixerConfig* cfg, int row) {
    char src[256], ref[256], name[UTF_BUFFER_BYTESIZE(40)];
    if ((row == 1) && !FileSelector(src, STR_FIXER_PICK_REFERENCE, "0:/", "*", 0, true))
        return;
    if (!FixerRef_Make(path, (row == 1) ? src : path)) return;
    FixerRef_PathOf(path, ref, sizeof(ref));
    TruncateString(name, ref, 40, 8);
    cfg->reference = true;
    ShowPrompt(false, STR_FIXER_REFERENCE_READY, name);
}

// Bottom screen: page tabs, one row per setting (name left, value right), the
// START button under them, and the keys. Top screen: what the selected row
// does and, in plain sentences, what the run will do.

#define PF_X        8
#define PF_START_W  120

static u32 pf_lh(void) {
    return GetFontHeight() + 4;
}

static void pf_tabs(int page) {
    const u32 lh = pf_lh();
    u32 total = 0;
    for (int p = 0; p < PF_PAGES; p++) total += GetDrawStringWidth(*page_names[p]) + ((p > 0) ? 16 : 0);
    DrawRectangle(MAIN_SCREEN, 0, 0, SCREEN_WIDTH_MAIN, lh + 2, COLOR_STD_FONT);
    DrawString(MAIN_SCREEN, "<L", 4, 2, COLOR_STD_BG, COLOR_STD_FONT);
    DrawString(MAIN_SCREEN, "R>", SCREEN_WIDTH_MAIN - 4 - GetDrawStringWidth("R>"), 2, COLOR_STD_BG, COLOR_STD_FONT);
    int x = (int) (SCREEN_WIDTH_MAIN - total) / 2;
    for (int p = 0; p < PF_PAGES; p++) {
        u32 w = GetDrawStringWidth(*page_names[p]);
        bool cur = (p == page);
        if (cur) DrawRectangle(MAIN_SCREEN, x - 4, 0, w + 8, lh + 2, COLOR_STD_BG);
        DrawString(MAIN_SCREEN, *page_names[p], x, 2, cur ? COLOR_STD_FONT : COLOR_STD_BG, cur ? COLOR_STD_BG : COLOR_STD_FONT);
        x += (int) w + 16;
    }
}

static void pf_row(const FixerConfig* cfg, int page, int r, bool selected, u32 y, u32 retry_count, bool ref_file) {
    const PfRow* row = &page_rows[page][r];
    const bool* b = row_bool((FixerConfig*) cfg, page, r);
    char val[96], shown[104];
    if (b) snprintf(val, sizeof(val), "%s", *b ? STR_FIXER_ON : STR_FIXER_OFF);
    else if (row->action) snprintf(val, sizeof(val), "%s", STR_FIXER_PRESS_A);
    else row_value(cfg, page, r, retry_count, ref_file, val, sizeof(val));
    // a list shows its arrows when selected: LEFT/RIGHT go through its values
    snprintf(shown, sizeof(shown), (selected && !b && !row->action) ? "< %s >" : "%s", val);
    u32 bg = selected ? COLOR_DARKGREY : COLOR_STD_BG;
    if (selected) DrawRectangle(MAIN_SCREEN, 2, y - 2, SCREEN_WIDTH_MAIN - 4, pf_lh(), bg);
    DrawString(MAIN_SCREEN, *row->label, PF_X, y, selected ? COLOR_STD_FONT : COLOR_LIGHTGREY, bg);
    DrawString(MAIN_SCREEN, shown, SCREEN_WIDTH_MAIN - PF_X - GetDrawStringWidth(shown), y, COLOR_STD_FONT, bg);
}

static void pf_start_button(bool selected, u32 y) {
    const char* label = "START";
    const u32 h = pf_lh() + 8, x = (SCREEN_WIDTH_MAIN - PF_START_W) / 2;
    DrawRectangle(MAIN_SCREEN, x, y, PF_START_W, h, COLOR_BRIGHTGREEN);
    if (!selected) DrawRectangle(MAIN_SCREEN, x + 2, y + 2, PF_START_W - 4, h - 4, COLOR_STD_BG);
    DrawString(MAIN_SCREEN, label, x + (PF_START_W - GetDrawStringWidth(label)) / 2, y + 5,
        selected ? COLOR_STD_BG : COLOR_BRIGHTGREEN, selected ? COLOR_BRIGHTGREEN : COLOR_STD_BG);
}

static void draw_page(const char* pathstr, const FixerConfig* cfg, int page, int sel, u32 retry_count, bool ref_file) {
    const u32 lh = pf_lh();
    const int rows = n_rows(page);
    const bool on_start = (sel == rows);
    u32 y = lh + 6;
    ClearScreen(MAIN_SCREEN, COLOR_STD_BG);
    pf_tabs(page);
    DrawString(MAIN_SCREEN, pathstr, PF_X, y, COLOR_GREY, COLOR_STD_BG);
    y += lh + 6;
    for (int r = 0; r < rows; r++, y += lh) pf_row(cfg, page, r, sel == r, y, retry_count, ref_file);
    // the button and the keys stay in place on every page
    pf_start_button(on_start, SCREEN_HEIGHT - (3 * lh) - 14);
    DrawString(MAIN_SCREEN, on_start ? STR_FIXER_KEYS_START : page_rows[page][sel].action ? STR_FIXER_KEYS_ACTION :
        STR_FIXER_KEYS_CHANGE, PF_X, SCREEN_HEIGHT - (2 * lh) - 2, COLOR_STD_FONT, COLOR_STD_BG);
    DrawString(MAIN_SCREEN, STR_FIXER_KEYS_OTHER, PF_X, SCREEN_HEIGHT - lh - 2, COLOR_GREY, COLOR_STD_BG);
}

// Bytes of the first `runes` characters of p (UTF-8), cut at the last space
// when the text goes on; the whole room when there is no space.
static u32 pf_fit(const char* p, u32 runes) {
    u32 n = 0, space = 0;
    for (u32 r = 0; p[n] && (r < runes); r++) {
        if (p[n] == ' ') space = n;
        do n++; while ((p[n] & 0xC0) == 0x80);
    }
    return (p[n] && (p[n] != ' ') && space) ? space : n;
}

// One sentence of the plan, cut at spaces to fit the top screen.
static void pf_say(u32* y, const char* text) {
    const u32 lh = pf_lh();
    const u32 cols = (SCREEN_WIDTH_ALT - (2 * PF_X)) / GetFontWidth();
    char line[UTF_BUFFER_BYTESIZE(80)];
    bool first = true;
    for (const char* p = text; *p && (*y + lh <= SCREEN_HEIGHT); first = false) {
        u32 n = pf_fit(p, min(cols - 2, 78u));
        snprintf(line, sizeof(line), "%s%.*s", first ? "- " : "  ", (int) n, p);
        DrawString(ALT_SCREEN, line, PF_X, *y, COLOR_STD_FONT, COLOR_STD_BG);
        *y += lh;
        p += n;
        while (*p == ' ') p++;
    }
}

static void pf_plan(const FixerConfig* cfg, u32 retry_count, bool ref_file, u32* y) {
    char s[384];
    if (cfg->mode == FIXMODE_RETRY) snprintf(s, sizeof(s), STR_FIXER_PLAN_RETRY, retry_count);
    else snprintf(s, sizeof(s), "%s", (cfg->mode == FIXMODE_SCAN) ? STR_FIXER_PLAN_SCAN : STR_FIXER_PLAN_FULL);
    pf_say(y, s);
    if (cfg->mode != FIXMODE_SCAN) {
        if (!cfg->passes) snprintf(s, sizeof(s), STR_FIXER_PLAN_STABLE, FIX_STABLE_MAX_RETRIES);
        else if (cfg->passes > 1) snprintf(s, sizeof(s), STR_FIXER_PLAN_PASSES, cfg->passes);
        else snprintf(s, sizeof(s), "%s", STR_FIXER_PLAN_ONE_PASS);
        pf_say(y, s);
        snprintf(s, sizeof(s), STR_FIXER_PLAN_TRIES, cfg->retries_before_skip,
            cfg->autoskip ? STR_FIXER_PLAN_SKIPPED : STR_FIXER_PLAN_HOLD_Y);
        pf_say(y, s);
    }
    // the end before the rest: on a small screen the last lines may not fit
    if (cfg->on_end == FIXEND_LED) pf_say(y, STR_FIXER_PLAN_LED);
    else if (cfg->on_end == FIXEND_POWEROFF) pf_say(y, STR_FIXER_PLAN_POWEROFF);
    if (cfg->mode == FIXMODE_SCAN) return;
    pf_say(y, cfg->rescue ? STR_FIXER_PLAN_RESCUE : STR_FIXER_PLAN_NO_RESCUE);
    if (cfg->reference) pf_say(y, ref_file ? STR_FIXER_PLAN_REF : STR_FIXER_PLAN_REF_MISSING);
}

static void draw_help(const char* pathstr, const FixerConfig* cfg, int page, int sel, u32 retry_count, bool ref_file) {
    const u32 lh = pf_lh();
    const bool on_start = (sel == n_rows(page));
    char title[UTF_BUFFER_BYTESIZE(48)], pg[UTF_BUFFER_BYTESIZE(24)];
    u32 y = lh + 6;
    ClearScreen(ALT_SCREEN, COLOR_STD_BG);
    DrawRectangle(ALT_SCREEN, 0, 0, SCREEN_WIDTH_ALT, lh + 2, COLOR_STD_FONT);
    snprintf(title, sizeof(title), STR_FIXER_SETTINGS_TITLE, FIXER_VERSION);
    DrawString(ALT_SCREEN, title, PF_X, 2, COLOR_STD_BG, COLOR_STD_FONT);
    snprintf(pg, sizeof(pg), STR_FIXER_PAGE_N_OF_N, page + 1, PF_PAGES);
    DrawString(ALT_SCREEN, pg, SCREEN_WIDTH_ALT - PF_X - GetDrawStringWidth(pg), 2, COLOR_STD_BG, COLOR_STD_FONT);
    DrawString(ALT_SCREEN, pathstr, PF_X, y, COLOR_GREY, COLOR_STD_BG);
    y += lh + 8;
    DrawString(ALT_SCREEN, on_start ? "START" : *page_rows[page][sel].label, PF_X, y, COLOR_BRIGHTYELLOW, COLOR_STD_BG);
    y += lh;
    DrawString(ALT_SCREEN, on_start ? STR_FIXER_BEGIN_HELP : *page_rows[page][sel].help1, PF_X, y,
        COLOR_STD_FONT, COLOR_STD_BG);
    y += lh;
    if (!on_start) DrawString(ALT_SCREEN, *page_rows[page][sel].help2, PF_X, y, COLOR_STD_FONT, COLOR_STD_BG);
    y += lh + 8;
    DrawString(ALT_SCREEN, STR_FIXER_WHAT_WILL_HAPPEN, PF_X, y, COLOR_BRIGHTYELLOW, COLOR_STD_BG);
    y += lh;
    pf_plan(cfg, retry_count, ref_file, &y);
}

// UP/DOWN move through the rows, then the START button. A changes the row
// (or does its action, or starts on the button); START starts from anywhere.
bool FixerUI_Preflight(const char* path, FixerConfig* cfg, u32 retry_count) {
    char pathstr[UTF_BUFFER_BYTESIZE(48)];
    TruncateString(pathstr, path, 48, 8);
    int page = 0, sel = 0;
    bool ref_file = FixerRef_Exists(path), start = false;
    if ((cfg->mode == FIXMODE_RETRY) && !retry_count) cfg->mode = FIXMODE_FULL;
    while (true) {
        const int rows = n_rows(page);
        const bool on_start = (sel == rows);
        draw_page(pathstr, cfg, page, sel, retry_count, ref_file);
        draw_help(pathstr, cfg, page, sel, retry_count, ref_file);
        u32 pad = InputWait(0);
        if ((pad & BUTTON_START) || ((pad & BUTTON_A) && on_start)) { start = true; break; }
        else if (pad & BUTTON_UP) sel = (sel + rows) % (rows + 1);
        else if (pad & BUTTON_DOWN) sel = (sel + 1) % (rows + 1);
        else if (pad & (BUTTON_L1 | BUTTON_R1)) {
            page = (page + ((pad & BUTTON_R1) ? 1 : PF_PAGES - 1)) % PF_PAGES;
            sel = 0; // keeping the row number landed on a setting never looked at
        }
        else if (pad & BUTTON_B) break;
        else if (pad & BUTTON_X) FixerCfg_Defaults(cfg);
        else if (on_start) continue; // LEFT/RIGHT on the button change nothing
        else if ((pad & BUTTON_A) && page_rows[page][sel].action) {
            row_action(path, cfg, sel);
            ref_file = FixerRef_Exists(path);
        }
        else if (pad & (BUTTON_A | BUTTON_RIGHT)) row_change(cfg, page, sel, 1, retry_count);
        else if (pad & BUTTON_LEFT) row_change(cfg, page, sel, -1, retry_count);
    }
    ClearScreen(MAIN_SCREEN, COLOR_STD_BG);
    ClearScreen(ALT_SCREEN, COLOR_STD_BG);
    return start;
}
