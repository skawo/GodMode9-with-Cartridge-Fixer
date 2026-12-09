// Cartridge Fixer: the cartridge itself. After hours of re-reads a cartridge can
// stall and answer nothing more; taking it out and putting it back in brought it
// back. A restart does the same without hands: the slot's power is cut, then the
// cartridge is set up again as on insertion. (The PC bench has stand-ins.)

#include "fixer_int.h"
#include "fsdrive.h"
#include "protocol.h"
#include "vcart.h"

u32 FixCart_Id(const char* path) {
    return (DriveType(path) & DRV_CART) ? Cart_GetID() : 0;
}

u32 FixCart_Restart(void) {
    return InitVCartDrive();
}
