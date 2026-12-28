#ifndef TUIDIRSTAT_PICKER_H
#define TUIDIRSTAT_PICKER_H

#include <stddef.h>

#define PICKER_PATH_MAX 4096

/* Run the interactive root-directory picker. Returns 0 when a directory was
 * selected, 1 when the user cancelled, and -1 on a terminal or I/O error. */
int picker_run(char *selected_path, size_t selected_path_size,
               char *error, size_t error_size);

#endif
