#ifndef TUIDIRSTAT_DELETE_H
#define TUIDIRSTAT_DELETE_H

#include <stddef.h>

/* Recursively remove path without following symbolic links. Returns 0 on
 * success and -1 on failure, with a human-readable error when supplied. */
int delete_path(const char *path, char *error, size_t error_size);

#endif
