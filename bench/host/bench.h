#pragma once

// PC bench: controls of the fake console (stubs.c), set by main.c.

#include "common.h"

#define BENCH_MAX_KEYS 64

typedef struct {
    const char* sd_root;        // host folder standing for the SD card ("0:/")
    const char* cart_path;      // path the fixer is given for the cartridge image
    const char* image_file;     // host file holding that image
    u64 abort_after_reads;      // B is pressed once this many cart reads happened (0: never)
    u64 abort_at_offset;        // B is pressed once a read covers this image offset (0: never)
    bool abort_pressed;
    u64 stop_after_reads;       // the cartridge stops answering after this many reads (0: never)
    u64 time_base_s;            // virtual clock start (seconds), keeps report names apart
    bool hold_y;                // Y held (skip the block in hand)
    const char* select_path;    // what the file picker answers (NULL: cancel)
    u32 keys[BENCH_MAX_KEYS];   // buttons returned by InputWait, in order (then A)
    u32 n_keys;
} BenchCfg;

typedef struct {
    u64 cart_reads;             // 0xBF commands
    u64 cart_refreshes;         // 0xC5 commands
    u64 cart_bytes;
    u32 timeouts;               // reads that hit the watchdog
    u64 virtual_ms;
    u32 prompts;
    u32 led_calls;
    u32 led_last_color;
    u32 poweroff;
    u64 sd_writes;              // fvx_write calls (each one an SD card command on a console)
    u32 text_overflows;         // strings drawn past the screen edge
    char text_overflow_example[160];
} BenchStats;

extern BenchCfg bench_cfg;
extern BenchStats bench_stats;
