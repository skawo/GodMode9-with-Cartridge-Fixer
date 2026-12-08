#pragma once

// PC bench: software SHA-256 in place of the 3DS SHA engine (crypto/sha.h).
#include "common.h"

#define SHA256_MODE 0

void sha_init(u32 mode);
void sha_update(const void* src, u32 size);
void sha_get(void* res);
