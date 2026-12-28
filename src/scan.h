#ifndef TUIDIRSTAT_SCAN_H
#define TUIDIRSTAT_SCAN_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <time.h>

typedef enum {
    NODE_FILE,
    NODE_DIRECTORY,
    NODE_SYMLINK,
    NODE_OTHER,
    NODE_ERROR
} NodeType;

typedef struct Node {
    char *name;
    char *path;
    NodeType type;
    dev_t dev;
    ino_t ino;
    unsigned long filesystem_type;
    uint64_t total_size;
    time_t modification_time;
    int modification_time_valid;
    int scan_error;
    /* A descendant could not be read, or a size total overflowed. */
    int size_incomplete;
    struct Node *parent;
    struct Node **children;
    size_t child_count;
    size_t child_capacity;
} Node;

typedef enum {
    SORT_BY_SIZE,
    SORT_BY_NAME
} SortMode;

/* Scan path without following symbolic links encountered during traversal or
 * as the final path component. Intermediate symlinks in the caller-supplied
 * path are resolved by the operating system. The returned tree is owned by
 * the caller and must be released with node_free(). */
typedef void (*ScanProgressCallback)(size_t entries_scanned,
                                     size_t directories_scanned,
                                     void *user_data);
typedef void (*ScanProgressCallbackEx)(size_t entries_scanned,
                                       size_t directories_scanned,
                                       const char *current_directory,
                                       void *user_data);

typedef struct {
    /* Include virtual filesystem mount points instead of skipping them. */
    int include_virtual;
} ScanOptions;

Node *scan_directory(const char *path, char *error, size_t error_size);
/* Scan with periodic progress notifications. The callback is invoked initially,
 * periodically during traversal, and once more before returning. */
Node *scan_directory_with_progress(const char *path,
                                   char *error,
                                   size_t error_size,
                                   ScanProgressCallback callback,
                                   void *user_data);
/* Detailed progress variant. current_directory is valid for the duration of
 * the callback and identifies the directory currently being visited. */
Node *scan_directory_with_progress_ex(const char *path,
                                      char *error,
                                      size_t error_size,
                                      ScanProgressCallbackEx callback,
                                      void *user_data);
/* Options variants allow callers to include virtual filesystems with -a.
 * The existing entry points retain the default skipping behavior. */
Node *scan_directory_with_options(const char *path,
                                  const ScanOptions *options,
                                  char *error,
                                  size_t error_size);
Node *scan_directory_with_progress_options(const char *path,
                                           const ScanOptions *options,
                                           char *error,
                                           size_t error_size,
                                           ScanProgressCallback callback,
                                           void *user_data);
Node *scan_directory_with_progress_ex_options(const char *path,
                                              const ScanOptions *options,
                                              char *error,
                                              size_t error_size,
                                              ScanProgressCallbackEx callback,
                                              void *user_data);
void node_free(Node *node);
/* Shared metadata formatting used by the details dialog and text/JSON output. */
const char *node_type_label(const Node *node);
void node_modification_timestamp(const Node *node, char *buffer,
                                 size_t buffer_size);
void node_status_string(const Node *node, char *buffer, size_t buffer_size);
/* Sort a directory tree iteratively. Returns 0 on success and -1 on allocation
 * failure. */
int node_sort(Node *directory, SortMode mode);
void human_size(uint64_t bytes, char *buffer, size_t buffer_size);

#endif
