#pragma once

#include <stddef.h>

/* Game name for a list entry whose name carries a title ID (PPSA01234,
   CUSA01234, a content ID, PPSA01234.xml...). 0 and a name, or -1. */
int title_name_for_entry(const char *child_path, const char *name, int is_dir,
                         long long mtime, char *out, size_t capacity);
