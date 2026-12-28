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
/* Write details-dialog-style blocks for the immediate children of root. */
int write_verbose_results(const Node *root, FILE *stream,
                          char *error, size_t error_size);
/* Write root as a JSON object. Depth 0 includes only root; depth 1 includes
 * its immediate children, and so on. Verbose adds details-dialog metadata. */
int write_json_results(const Node *root, FILE *stream, size_t depth,
                       int verbose, char *error, size_t error_size);
/* The options variant selects compact or indented JSON output. */
int write_json_results_with_options(const Node *root, FILE *stream, size_t depth,
                                    int verbose, int pretty,
                                    char *error, size_t error_size);

#endif
