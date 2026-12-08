// PC bench: runs the real Cartridge Fixer (arm9/source/utils/fixer*.c) on an
// image file, with the fault injection of fixersim.c on top of a fake
// cartridge. See bench/README.md.
//
//   fixbench --sd DIR --image FILE [--path C:/NAME.3ds] [--cfg "k=v;k=v"]
//            [--resume] [--preflight] [--no-run] [--keys RIGHT,DOWN,A]
//            [--abort-after N] [--abort-at OFFSET] [--stop-after N] [--hold-y]
//            [--time-base SECONDS] [--select PATH] [--make-ref SRC]

#include "bench.h"
#include "fixer_int.h"
#include "fixerui.h"
#include "hid.h"

extern int bench_open_files;
u64 bench_virtual_ms(void);

static const struct { const char* name; u32 button; } key_names[] = {
    { "A", BUTTON_A }, { "B", BUTTON_B }, { "X", BUTTON_X }, { "Y", BUTTON_Y },
    { "L", BUTTON_L1 }, { "R", BUTTON_R1 }, { "UP", BUTTON_UP }, { "DOWN", BUTTON_DOWN },
    { "LEFT", BUTTON_LEFT }, { "RIGHT", BUTTON_RIGHT },
};

static bool parse_keys(char* list) {
    for (char* k = strtok(list, ","); k; k = strtok(NULL, ",")) {
        u32 i = 0;
        while ((i < countof(key_names)) && strcmp(k, key_names[i].name)) i++;
        if ((i == countof(key_names)) || (bench_cfg.n_keys >= BENCH_MAX_KEYS)) {
            fprintf(stderr, "unknown key or too many keys: %s\n", k);
            return false;
        }
        bench_cfg.keys[bench_cfg.n_keys++] = key_names[i].button;
    }
    return true;
}

static void apply_cfg(FixerConfig* cfg, const char* text) {
    char* buf = strdup(text);
    for (char* p = buf; *p; p++) if (*p == ';') *p = '\n';
    FixerCfg_Parse(cfg, buf);
    free(buf);
}

static void print_cfg(const char* title, const FixerConfig* cfg) {
    printf("%s: mode=%lu passes=%lu on_end=%lu rescue=%d autoskip=%d log=%d "
        "retries=%lu stuck=%lu confirm=%lu refresh=%d debug=%d reference=%d\n", title,
        cfg->mode, cfg->passes, cfg->on_end, cfg->rescue, cfg->autoskip, cfg->log,
        cfg->retries_before_skip, cfg->stuck_limit, cfg->confirm_reads, cfg->refresh_every_read,
        cfg->debug_log, cfg->reference);
}

int main(int argc, char** argv) {
    const char* cfg_text = NULL;
    const char* make_ref = NULL;
    bool resume = false, preflight = false, run = true;
    bench_cfg.cart_path = "C:/BENCH-CART.3ds";
    for (int i = 1; i < argc; i++) {
        const char* a = argv[i];
        const char* v = (i + 1 < argc) ? argv[i + 1] : NULL;
        if (!strcmp(a, "--resume")) resume = true;
        else if (!strcmp(a, "--preflight")) preflight = true;
        else if (!strcmp(a, "--no-run")) run = false;
        else if (!strcmp(a, "--hold-y")) bench_cfg.hold_y = true;
        else if (!v) { fprintf(stderr, "missing value after %s\n", a); return 2; }
        else if (!strcmp(a, "--sd")) bench_cfg.sd_root = argv[++i];
        else if (!strcmp(a, "--image")) bench_cfg.image_file = argv[++i];
        else if (!strcmp(a, "--path")) bench_cfg.cart_path = argv[++i];
        else if (!strcmp(a, "--cfg")) cfg_text = argv[++i];
        else if (!strcmp(a, "--abort-after")) bench_cfg.abort_after_reads = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(a, "--abort-at")) bench_cfg.abort_at_offset = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(a, "--stop-after")) bench_cfg.stop_after_reads = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(a, "--time-base")) bench_cfg.time_base_s = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(a, "--keys")) { if (!parse_keys(argv[++i])) return 2; }
        else if (!strcmp(a, "--select")) bench_cfg.select_path = argv[++i];
        else if (!strcmp(a, "--make-ref")) make_ref = argv[++i];
        else { fprintf(stderr, "unknown option %s\n", a); return 2; }
    }
    if (!bench_cfg.sd_root || !bench_cfg.image_file) {
        fprintf(stderr, "usage: fixbench --sd DIR --image FILE [options]\n");
        return 2;
    }

    FixerConfig cfg;
    FixerCfg_Load(&cfg);
    if (cfg_text) apply_cfg(&cfg, cfg_text);
    if (make_ref) printf("MAKE_REF %d\n", FixerRef_Make(bench_cfg.cart_path, make_ref));
    char desc[160] = { 0 };
    bool has_resume = FixerHasResume(bench_cfg.cart_path, desc, sizeof(desc));
    printf("RESUME_AVAILABLE %d %s\n", has_resume, has_resume ? desc : "");
    if (preflight) {
        u32 n = FixerRetryCount(bench_cfg.cart_path);
        bool go = FixerUI_Preflight(bench_cfg.cart_path, &cfg, n);
        printf("PREFLIGHT %s (retry list %lu)\n", go ? "start" : "cancel", n);
        if (!go) run = false;
    }
    print_cfg("CONFIG", &cfg);
    FixerCfg_Save(&cfg);

    u32 res = run ? FixerRun(bench_cfg.cart_path, &cfg, resume && has_resume) : 0;
    printf("RESULT %08lX\n", res);
    printf("STATS reads=%llu refreshes=%llu bytes=%llu virtual_ms=%llu timeouts=%lu prompts=%lu led=%lu "
        "led_color=%06lX poweroff=%lu sd_writes=%llu\n", bench_stats.cart_reads,
        bench_stats.cart_refreshes, bench_stats.cart_bytes, bench_virtual_ms(), bench_stats.timeouts,
        bench_stats.prompts, bench_stats.led_calls, bench_stats.led_last_color, bench_stats.poweroff,
        bench_stats.sd_writes);
    printf("TEXT_OVERFLOWS %lu %s\n", bench_stats.text_overflows, bench_stats.text_overflow_example);
    printf("MAX_TICK_MS %lu\n", FixerUI_MaxTickMs());
    printf("OPEN_FILES %d\n", bench_open_files);
    return 0;
}
