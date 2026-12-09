#pragma once

// Internals shared by the fixer modules.

#include "fixer.h"
#include "fs.h"
#include "ncch.h"
#include "ncsd.h"
#include "exefs.h"
#include "romfs.h"
#include "language.h"   // screen texts: STR_FIXER_* (the report files stay in English)

#define FIX_SECTOR            0x200u
#define FIX_PATH_MAX          192
#define FIX_NONE              0xFFFFFFFFu

// "Until stable": a pass repairing under 1 in FIX_STALL_SHARE of its blocks
// doubles the retry and stuck limits, up to these.
#define FIX_STABLE_MAX_PASSES   50
#define FIX_STABLE_MAX_RETRIES  10000
#define FIX_STABLE_MAX_STUCK    1000
#define FIX_STALL_SHARE         20
// At those limits it stops after this many passes in a row that gain nothing:
// the last blocks of a worn cartridge heal about once a pass, not every pass.
#define FIX_STABLE_IDLE_PASSES  5
// A retry pass also checks this many level-3 blocks on each side of a listed
// one: re-reading a block tens of thousands of times wears its neighbours
// (read disturb). Seen on a cartridge: 26 of 28 new bad blocks 1 to 16 blocks away.
#define FIX_NEIGHBOUR_BLOCKS    16

typedef enum {
    UK_EXTHDR = 0,
    UK_EXEFS_HDR,
    UK_ROMFS_HDR,
    UK_EXEFS_FILE,
    UK_L1,
    UK_L2,
    UK_L3,
    UK_NCCH,            // a whole partition whose header could not be used
    UK_COUNT
} UnitKind;

// One block with a known SHA-256: what the fixer reads, checks and repairs.
typedef struct {
    UnitKind kind;
    u32 part;           // NCSD partition
    u32 index;          // block number within its kind
    u64 off;            // absolute offset in the image
    u32 size;           // hashed size
    u32 ncch_rel;       // offset inside its NCCH, for decryption
    const u8* expected; // SHA-256
    bool ref_only;      // its hash table block is bad: the reference alone says right or wrong
} FixUnit;

typedef struct {
    u64 off;
    u64 size;
} FixRange;

typedef struct {
    FixRange* r;
    u32 n;
    u32 cap;
    u32 added;              // ranges given, before merging (blocks of a list)
} FixOffList;

typedef struct {
    FixerConfig cfg;
    u32 mode;               // FixerMode of this pass
    u32 pass_no, pass_total;
    char path[FIX_PATH_MAX];
    char dir[FIX_PATH_MAX];
    char stamp[24];         // YYYYMMDD_HHMMSS of this pass
    u64 media_id;
    u64 image_size;
    FIL file;

    // current partition
    u32 part;
    u64 ncch_off;
    NcchHeader ncch;
    ExeFsHeader exefs;      // verified copy once the ExeFS header block passed

    FixerStats st;
    bool aborted;
    bool cart_stopped;
    u32 cart_id;                // the cartridge's ID (0: an image file, never restarted)
    u32 restarts_in_row;        // slot restarts since the cartridge last read well for a while
    u32 restart_goods;          // good reads since the last restart
    u32 prev_bad, prev_unsaved; // the last pass: still bad, and of those not read right once (FIX_NONE: none)
    u32 idle_passes;            // "Until stable": passes in a row that gained nothing at the top limits
    u32 refresh_start;          // refresh count when this pass began
    u32 later_fixed;            // fixed by the passes after the first of this run (final summary)
    u32 later_first;            // the first of those passes (0: none yet)
    bool later_stopped;

    FixOffList retry;       // retry pass: ranges of the blocks to look at, neighbours included
    FixOffList retry_core;  // the listed blocks alone (progress, "right at once")
    // last level-3 blocks reported as unverifiable, merged into one report line
    u64 unver_off, unver_size;
    u32 unver_first, unver_count, unver_part;

    // resume point (partition, then ExeFS file / L3 block index)
    bool resuming;
    u32 resume_part;
    u32 resume_exefs;
    u32 resume_l3;
    u32 cur_exefs, cur_l3;  // progress, saved by checkpoints
    // what a resume checks again in the current partition (headers, hash tables):
    // left out of the saved counts so nothing is counted twice
    u32 redo_n[UR_COUNT];
    u64 redo_bytes;
    u64 t_checkpoint;
    u64 elapsed_before;     // seconds already spent before a resume

    bool rescue_on;
    bool rescue_open;       // file handle open (closed at every checkpoint)
    FIL rescue;
    u8* rescue_map;         // 1 bit per sector: written with trusted data
    u32 rescue_map_bytes;
    bool rescue_saved;      // the map on the SD card is the one in memory
    u8* weak_map;           // 1 bit per 4 KB: a level-3 block there read wrong once
    u32 weak_map_bytes;
    bool weak_dirty;

    bool ref_on;
    FIL ref_file;           // gm9/out/<image name>.crh
    u32 ref_hash_size, ref_table_off, ref_sectors;
    u8 ref_parts;           // bit i: the reference covers partition i
    u8 ref_decrypt;         // bit i: its hashes are of decrypted data, the cartridge's are not

    // RomFS file names of the current partition (for the report)
    u8* names;              // level-3 header + metadata, decrypted
    u32 names_size;
    u64 names_lv3_off;

    u64 t_start;

    // buffered output, flushed every few seconds, at checkpoints and at the end
    char* rep_buf;
    u32 rep_len;
    char* bad_buf;          // bad_new.txt lines
    u32 bad_len;
    char* dbg_buf;
    u32 dbg_len;
    u64 t_flush;
    u32 sd_errors;          // files that could not be written (full SD card?)
    bool bad_list_lost;     // a line of bad_new.txt could not be written: the list is incomplete
    char summary[256];      // the first pass of this run, for the final prompt (UTF-8)
    bool summed;            // the first pass is in summary
} FixCtx;

// fixerunit.c
UnitResult FixUnitRun(FixCtx* fx, const FixUnit* u, u8* out);
// `n` consecutive equal-sized blocks checked with one read; bad ones go through FixUnitRun.
void FixBatchRun(FixCtx* fx, UnitKind kind, u32 first, u32 n, u64 off, u32 rel,
                 u32 block_size, const u8* hashes, u8* out, const u8* parent_ok, u8* ok_out);
u32 FixReadPlain(FixCtx* fx, void* buf, u64 off, u32 size); // 0 on success
// Data as read (encrypted): does it hash to `expected` / its hash once decrypted. False: out of memory.
bool FixCheckBlock(FixCtx* fx, const u8* data, u32 rel, u32 size, UnitKind kind, const u8* expected);
bool FixHashBlock(FixCtx* fx, const u8* data, u32 rel, u32 size, UnitKind kind, u8* out);
void FixDecrypt(FixCtx* fx, void* buf, u32 rel, u32 size, UnitKind kind);
bool FixShouldStop(FixCtx* fx);
const char* FixKindName(UnitKind kind);
const char* FixResultName(UnitResult r);

// fixerfiles.c
void FixFiles_BeginPass(FixCtx* fx);
void FixFiles_EndPass(FixCtx* fx, bool completed);
void FixFiles_UnitDone(FixCtx* fx, const FixUnit* u, UnitResult r, const char* detail);
void FixFiles_Checkpoint(FixCtx* fx, bool force);
void FixFiles_Debug(FixCtx* fx, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
// A line of its own in the report (and the debug log).
void FixFiles_Note(FixCtx* fx, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
void FixFiles_DropResume(FixCtx* fx);
bool FixFiles_LoadResume(FixCtx* fx);
bool FixFiles_LoadRetryList(FixCtx* fx);
u32 FixFiles_History(FixCtx* fx, char* out, u32 out_size);
void FixFiles_MakeDir(FixCtx* fx, const char* path);
void FixFiles_PathOf(const FixCtx* fx, char* out, const char* name);
// Writes head + body as the whole file (an older, longer file is removed
// first: FatFs would keep its tail). Counts failures in fx->sd_errors (fx may be NULL).
bool FixFiles_Replace(FixCtx* fx, const char* path, const void* head, u32 head_len, const void* body, u32 body_len);
bool FixFiles_LoadBadNew(FixCtx* fx, FixOffList* list);
void FixFiles_Free(FixCtx* fx);
// rescue image
bool FixRescue_Open(FixCtx* fx);
void FixRescue_Write(FixCtx* fx, u64 off, const void* data, u32 size, bool trusted);
bool FixRescue_Has(FixCtx* fx, u64 off, u32 size);
bool FixRescue_Read(FixCtx* fx, u64 off, void* buf, u32 size); // trusted data only
// Whatever the image holds: for a sector never read right, its last read
bool FixRescue_ReadAny(FixCtx* fx, u64 off, void* buf, u32 size);
// Copies the trusted sectors among the `nsec` at `off` into buf; returns how many.
u32 FixRescue_Fill(FixCtx* fx, u64 off, u8* buf, u32 nsec);
bool FixRescue_CopyGaps(FixCtx* fx);  // false if stopped by B
void FixRescue_Close(FixCtx* fx);   // saves the map and closes the file (map kept)
void FixRescue_Free(FixCtx* fx);
// reference mode
bool FixRef_Open(FixCtx* fx);       // false: asked for but unusable (message shown)
void FixRef_Close(FixCtx* fx);
// The reference's hash of each of the `nsec` sectors at `off` (all known), else false.
bool FixRef_Hashes(FixCtx* fx, u64 off, u32 nsec, u8* out);
// Does a sector as read (`rel`: its offset in the NCCH) match the reference hash?
bool FixRef_SectorRight(FixCtx* fx, const u8* raw, u32 rel, UnitKind kind, const u8* want);
// The same for a sector already in the form the reference hashed (decrypted or not).
bool FixRef_PlainRight(const FixCtx* fx, const u8* sector, const u8* want);
// Are this partition's reference hashes of decrypted data (the cartridge's is encrypted)?
bool FixRef_Decrypts(const FixCtx* fx);
// weak blocks and the export for Luma's LayeredFS (fixerexport.c)
void FixWeak_Load(FixCtx* fx);
void FixWeak_Mark(FixCtx* fx, u64 off, u32 size);
void FixWeak_Save(FixCtx* fx);
void FixWeak_Free(FixCtx* fx);
// After a run: offers to copy the game files over weak blocks, verified in the
// rescue image, to /luma/titles/<id>/romfs. Uses fx->ncch (partition 0 then).
void FixExport_Offer(FixCtx* fx, const NcsdHeader* ncsd);
// fixercart.c: the cartridge itself (on the PC bench, stand-ins)
u32 FixCart_Id(const char* path);   // the cartridge's ID if `path` is on it, else 0
u32 FixCart_Restart(void);          // slot power cut, cartridge set up again: its ID (0: none)
// RomFS names
void FixNames_Load(FixCtx* fx, u64 lv3_off, u32 lv3_rel, u64 lv3_size, const u8* lvl2, u32 lv3_block_log);
void FixNames_Free(FixCtx* fx);
void FixNames_Describe(FixCtx* fx, u64 off, u32 size, char* out, u32 out_size);

// fixervote.c: bit voting over the wrong reads of a sector
#define FIX_VOTE_MAX_DOUBT  16      // doubtful bits a search can flip (2^16 candidates)
typedef struct FixVote FixVote;
typedef bool (*FixVoteCheck)(void* ctx, const u8* data);
FixVote* FixVote_New(void);         // free() it
u32 FixVote_Reads(const FixVote* v);
bool FixVote_Open(const FixVote* v); // there and not shut
void FixVote_Shut(FixVote* v);      // its reads stop counting, its vote is over
void FixVote_Add(FixVote* v, const u8* data);
u32 FixVote_Doubtful(const FixVote* v);
// `nsec` sectors (votes[s] NULL: sector kept as `out` holds it); true: `out` passed `check`
bool FixVote_Solve(FixVote* const* votes, u32 nsec, u32 max_doubt, FixVoteCheck check, void* ctx,
                   u8* out, u32* tried);

// settings as "key=value" lines (fixer.cfg, resume file, report header)
void FixerCfg_Parse(FixerConfig* cfg, char* text);
u32 FixerCfg_Format(const FixerConfig* cfg, char* out, u32 out_size);

// Sorted, non-overlapping ranges of the image (blocks to retry). A range may
// cover a whole region when a hash table above it was bad.
bool FixOff_Add(FixOffList* l, u64 off, u64 size);
bool FixOff_Has(const FixOffList* l, u64 off);
void FixOff_Sort(FixOffList* l);
void FixOff_Free(FixOffList* l);

static inline bool FixGood(UnitResult r) {
    return (r == UR_OK) || (r == UR_FIXED) || (r == UR_RESCUED);
}

// Progress of a block. A retry pass counts only the listed blocks: the hash
// tables it reads on top filled the bar at once. Only ExeFS files and level-3
// blocks have a resume point of their own; the rest is checked again (redo_bytes).
static inline void FixAddBytes(FixCtx* fx, UnitKind kind, u64 off, u32 size) {
    if ((fx->mode == FIXMODE_RETRY) && !FixOff_Has(&fx->retry_core, off)) return;
    fx->st.bytes_done += size;
    if ((kind != UK_EXEFS_FILE) && (kind != UK_L3)) fx->redo_bytes += size;
}
