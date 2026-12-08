#pragma once

#include "common.h"

// Cartridge fault injection for testing the fixer without a defective cartridge
// (FIXER_SIM=1 builds and the PC bench, set up by a file on the SD card: see
// fixersim.c). In normal builds every call below is a no-op.

#ifdef FIXER_SIM
void FixerSim_LoadConfig(void);
const char* FixerSim_Status(void);
// Called after every fixer read. `refreshed`: a refresh (0xC5) was sent right
// before it. May corrupt `buffer`, add CTR_RF_* flags, or return an error.
int FixerSim_FilterRead(int fr, void* buffer, u32 size, u64 abs_offset, bool refreshed, u32* flags);
#else
static inline void FixerSim_LoadConfig(void) {}
static inline int FixerSim_FilterRead(int fr, void* buffer, u32 size, u64 abs_offset, bool refreshed, u32* flags) {
    (void) buffer; (void) size; (void) abs_offset; (void) refreshed; (void) flags; return fr;
}
#endif
