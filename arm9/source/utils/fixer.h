#pragma once

#include "common.h"

// Cartridge Fixer: re-reads a damaged 3DS cartridge (NCSD image, normally the
// GAMECART .3ds), refreshing it until every block matches its SHA-256 again.

#define FIXER_VERSION "2.2.1"

// FixerRun() results besides 0 (all good) and 1 (some blocks still bad).
#define FIXRES_CART_STOPPED  0xFFFFFFFFu  // cartridge stopped responding
#define FIXRES_ABORTED       0xFFFFFFFDu  // B pressed
#define FIXRES_FAILED        0xFFFFFFFCu  // not an NCSD image, out of memory, ...
#define FIXRES_REFERENCE     0xFFFFFFFBu  // reference mode on, reference unusable (message shown)

typedef enum {
    FIXMODE_FULL = 0,   // every block, fixing the bad ones
    FIXMODE_RETRY,      // only the blocks listed as bad by the previous pass
    FIXMODE_SCAN,       // every block read once, nothing fixed: lists all bad blocks
    FIXMODE_COUNT
} FixerMode;

static inline const char* FixerMode_Name(u32 mode) {
    return (mode == FIXMODE_RETRY) ? "retry bad blocks" : (mode == FIXMODE_SCAN) ? "scan only" : "full pass";
}

typedef enum {
    FIXEND_NOTHING = 0,
    FIXEND_LED,         // blink the notification LED until a button is pressed
    FIXEND_POWEROFF,    // write everything, then power off
    FIXEND_COUNT
} FixerEnd;

// Set from the pre-flight screen and remembered in FIXER_CFG_PATH.
typedef struct {
    u32 mode;                  // FixerMode
    u32 passes;                // passes in a row; 0 = until a pass changes nothing
    u32 on_end;                // FixerEnd
    bool rescue;               // build a rescue image from verified blocks
    bool autoskip;             // skip a bad block automatically at the retry limit
    bool log;                  // write the report (live, line by line)
    u32 retries_before_skip;   // re-reads before offering/auto-skipping a block
    u32 stuck_limit;           // identical failed reads before a block is unfixable
    u32 confirm_reads;         // good re-reads needed before a block counts as fixed
    bool refresh_every_read;   // send a refresh before every read, even healthy ones
    bool debug_log;            // detailed log for console tests
    bool reference;            // repair with gm9/out/<image name>.crh (see FixerRef_Make)
} FixerConfig;

#define FIXER_CFG_DEFAULT_RETRIES 500
#define FIXER_CFG_DEFAULT_STUCK    50
#define FIXER_CFG_DEFAULT_CONFIRM   5
#define FIXER_CFG_MAX_RETRIES      100000
#define FIXER_CFG_MAX_STUCK        10000
#define FIXER_CFG_MAX_CONFIRM      10
#define FIXER_CFG_MAX_PASSES       20

#define FIXER_CFG_PATH OUTPUT_PATH "/fixer.cfg"
#define FIXER_DIR      OUTPUT_PATH "/fixer"

void FixerCfg_Defaults(FixerConfig* cfg);
void FixerCfg_Load(FixerConfig* cfg);
void FixerCfg_Save(const FixerConfig* cfg);

// Block verdicts, also used as counter indices.
typedef enum {
    UR_OK = 0,          // right on the first read
    UR_FIXED,           // was bad, now reads right `confirm_reads` times in a row
    UR_RESCUED,         // read right at least once (data saved), but not stable yet
    UR_UNFIXABLE,       // same wrong data `stuck_limit` times in a row
    UR_SKIPPED,         // retry limit reached (autoskip or Y)
    UR_SHORT,           // block extends past the end of the image (bad size field)
    UR_UNREADABLE,      // transfer errors on every read
    UR_UNVERIFIABLE,    // its hash table entry could not be verified
    UR_SCAN_BAD,        // scan mode: wrong on its one read
    UR_ABORTED,
    UR_STOPPED,         // cartridge stopped responding
    UR_COUNT
} UnitResult;

typedef struct {
    u32 n[UR_COUNT];        // blocks per verdict
    u64 bytes_done;         // hashed bytes handled so far
    u64 bytes_total;        // estimate for this pass
    u32 transfer_errors;    // reads retried because of a time-out or a short transfer
    u32 cart_restarts;      // times the cartridge stalled and came back after a slot restart
    u32 near_misses;        // blocks right after a refresh, then wrong in a plain read
    u32 ok_listed;          // retry pass: listed blocks right at once (n[UR_OK] adds the hash tables read on top)
    u32 ok_around;          // retry pass: blocks next to listed ones, checked and right (also in n[UR_OK])
} FixerStats;

// Blocks still bad after a pass (what the next retry pass will look at).
static inline u32 FixerStats_Bad(const FixerStats* st) {
    return st->n[UR_RESCUED] + st->n[UR_UNFIXABLE] + st->n[UR_SKIPPED] + st->n[UR_SHORT] +
        st->n[UR_UNREADABLE] + st->n[UR_UNVERIFIABLE] + st->n[UR_SCAN_BAD];
}

extern FixerConfig fixer_cfg;

// Is there an interrupted pass for this image? Fills a one-line description.
bool FixerHasResume(const char* path, char* desc, u32 desc_size);
void FixerDropResume(const char* path);
// Bad blocks (or ranges) the last complete pass left for a retry pass.
u32 FixerRetryCount(const char* path);
// Runs the configured pass(es) and shows the summary. `resume` continues the
// interrupted pass instead (its own settings are used).
u32 FixerRun(const char* path, const FixerConfig* cfg, bool resume);

// Reference mode: gm9/out/<image name>.crh for the image at image_path.
void FixerRef_PathOf(const char* image_path, char* out, u32 out_size);
bool FixerRef_Exists(const char* image_path);
// Makes that file from src (.3ds/.cci/.cia/.crh of the same game and version,
// or image_path itself: a healthy cartridge). Shows its own messages.
bool FixerRef_Make(const char* image_path, const char* src_path);
