#pragma once

// PC bench: the subset of GodMode9's ui.h the fixer uses. Drawing is checked
// (text past the screen edge is counted) but nothing is shown.

#include "common.h"
#include "colors.h"

#define TOP_SCREEN          ((u16*) (uintptr_t) 0x1000)
#define BOT_SCREEN          ((u16*) (uintptr_t) 0x2000)
#define SCREEN_HEIGHT       240
#define SCREEN_WIDTH_TOP    400
#define SCREEN_WIDTH_BOT    320
#define MAIN_SCREEN         TOP_SCREEN
#define ALT_SCREEN          BOT_SCREEN
#define SCREEN_WIDTH_MAIN   SCREEN_WIDTH_TOP
#define SCREEN_WIDTH_ALT    SCREEN_WIDTH_BOT

#define PRINTF_ARGS(n) __attribute__ ((format (printf, (n), (n) + 1)))
#define UTF_MAX_BYTES_PER_RUNE 4
#define UTF_BUFFER_BYTESIZE(rune_count) (((rune_count) + 1) * UTF_MAX_BYTES_PER_RUNE)

void ClearScreen(u16* screen, u32 color);
void DrawRectangle(u16* screen, int x, int y, u32 width, u32 height, u32 color);
void DrawString(u16* screen, const char* str, int x, int y, u32 color, u32 bgcolor);
u32 GetFontHeight(void);
u32 GetFontWidth(void);
void DrawCharacter(u16* screen, u32 character, int x, int y, u32 color, u32 bgcolor);
void TruncateString(char* dest, const char* orig, int nlength, int tpos);
bool ShowPrompt(bool ask, const char* format, ...) __attribute__((format(printf, 2, 3)));
bool ShowProgress(u64 current, u64 total, const char* opstr);
