#include "layout.h"

#include <limits.h>
#include <math.h>
#include <stdlib.h>

typedef struct {
    uint64_t size;
    size_t index;
} LayoutItem;

static int compare_items(const void *left, const void *right)
{
    const LayoutItem *a = left;
    const LayoutItem *b = right;

    if (a->size != b->size) {
        return a->size < b->size ? 1 : -1;
    }
    if (a->index != b->index) {
        return a->index < b->index ? -1 : 1;
    }
    return 0;
}

static long double row_worst_aspect(const LayoutItem *items,
                                    size_t start,
                                    size_t end,
                                    long double row_size,
                                    long double remaining_size,
                                    Rect remaining,
                                    int column)
{
    long double thickness;
    long double worst = 0.0L;

    if (row_size <= 0.0L || remaining_size <= 0.0L) {
        return 0.0L;
    }
    if (column) {
        thickness = (long double)remaining.width * row_size / remaining_size;
    } else {
        thickness = (long double)remaining.height * row_size / remaining_size;
    }
    if (thickness <= 0.0L || !isfinite(thickness)) {
        return HUGE_VALL;
    }

    for (size_t i = start; i < end; ++i) {
        long double length;
        long double aspect;

        if (column) {
            length = (long double)remaining.height * items[i].size / row_size;
        } else {
            length = (long double)remaining.width * items[i].size / row_size;
        }
        if (length <= 0.0L || !isfinite(length)) {
            return HUGE_VALL;
        }
        aspect = thickness / length;
        if (!isfinite(aspect)) {
            return HUGE_VALL;
        }
        if (aspect < 1.0L) {
            aspect = 1.0L / aspect;
        }
        if (aspect > worst) {
            worst = aspect;
        }
    }
    return worst;
}

static int rounded_dimension(long double value, int maximum)
{
    int result;

    if (!isfinite(value) || value <= 0.0L) {
        return 0;
    }
    if (value >= (long double)maximum) {
        return maximum;
    }
    result = (int)floorl(value + 0.5L);
    if (result < 1) {
        result = 1;
    }
    if (result > maximum) {
        result = maximum;
    }
    return result;
}

static void place_row(const LayoutItem *items,
                      size_t start,
                      size_t end,
                      long double row_size,
                      long double remaining_size,
                      Rect *remaining,
                      int column,
                      Rect *rectangles)
{
    long double cumulative = 0.0L;
    int previous_offset = 0;
    int row_thickness = rounded_dimension(
        column ? (long double)remaining->width * row_size / remaining_size
               : (long double)remaining->height * row_size / remaining_size,
        column ? remaining->width : remaining->height);

    for (size_t i = start; i < end; ++i) {
        size_t index = items[i].index;
        int offset;
        int length;

        cumulative += items[i].size;
        if (column) {
            offset = rounded_dimension(
                (long double)remaining->height * cumulative / row_size,
                remaining->height);
            length = offset - previous_offset;
            rectangles[index] = (Rect){
                .x = remaining->x,
                .y = remaining->y + previous_offset,
                .width = row_thickness,
                .height = length,
            };
        } else {
            offset = rounded_dimension(
                (long double)remaining->width * cumulative / row_size,
                remaining->width);
            length = offset - previous_offset;
            rectangles[index] = (Rect){
                .x = remaining->x + previous_offset,
                .y = remaining->y,
                .width = length,
                .height = row_thickness,
            };
        }
        previous_offset = offset;
    }

    if (column) {
        remaining->x += row_thickness;
        remaining->width -= row_thickness;
    } else {
        remaining->y += row_thickness;
        remaining->height -= row_thickness;
    }
}

int treemap_layout(const uint64_t *sizes,
                   size_t count,
                   Rect bounds,
                   Rect *rectangles)
{
    LayoutItem *items = NULL;
    long double *remaining_sums = NULL;
    size_t item_count = 0;
    long double remaining_size = 0.0L;
    Rect remaining = bounds;
    size_t start = 0;
    int64_t right = (int64_t)bounds.x + bounds.width;
    int64_t bottom = (int64_t)bounds.y + bounds.height;

    if ((count > 0 && (sizes == NULL || rectangles == NULL)) ||
        bounds.width < 0 || bounds.height < 0 ||
        right > INT_MAX || bottom > INT_MAX) {
        return -1;
    }
    for (size_t i = 0; i < count; ++i) {
        rectangles[i] = (Rect){0};
    }

    if (bounds.width > 0 && bounds.height > 0) {
        if (count > SIZE_MAX / sizeof(*items)) {
            return -1;
        }
        items = malloc(count * sizeof(*items));
        if (items == NULL && count > 0) {
            return -1;
        }
        for (size_t i = 0; i < count; ++i) {
            if (sizes[i] > 0) {
                items[item_count].size = sizes[i];
                items[item_count].index = i;
                ++item_count;
            }
        }
    }
    if (item_count == 0) {
        free(items);
        return 0;
    }

    qsort(items, item_count, sizeof(*items), compare_items);
    if (item_count == SIZE_MAX || item_count + 1 > SIZE_MAX / sizeof(*remaining_sums)) {
        free(items);
        return -1;
    }
    remaining_sums = malloc((item_count + 1) * sizeof(*remaining_sums));
    if (remaining_sums == NULL) {
        free(items);
        return -1;
    }
    remaining_sums[item_count] = 0.0L;
    for (size_t i = item_count; i > 0; --i) {
        remaining_sums[i - 1] = remaining_sums[i] + items[i - 1].size;
        if (!isfinite(remaining_sums[i - 1])) {
            free(remaining_sums);
            free(items);
            return -1;
        }
    }

    while (start < item_count && remaining.width > 0 && remaining.height > 0) {
        size_t end = start + 1;
        int column = remaining.width >= remaining.height;
        long double row_size = items[start].size;
        remaining_size = remaining_sums[start];
        long double best = row_worst_aspect(items,
                                            start,
                                            end,
                                            row_size,
                                            remaining_size,
                                            remaining,
                                            column);

        while (end < item_count) {
            long double candidate_size = row_size + items[end].size;
            if (!isfinite(candidate_size)) {
                break;
            }
            long double candidate = row_worst_aspect(items,
                                                     start,
                                                     end + 1,
                                                     candidate_size,
                                                     remaining_size,
                                                     remaining,
                                                     column);
            if (candidate > best) {
                break;
            }
            row_size = candidate_size;
            best = candidate;
            ++end;
        }

        place_row(items,
                  start,
                  end,
                  row_size,
                  remaining_size,
                  &remaining,
                  column,
                  rectangles);
        start = end;
    }

    free(remaining_sums);
    free(items);
    return 0;
}
