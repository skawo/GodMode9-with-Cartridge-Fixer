// Cartridge Fixer: the pre-flight screen (three pages of settings).

#include "fixerui.h"

#include "ui.h"
#include "hid.h"
#include "fsutil.h"

#define PF_ROWS  6
#define PF_PAGES 3
#define PF_REF   2      // the Reference page
#define NO_BOOL  0xFFFF

typedef struct {
    const char* label;  // NULL: no such row on this page
    const char* help1;
    const char* help2;
    u16 bool_at;        // its checkbox in FixerConfig, else NO_BOOL
    bool action;        // A does it
} PfRow;

#define BOOL(f) offsetof(FixerConfig, f), false
#define LIST    NO_BOOL, false
#define ACTION  NO_BOOL, true

static const u32 retry_presets[] = { 100, 250, 500, 1000, 2500, 10000 };
static const char* retry_labels[] = { "Fast", "", "Default", "Patient", "Very patient", "Extreme" };
static const u32 stuck_presets[] = { 25, 50, 100, 200 };
static const char* stuck_labels[] = { "", "Default", "", "" };
static const u32 pass_presets[] = { 1, 2, 3, 5, 10, 0 };

static const char* page_names[PF_PAGES] = { "Pass", "Advanced", "Reference" };

static const PfRow page_rows[PF_PAGES][PF_ROWS] = { {
    { "Mode", "Full: every block. Retry: only the blocks", "the last pass left bad. Scan: list, no fixing.", LIST },
    { "Passes", "Passes in a row. Later passes only retry", "the bad blocks. 'Until stable': stop when no gain.", LIST },
    { "Rescue image", "Save every verified block to the SD card:", "a correct copy of the game builds up.", BOOL(rescue) },
    { "Autoskip bad blocks", "Skip a block automatically at the retry", "limit, else hold Y to skip it.", BOOL(autoskip) },
    { "Write report", "Write gm9/out/fixer/<game>/report_*.txt", "as it goes (kept if the battery dies).", BOOL(log) },
    { "When done", "Blink the notification LED until a button", "is pressed, or power the console off.", LIST },
}, {
    { "Retry limit", "Tries on a bad block before skipping it. Re-", "reading 2 of 8 sectors counts as a quarter.", LIST },
    { "Stuck limit", "Identical wrong reads before a block is", "declared unfixable.", LIST },
    { "Confirm reads", "Good plain re-reads (as the game reads) before", "a repaired block counts as fixed.", LIST },
    { "Refresh on every read", "Refresh before EVERY read, healthy blocks", "too. Much slower; last resort only.", BOOL(refresh_every_read) },
    { "Debug log", "Detailed log for tests: transfer errors,", "timings (debug_*.txt).", BOOL(debug_log) },
}, {
    { "Reference mode", "With a dump of this game (.3ds, .cia) or a .crh:", "only the wrong sectors are re-read, much faster.", LIST },
    { "Make it from a file", "A: pick a .3ds, .cci, .cia or .crh of this game.", "Same game and version: checked from its headers.", ACTION },
    { "Make it from this cartridge", "A: from a HEALTHY cartridge of this game only", "(Verify it first). A few minutes per GB.", ACTION },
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
static void preset_value(char* out, u32 size, u32 val, const u32* presets, const char** labels, int n) {
    int i = preset_index(presets, n, val);
    if (val != presets[i]) snprintf(out, size, "%lu (custom)", val);
    else snprintf(out, size, *labels[i] ? "%lu (%s)" : "%lu%s", val, labels[i]);
}

static u32 cycle(u32 v, u32 n, int dir) {
    return (v + n + (u32) dir) % n;
}

static u32 next_preset(const u32* presets, int n, u32 val, int dir) {
    return presets[cycle(preset_index(presets, n, val), n, dir)];
}

static void row_value(const FixerConfig* cfg, int page, int row, u32 retry_count, bool ref_file, char* out, u32 size) {
    static const char* modes[] = { "Full pass", "Retry bad blocks", "Scan only" };
    static const char* ends[] = { "Nothing", "Blink LED", "Power off" };
    *out = 0;
    if ((page == 0) && (row == 0)) {
        if (cfg->mode == FIXMODE_RETRY) snprintf(out, size, "%s (%lu)", modes[1], retry_count);
        else snprintf(out, size, "%s", modes[cfg->mode]);
    } else if ((page == 0) && (row == 1)) {
        if (cfg->passes) snprintf(out, size, "%lu", cfg->passes);
        else snprintf(out, size, "Until stable");
    } else if ((page == 0) && (row == 5)) snprintf(out, size, "%s", ends[cfg->on_end]);
    else if ((page == 1) && (row == 0))
        preset_value(out, size, cfg->retries_before_skip, retry_presets, retry_labels, countof(retry_presets));
    else if ((page == 1) && (row == 1))
        preset_value(out, size, cfg->stuck_limit, stuck_presets, stuck_labels, countof(stuck_presets));
    else if ((page == 1) && (row == 2)) snprintf(out, size, "%lu", cfg->confirm_reads);
    else if (page == PF_REF) snprintf(out, size, "%s%s", cfg->reference ? "On" : "Off", ref_file ? "" : " - no file yet");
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
    if ((row == 1) && !FileSelector(src, "Reference for this cartridge:\n.3ds, .cci, .cia or .crh", "0:/", "*", 0, true))
        return;
    if (!FixerRef_Make(path, (row == 1) ? src : path)) return;
    FixerRef_PathOf(path, ref, sizeof(ref));
    TruncateString(name, ref, 40, 8);
    cfg->reference = true;
    ShowPrompt(false, "Reference ready:\n%s\n \nReference mode is on.", name);
}

static void draw_page(const char* pathstr, const FixerConfig* cfg, int page, int sel, u32 retry_count, bool ref_file) {
    const u32 lh = GetFontHeight() + 4;
    const int x = 4;
    const PfRow* cur = &page_rows[page][sel];
    char buf[96], val[40], tabs[64];
    u32 y = 2, len = 0;
    ClearScreen(MAIN_SCREEN, COLOR_STD_BG);
    DrawString(MAIN_SCREEN, "FIX CARTRIDGE CORRUPTION - v" FIXER_VERSION, x, y, COLOR_STD_FONT, COLOR_STD_BG); y += lh;
    DrawString(MAIN_SCREEN, pathstr, x, y, COLOR_LIGHTGREY, COLOR_STD_BG); y += lh;
    for (int p = 0; p < PF_PAGES; p++)
        len += snprintf(tabs + len, sizeof(tabs) - len, (p == page) ? "[ %s ]  " : "%s  ", page_names[p]);
    DrawString(MAIN_SCREEN, tabs, x, y, COLOR_STD_FONT, COLOR_STD_BG); y += lh + 4;
    for (int r = 0; r < n_rows(page); r++) {
        const PfRow* row = &page_rows[page][r];
        const char* mark = (sel == r) ? "> " : "  ";
        const bool* b = row_bool((FixerConfig*) cfg, page, r);
        if (b) snprintf(buf, sizeof(buf), "%s[%c] %s", mark, *b ? 'x' : ' ', row->label);
        else if (row->action) snprintf(buf, sizeof(buf), "%s%s...", mark, row->label);
        else {
            row_value(cfg, page, r, retry_count, ref_file, val, sizeof(val));
            snprintf(buf, sizeof(buf), "%s%s < %s >", mark, row->label, val);
        }
        DrawString(MAIN_SCREEN, buf, x, y, (sel == r) ? COLOR_STD_FONT : COLOR_LIGHTGREY, COLOR_STD_BG);
        y += lh;
    }
    y = 2 + (3 * lh) + 4 + (PF_ROWS * lh) + 4; // help and keys stay in place on every page
    DrawRectangle(MAIN_SCREEN, 0, y, SCREEN_WIDTH_MAIN, 1, COLOR_DARKGREY); y += 3;
    DrawString(MAIN_SCREEN, cur->help1, x, y, COLOR_LIGHTGREY, COLOR_STD_BG); y += lh;
    DrawString(MAIN_SCREEN, cur->help2, x, y, COLOR_LIGHTGREY, COLOR_STD_BG); y += lh + 4;
    DrawString(MAIN_SCREEN, "UP/DOWN select  LEFT/RIGHT change  L/R page", x, y, COLOR_STD_FONT, COLOR_STD_BG); y += lh;
    DrawString(MAIN_SCREEN, cur->action ? "A do it  B cancel  X reset defaults" :
        "A start  B cancel  X reset defaults", x, y, COLOR_STD_FONT, COLOR_STD_BG);
}

bool FixerUI_Preflight(const char* path, FixerConfig* cfg, u32 retry_count) {
    char pathstr[UTF_BUFFER_BYTESIZE(48)];
    TruncateString(pathstr, path, 48, 8);
    int page = 0, sel = 0;
    if ((cfg->mode == FIXMODE_RETRY) && !retry_count) cfg->mode = FIXMODE_FULL;
    while (true) {
        draw_page(pathstr, cfg, page, sel, retry_count, (page == PF_REF) && FixerRef_Exists(path));
        u32 pad = InputWait(0);
        int rows = n_rows(page);
        if (pad & BUTTON_UP) sel = (sel + rows - 1) % rows;
        else if (pad & BUTTON_DOWN) sel = (sel + 1) % rows;
        else if (pad & (BUTTON_L1 | BUTTON_R1)) {
            page = (page + ((pad & BUTTON_R1) ? 1 : PF_PAGES - 1)) % PF_PAGES;
            sel = 0; // keeping the row number landed on a setting never looked at
        }
        else if (pad & (BUTTON_LEFT | BUTTON_RIGHT))
            row_change(cfg, page, sel, (pad & BUTTON_RIGHT) ? 1 : -1, retry_count);
        else if ((pad & BUTTON_A) && page_rows[page][sel].action) row_action(path, cfg, sel);
        else if (pad & BUTTON_A) break;
        else if (pad & BUTTON_B) { ClearScreen(MAIN_SCREEN, COLOR_STD_BG); return false; }
        else if (pad & BUTTON_X) FixerCfg_Defaults(cfg);
    }
    ClearScreen(MAIN_SCREEN, COLOR_STD_BG);
    return true;
}
