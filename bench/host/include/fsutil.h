#pragma once

// PC bench: GodMode9's file picker (filesys/fsutil.h), answered by --select.
#include "common.h"

bool FileSelector(char* result, const char* text, const char* path, const char* pattern, u32 flags, bool new_style);
