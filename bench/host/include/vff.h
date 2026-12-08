#pragma once

// PC bench: stands in for GodMode9's FatFs wrapper (filesys/vff.h). Paths
// "0:/..." map to a host folder (the SD card); the cartridge image path maps
// to a host file read through the fake cartridge (bench/host/stubs.c).

#include "common.h"

typedef unsigned int UINT;
typedef unsigned char BYTE;
typedef char TCHAR;
typedef u64 FSIZE_t;

typedef enum {
    FR_OK = 0, FR_DISK_ERR, FR_INT_ERR, FR_NOT_READY, FR_NO_FILE, FR_NO_PATH,
    FR_INVALID_NAME, FR_DENIED, FR_EXIST, FR_INVALID_OBJECT
} FRESULT;

#define FA_READ          0x01
#define FA_WRITE         0x02
#define FA_OPEN_EXISTING 0x00
#define FA_CREATE_NEW    0x04
#define FA_CREATE_ALWAYS 0x08
#define FA_OPEN_ALWAYS   0x10
#define FA_OPEN_APPEND   0x30

typedef struct {
    struct { FSIZE_t objsize; } obj;
    int fd;
    bool cart;
    bool writable;
    FSIZE_t fptr;
} FIL;

typedef struct {
    FSIZE_t fsize;
} FILINFO;

#define fvx_size(fp) ((fp)->obj.objsize)
#define fvx_tell(fp) ((fp)->fptr)

FRESULT fvx_open(FIL* fp, const TCHAR* path, BYTE mode);
FRESULT fvx_read(FIL* fp, void* buff, UINT btr, UINT* br);
FRESULT fvx_write(FIL* fp, const void* buff, UINT btw, UINT* bw);
FRESULT fvx_close(FIL* fp);
FRESULT fvx_lseek(FIL* fp, FSIZE_t ofs);
FRESULT fvx_sync(FIL* fp);
FRESULT fvx_stat(const TCHAR* path, FILINFO* fno);
FRESULT fvx_rename(const TCHAR* path_old, const TCHAR* path_new);
FRESULT fvx_unlink(const TCHAR* path);
FRESULT fvx_qread(const TCHAR* path, void* buff, FSIZE_t ofs, UINT btr, UINT* br);
FRESULT fvx_qwrite(const TCHAR* path, const void* buff, FSIZE_t ofs, UINT btw, UINT* bw);
FSIZE_t fvx_qsize(const TCHAR* path);
FRESULT fvx_rmkdir(const TCHAR* path);
