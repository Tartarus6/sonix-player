#ifndef LISTMATCH_H
#define LISTMATCH_H

#include <stdbool.h>
#include <stddef.h>

// Build Step 1 LIKE pattern: ordered tokens separated by % -> "%t1%t2%...%"
// Escapes % _ \ for SQL LIKE. Returns false if nothing usable.
bool listmatch_build_step1_like(const char *query, char *out, size_t out_size);

#endif
