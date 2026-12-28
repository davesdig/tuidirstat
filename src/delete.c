#define _XOPEN_SOURCE 700

#include "delete.h"

#include <errno.h>
#include <ftw.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

static int remove_entry(const char *path, const struct stat *status, int type,
                        struct FTW *ftw)
{
    (void)status;
    (void)type;
    (void)ftw;
    return remove(path);
}

static void set_error(char *error, size_t error_size, int error_number)
{
    if (error != NULL && error_size > 0) {
        snprintf(error, error_size, "%s", strerror(error_number));
    }
}

int delete_path(const char *path, char *error, size_t error_size)
{
    if (error != NULL && error_size > 0) {
        error[0] = '\0';
    }
    if (path == NULL || path[0] == '\0') {
        if (error != NULL && error_size > 0) {
            snprintf(error, error_size, "path must not be empty");
        }
        return -1;
    }

    errno = 0;
    if (nftw(path, remove_entry, 16, FTW_DEPTH | FTW_PHYS | FTW_MOUNT) != 0) {
        int saved_errno = errno == 0 ? EIO : errno;
        set_error(error, error_size, saved_errno);
        return -1;
    }
    return 0;
}
