// Copyright 2014 Normmatt
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#pragma once

#include "common.h"

// Why data reads failed since the last CTR_TakeReadFlags().
#define CTR_RF_TIMEOUT  (1u << 0)
#define CTR_RF_SHORT    (1u << 1)

bool CTR_Refresh(void);
void CTR_ResetRefreshCount(void);
u32 CTR_GetRefreshCount(void);
u32 CTR_TakeReadFlags(void);
void CTR_CmdReadSectorSD(u8* aBuffer, u32 aSector);
bool CTR_CmdReadData(u32 sector, u32 length, u32 blocks, void* buffer);
void CTR_CmdReadHeader(void* buffer);
void CTR_CmdReadUniqueID(void* buffer);
u32 CTR_CmdGetSecureId(u32 rand1, u32 rand2);
void CTR_CmdSeed(u32 rand1, u32 rand2);
