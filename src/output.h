#ifndef TUIDIRSTAT_OUTPUT_H
#define TUIDIRSTAT_OUTPUT_H

#include "scan.h"

#include <stdio.h>

/* Write the immediate children of root as aligned text rows with a
 * dynamically sized size column, a fixed-width type column, and escaped names.
 * The input tree is not modified. */
int write_root_level_results(const Node *root, FILE *stream,
                             char *error, size_t error_size);
/* The options variant selects raw bytes or human-readable sizes. */
int write_root_level_results_with_options(const Node *root, FILE *stream,
                                          int human_readable,
                                          char *error, size_t error_size);

#endif
