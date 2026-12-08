#pragma once

#include "common.h"
#include "fixer.h"

// Screens of the cartridge fixer. The engine only sets state; FixerUI_Tick()
// draws, at most every FIXERUI_REFRESH_MS and only what changed (drawing used
// to cost more than reading the cartridge).

// Pre-flight settings screen. `retry_count`: blocks listed by the last pass
// (0: no retry mode). Returns true to start, false if cancelled.
bool FixerUI_Preflight(const char* path, FixerConfig* cfg, u32 retry_count);

// The mode as the screens show it, in GodMode9's language (the files keep
// FixerMode_Name, in English).
const char* FixerMode_Label(u32 mode);

// Repair state of the block in hand (active = false: block view cleared).
typedef struct {
    bool active;
    bool captured;          // right data seen at least once
    u32 attempt;
    u32 retry_limit;
    u32 stuck, stuck_max;
    u32 unstable;           // sectors still wrong (or that change between reads)
    u32 confirm_left;
    const u8* bad;          // per sector, 1 while wrong (NULL: not known)
    u32 nsec;
    const char* status;
} FixerUiUnitState;

void FixerUI_Begin(void);
void FixerUI_End(void);
void FixerUI_SetConfig(const FixerConfig* cfg);
void FixerUI_SetPass(u32 pass_no, u32 pass_total, u32 mode);
void FixerUI_SetPart(u32 part);
void FixerUI_SetUnit(const char* kind, u32 index, u32 total);
void FixerUI_SetStats(const FixerStats* st);
void FixerUI_SetUnitState(const FixerUiUnitState* s);
// A step outside the pass proper (what = NULL: back to the pass), with its own
// progress bar and time left.
void FixerUI_SetStep(const char* what, u64 done, u64 total);
void FixerUI_Heartbeat(void);
void FixerUI_Tick(void);
u32  FixerUI_MaxTickMs(void);

// Text at twice the font size (ASCII only, clipped to the screen).
void FixerUI_DrawBig(u16* screen, const char* str, int x, int y, u32 color, u32 bgcolor);
