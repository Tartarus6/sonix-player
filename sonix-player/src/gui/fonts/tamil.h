#ifndef TAMIL_H
#define TAMIL_H

#include <stddef.h>

// Tamil letters as the tamil face carries them.
//
// A Tamil consonant and the sign written on it are one letter to the eye: the
// sign may stand before the consonant, on both sides of it, or melt into it.
// The face has every such letter ready-made under a private-use code (see
// tools/gen_tamil_font.py), and this swaps the pairs for those codes.
//
// LVGL calls it on everything a widget is about to show, right after the
// Arabic letters are joined (lvgl-patches/). The result is for drawing only:
// never store it, search it or sort by it.

// Writes `text` to `out` with its Tamil letters swapped, and returns the
// length. The result is never longer than `text`, so `out` needs no more than
// strlen(text) + 1 bytes, and may be `text` itself. Everything that is not
// Tamil is copied byte for byte, and so is text that has been through here
// already.
size_t tamil_shape(const char *text, char *out);

#endif // TAMIL_H
