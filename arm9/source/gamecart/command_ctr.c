// Copyright 2014 Normmatt
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include "command_ctr.h"

#include "protocol_ctr.h"
#include "ui.h"

static int read_count = 0;

static int refresh_count = 0;
int refresh_call_every = 10000;
bool force_refresh = false;

static u32 read_flags = 0;

static bool CTR_CmdC5()
{
    static const u32 c5_cmd[4] = { 0xC5000000, 0x00000000, 0x00000000, 0x00000000 };
    return CTR_SendCommand(c5_cmd, 0, 1, 0x100002C, NULL);
}

void CTR_ResetRefreshCount()
{
    refresh_count = 0;
    read_count = 0;
}

u32 CTR_GetRefreshCount(void)
{
    return (u32) refresh_count;
}

u32 CTR_TakeReadFlags(void)
{
    u32 flags = read_flags;
    read_flags = 0;
    return flags;
}

bool CTR_Refresh()
{
    refresh_count++;
    if (!CTR_CmdC5()) return false;

    char tempstr[64];
    snprintf(tempstr, 64, "%d", refresh_count);
    DrawString(MAIN_SCREEN, "Refresh count:", 0, 0, COLOR_STD_FONT, COLOR_STD_BG);
    DrawString(MAIN_SCREEN, tempstr, 0, 10, COLOR_STD_FONT, COLOR_STD_BG);
    return true;
}

bool CTR_CmdReadData(u32 sector, u32 length, u32 blocks, void* buffer)
{
    // The fixer's UI shows the refresh count (throttled); drawing it here on
    // every refresh cost more than the read itself.
    if(read_count++ >= refresh_call_every || force_refresh)
    {
        refresh_count++;
        read_count = 0;
        if (!CTR_CmdC5()) return false;
    }

    const u32 read_cmd[4] = {
        (0xBF000000 | (u32)(sector >> 23)),
        (u32)((sector << 9) & 0xFFFFFFFF),
        0x00000000, 0x00000000
    };
    // A read the card ended early fails too: the tail of the buffer still holds
    // older data, which used to give a false "same wrong data" verdict.
    if (!CTR_SendCommand(read_cmd, length, blocks, 0x104822C, buffer)) // Clock divider 5 (13.4 MHz). Same as Process9.
        read_flags |= CTR_RF_TIMEOUT;
    else if (ctr_xfer_short) read_flags |= CTR_RF_SHORT;
    else return true;
    return false;
}

void CTR_CmdReadHeader(void* buffer)
{
    static const u32 readheader_cmd[4] = { 0x82000000, 0x00000000, 0x00000000, 0x00000000 };
    CTR_SendCommand(readheader_cmd, 0x200, 1, 0x704802C, buffer);
}

void CTR_CmdReadUniqueID(void* buffer)
{
    static const u32 readheader_cmd[4] = { 0xC6000000, 0x00000000, 0x00000000, 0x00000000 };
    CTR_SendCommand(readheader_cmd, 0x40, 1, 0x903002C, buffer);
}

u32 CTR_CmdGetSecureId(u32 rand1, u32 rand2)
{
    u32 id = 0;
    const u32 getid_cmd[4] = { 0xA2000000, 0x00000000, rand1, rand2 };
    CTR_SendCommand(getid_cmd, 0x4, 1, 0x701002C, &id);
    return id;
}

void CTR_CmdSeed(u32 rand1, u32 rand2)
{
    const u32 seed_cmd[4] = { 0x83000000, 0x00000000, rand1, rand2 };
    CTR_SendCommand(seed_cmd, 0, 1, 0x700822C, NULL);
}
