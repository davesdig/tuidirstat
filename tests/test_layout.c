#include "layout.h"

#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#define CHECK(condition)                                                        \
    do {                                                                        \
        if (!(condition)) {                                                     \
            fprintf(stderr, "CHECK failed at %s:%d: %s\n",                   \
                    __FILE__, __LINE__, #condition);                            \
            return 1;                                                           \
        }                                                                       \
    } while (0)

static int same_rect(Rect a, Rect b)
{
    return a.x == b.x && a.y == b.y && a.width == b.width && a.height == b.height;
}

static int is_empty(Rect rectangle)
{
    return rectangle.width == 0 || rectangle.height == 0;
}

static int inside(Rect rectangle, Rect bounds)
{
    int64_t right = (int64_t)rectangle.x + rectangle.width;
    int64_t bottom = (int64_t)rectangle.y + rectangle.height;
    int64_t bounds_right = (int64_t)bounds.x + bounds.width;
    int64_t bounds_bottom = (int64_t)bounds.y + bounds.height;

    return rectangle.width >= 0 && rectangle.height >= 0 &&
           rectangle.x >= bounds.x && rectangle.y >= bounds.y &&
           right <= bounds_right && bottom <= bounds_bottom;
}

static int overlaps(Rect a, Rect b)
{
    return (int64_t)a.x < (int64_t)b.x + b.width &&
           (int64_t)b.x < (int64_t)a.x + a.width &&
           (int64_t)a.y < (int64_t)b.y + b.height &&
           (int64_t)b.y < (int64_t)a.y + a.height;
}

static uint64_t area(Rect rectangle)
{
    return (uint64_t)rectangle.width * (uint64_t)rectangle.height;
}

static int check_geometry(const uint64_t *sizes,
                          size_t count,
                          Rect bounds,
                          const Rect *rectangles)
{
    uint64_t total_area = 0;
    uint64_t bounds_area = (uint64_t)bounds.width * (uint64_t)bounds.height;

    for (size_t i = 0; i < count; ++i) {
        if (!is_empty(rectangles[i])) {
            CHECK(inside(rectangles[i], bounds));
        }
        if (sizes[i] == 0) {
            CHECK(same_rect(rectangles[i], (Rect){0}));
        }
        if (!is_empty(rectangles[i])) {
            total_area += area(rectangles[i]);
        }
        for (size_t j = 0; j < i; ++j) {
            if (!is_empty(rectangles[i]) && !is_empty(rectangles[j])) {
                CHECK(!overlaps(rectangles[i], rectangles[j]));
            }
        }
    }
    CHECK(total_area <= bounds_area);
    return 0;
}

static uint32_t random_state = 0x12345678U;

static uint32_t next_random(void)
{
    random_state = random_state * 1664525U + 1013904223U;
    return random_state;
}

int main(void)
{
    Rect bounds = {10, 20, 100, 80};
    Rect rectangles[12];
    Rect sorted_rectangles[12];
    uint64_t equal[] = {1, 1, 1};
    uint64_t unsorted[] = {1, 3, 2};
    uint64_t sorted[] = {3, 2, 1};
    uint64_t with_zero[] = {0, 5, 0, 2};
    uint64_t tiny[] = {1, 1};
    uint64_t one[] = {42};

    CHECK(treemap_layout(NULL, 0, (Rect){0}, NULL) == 0);
    CHECK(treemap_layout(NULL, 1, bounds, rectangles) == -1);
    CHECK(treemap_layout(one, 1, bounds, NULL) == -1);
    CHECK(treemap_layout(one, 1, (Rect){0, 0, -1, 2}, rectangles) == -1);
    CHECK(treemap_layout(one, 1, (Rect){INT_MAX, 0, 1, 2}, rectangles) == -1);
    CHECK(treemap_layout(one, 1, (Rect){0, INT_MAX, 2, 1}, rectangles) == -1);

    CHECK(treemap_layout(equal, 3, bounds, rectangles) == 0);
    CHECK(check_geometry(equal, 3, bounds, rectangles) == 0);
    uint64_t covered = 0;
    for (size_t i = 0; i < 3; ++i) {
        CHECK(!is_empty(rectangles[i]));
        covered += area(rectangles[i]);
    }
    CHECK(covered == (uint64_t)bounds.width * (uint64_t)bounds.height);

    CHECK(treemap_layout(unsorted, 3, bounds, rectangles) == 0);
    CHECK(treemap_layout(sorted, 3, bounds, sorted_rectangles) == 0);
    CHECK(same_rect(rectangles[1], sorted_rectangles[0]));
    CHECK(same_rect(rectangles[2], sorted_rectangles[1]));
    CHECK(same_rect(rectangles[0], sorted_rectangles[2]));
    CHECK(check_geometry(unsorted, 3, bounds, rectangles) == 0);

    CHECK(treemap_layout(with_zero, 4, bounds, rectangles) == 0);
    CHECK(check_geometry(with_zero, 4, bounds, rectangles) == 0);
    CHECK(is_empty(rectangles[0]) && is_empty(rectangles[2]));

    CHECK(treemap_layout(tiny, 2, (Rect){0, 0, 1, 1}, rectangles) == 0);
    CHECK(check_geometry(tiny, 2, (Rect){0, 0, 1, 1}, rectangles) == 0);
    CHECK(treemap_layout(one, 1, (Rect){0, 0, 0, 10}, rectangles) == 0);
    CHECK(same_rect(rectangles[0], (Rect){0}));
    CHECK(treemap_layout(one, 1, (Rect){INT_MAX - 10, INT_MAX - 10, 10, 10}, rectangles) == 0);
    CHECK(inside(rectangles[0], (Rect){INT_MAX - 10, INT_MAX - 10, 10, 10}));

    for (int iteration = 0; iteration < 300; ++iteration) {
        size_t count = 1 + next_random() % 12;
        uint64_t sizes[12];
        Rect random_bounds = {
            -(int)(next_random() % 50),
            -(int)(next_random() % 40),
            1 + (int)(next_random() % 150),
            1 + (int)(next_random() % 100),
        };

        for (size_t i = 0; i < count; ++i) {
            sizes[i] = next_random() % 1001;
        }
        CHECK(treemap_layout(sizes, count, random_bounds, rectangles) == 0);
        CHECK(check_geometry(sizes, count, random_bounds, rectangles) == 0);
    }

    puts("layout tests passed");
    return 0;
}
