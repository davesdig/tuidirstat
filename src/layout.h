#ifndef TUIDIRSTAT_LAYOUT_H
#define TUIDIRSTAT_LAYOUT_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    int x;
    int y;
    int width;
    int height;
} Rect;

/* Lay out entries in descending size order, with input order breaking ties.
 * Zero-sized entries and entries that do not fit receive an empty rectangle.
 * The caller owns both arrays. Returns 0 on success and -1 for invalid
 * arguments or allocation failure. */
int treemap_layout(const uint64_t *sizes,
                   size_t count,
                   Rect bounds,
                   Rect *rectangles);

#endif
