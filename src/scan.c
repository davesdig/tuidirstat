#define _GNU_SOURCE

#include "scan.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/magic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <time.h>
#include <unistd.h>

#define SCAN_MAX_DEPTH 1024

#ifndef DEVTMPFS_MAGIC
#define DEVTMPFS_MAGIC 0x1373704
#endif
#ifndef MQUEUE_MAGIC
#define MQUEUE_MAGIC 0x19800202
#endif
#ifndef FUSE_CTL_SUPER_MAGIC
#define FUSE_CTL_SUPER_MAGIC 0x6174796c
#endif

typedef struct Ancestor {
    dev_t dev;
    ino_t ino;
    const struct Ancestor *parent;
} Ancestor;

typedef struct {
    char **items;
    size_t count;
    size_t capacity;
} NameList;

typedef struct {
    ScanProgressCallback callback;
    ScanProgressCallbackEx detailed_callback;
    void *user_data;
    const char *current_directory;
    int include_virtual;
    size_t entries;
    size_t directories;
    struct timespec last_update;
} ScanProgress;

static void set_error(char *error, size_t error_size, const char *message)
{
    if (error != NULL && error_size > 0) {
        snprintf(error, error_size, "%s", message);
    }
}

static void set_errno_error(char *error, size_t error_size, int error_number)
{
    if (error != NULL && error_size > 0) {
        snprintf(error, error_size, "%s", strerror(error_number));
    }
}

static int is_virtual_filesystem(unsigned long type)
{
    switch (type) {
    case PROC_SUPER_MAGIC:
    case SYSFS_MAGIC:
    case TMPFS_MAGIC:
    case DEVTMPFS_MAGIC:
    case CGROUP_SUPER_MAGIC:
    case CGROUP2_SUPER_MAGIC:
    case DEBUGFS_MAGIC:
    case TRACEFS_MAGIC:
    case SECURITYFS_MAGIC:
    case CONFIGFS_MAGIC:
    case PSTOREFS_MAGIC:
    case EFIVARFS_MAGIC:
    case BINFMTFS_MAGIC:
    case DEVPTS_SUPER_MAGIC:
    case FUTEXFS_SUPER_MAGIC:
    case NSFS_MAGIC:
    case BPF_FS_MAGIC:
    case RAMFS_MAGIC:
    case HUGETLBFS_MAGIC:
    case MQUEUE_MAGIC:
    case FUSE_CTL_SUPER_MAGIC:
    case BDEVFS_MAGIC:
    case PIPEFS_MAGIC:
    case SOCKFS_MAGIC:
    case ANON_INODE_FS_MAGIC:
        return 1;
    default:
        return 0;
    }
}

static int should_skip_virtual_directory(const ScanProgress *progress,
                                         const Node *parent,
                                         const struct stat *status,
                                         unsigned long filesystem_type)
{
    if (progress->include_virtual || !is_virtual_filesystem(filesystem_type)) {
        return 0;
    }
    if (parent == NULL) {
        /* An explicitly selected tmpfs root remains useful for ordinary /tmp
         * scans. Other virtual roots are skipped unless -a is supplied. */
        return filesystem_type != (unsigned long)TMPFS_MAGIC;
    }
    /* A mount point changes either the device or filesystem type. Directories
     * within an already accepted virtual root do not get skipped again. */
    return status->st_dev != parent->dev ||
           filesystem_type != parent->filesystem_type;
}

static void close_owned_lookup(int fd, int owned)
{
    if (owned && fd >= 0) {
        close(fd);
    }
}

static char *join_path(const char *directory, const char *name)
{
    size_t directory_length = strlen(directory);
    size_t name_length = strlen(name);
    int needs_separator = directory_length > 0 && directory[directory_length - 1] != '/';
    size_t length;
    char *result;

    if (directory_length > SIZE_MAX - 2 ||
        name_length > SIZE_MAX - directory_length - 2) {
        return NULL;
    }
    length = directory_length + (size_t)needs_separator + name_length + 1;
    result = malloc(length);
    if (result == NULL) {
        return NULL;
    }

    memcpy(result, directory, directory_length);
    if (needs_separator) {
        result[directory_length] = '/';
    }
    memcpy(result + directory_length + (size_t)needs_separator, name, name_length + 1);
    return result;
}

static Node *new_node(const char *path, const char *name, Node *parent)
{
    Node *node = calloc(1, sizeof(*node));
    if (node == NULL) {
        return NULL;
    }

    node->name = strdup(name);
    node->path = strdup(path);
    if (node->name == NULL || node->path == NULL) {
        free(node->name);
        free(node->path);
        free(node);
        return NULL;
    }
    node->parent = parent;
    return node;
}

static int add_child(Node *directory, Node *child)
{
    Node **children;
    size_t capacity;

    if (directory->child_count == directory->child_capacity) {
        capacity = directory->child_capacity == 0 ? 8 : directory->child_capacity * 2;
        if (capacity < directory->child_capacity || capacity > SIZE_MAX / sizeof(*children)) {
            return -1;
        }
        children = realloc(directory->children, capacity * sizeof(*children));
        if (children == NULL) {
            return -1;
        }
        directory->children = children;
        directory->child_capacity = capacity;
    }
    directory->children[directory->child_count++] = child;
    return 0;
}

static void add_size(Node *directory, uint64_t size)
{
    if (UINT64_MAX - directory->total_size < size) {
        directory->total_size = UINT64_MAX;
        directory->size_incomplete = 1;
    } else {
        directory->total_size += size;
    }
}

static void mark_scan_error(Node *node, int error_number)
{
    node->scan_error = error_number;
    node->size_incomplete = 1;
}

static int64_t progress_milliseconds(const struct timespec *time_value)
{
    return (int64_t)time_value->tv_sec * 1000 + time_value->tv_nsec / 1000000;
}

static void progress_emit(ScanProgress *progress)
{
    struct timespec now;

    if (progress == NULL ||
        (progress->callback == NULL && progress->detailed_callback == NULL)) {
        return;
    }
    if (progress->detailed_callback != NULL) {
        progress->detailed_callback(progress->entries,
                                    progress->directories,
                                    progress->current_directory,
                                    progress->user_data);
    } else {
        progress->callback(progress->entries, progress->directories, progress->user_data);
    }
    if (clock_gettime(CLOCK_MONOTONIC, &now) == 0) {
        progress->last_update = now;
    }
}

static void progress_visit(ScanProgress *progress, int is_directory,
                           const char *current_directory)
{
    struct timespec now;

    if (progress == NULL) {
        return;
    }
    progress->current_directory = current_directory;
    ++progress->entries;
    if (is_directory) {
        ++progress->directories;
    }
    if (progress->callback == NULL && progress->detailed_callback == NULL) {
        return;
    }
    /* Detailed directory updates use the same 100 ms cadence as count updates.
     * Do not force a redraw for every directory transition. */
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
        if (progress->entries % 64 == 0) {
            progress_emit(progress);
        }
        return;
    }
    if (progress_milliseconds(&now) - progress_milliseconds(&progress->last_update) >= 100) {
        progress_emit(progress);
    }
}

static void name_list_free(NameList *list)
{
    for (size_t i = 0; i < list->count; ++i) {
        free(list->items[i]);
    }
    free(list->items);
    list->items = NULL;
    list->count = 0;
    list->capacity = 0;
}

static int name_list_add(NameList *list, const char *name)
{
    char *copy = strdup(name);

    if (copy == NULL) {
        return -1;
    }
    if (list->count == list->capacity) {
        size_t capacity = list->capacity == 0 ? 8 : list->capacity * 2;
        char **items;

        if (capacity < list->capacity || capacity > SIZE_MAX / sizeof(*items)) {
            free(copy);
            return -1;
        }
        items = realloc(list->items, capacity * sizeof(*items));
        if (items == NULL) {
            free(copy);
            return -1;
        }
        list->items = items;
        list->capacity = capacity;
    }
    list->items[list->count++] = copy;
    return 0;
}

/* Open a directory by walking root-relative components without following any
 * symbolic link. The final identity check detects replacement of the expected
 * parent while the path is being resolved. Only a constant number of
 * descriptors is needed; no ancestor DIR stream remains open during recursion. */
static int open_directory_relative(int root_fd,
                                   const char *relative_path,
                                   const Ancestor *expected)
{
    int current_fd = openat(root_fd, ".",
                            O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    struct stat status;

    if (current_fd < 0) {
        return -1;
    }
    if (relative_path[0] != '\0') {
        char *copy = strdup(relative_path);
        char *save = NULL;
        char *component;

        if (copy == NULL) {
            int saved_errno = errno;
            close(current_fd);
            errno = saved_errno;
            return -1;
        }
        component = strtok_r(copy, "/", &save);
        while (component != NULL) {
            int next_fd = openat(current_fd, component,
                                 O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (next_fd < 0) {
                int saved_errno = errno;
                close(current_fd);
                free(copy);
                errno = saved_errno;
                return -1;
            }
            close(current_fd);
            current_fd = next_fd;
            component = strtok_r(NULL, "/", &save);
        }
        free(copy);
    }

    if (fstat(current_fd, &status) != 0) {
        int saved_errno = errno;
        close(current_fd);
        errno = saved_errno;
        return -1;
    }
    if (expected == NULL) {
        close(current_fd);
        errno = EINVAL;
        return -1;
    }
    if (!S_ISDIR(status.st_mode) || status.st_dev != expected->dev ||
        status.st_ino != expected->ino) {
        close(current_fd);
        errno = ESTALE;
        return -1;
    }
    return current_fd;
}

static Node *scan_node(const char *path,
                       const char *name,
                       int root_fd,
                       const char *relative_path,
                       int lookup_fd,
                       const char *lookup_name,
                       int owns_lookup_fd,
                       Node *parent,
                       const Ancestor *ancestors,
                       size_t depth,
                       ScanProgress *progress,
                       char *error,
                       size_t error_size,
                       int *fatal_error,
                       int *skipped)
{
    struct stat status;
    Node *node = new_node(path, name, parent);

    if (skipped != NULL) {
        *skipped = 0;
    }
    if (node == NULL) {
        close_owned_lookup(lookup_fd, owns_lookup_fd);
        set_error(error, error_size, "out of memory");
        *fatal_error = 1;
        return NULL;
    }
    node->type = NODE_ERROR;

    if (fstatat(lookup_fd, lookup_name, &status, AT_SYMLINK_NOFOLLOW) != 0) {
        int saved_errno = errno;
        progress_visit(progress, 0, parent != NULL ? parent->path : path);
        close_owned_lookup(lookup_fd, owns_lookup_fd);
        mark_scan_error(node, saved_errno);
        return node;
    }
    node->dev = status.st_dev;
    node->ino = status.st_ino;
    node->modification_time = status.st_mtime;
    node->modification_time_valid = 1;

    if (!S_ISDIR(status.st_mode)) {
        progress_visit(progress, 0, parent != NULL ? parent->path : path);
        close_owned_lookup(lookup_fd, owns_lookup_fd);
        if (S_ISREG(status.st_mode)) {
            node->type = NODE_FILE;
        } else if (S_ISLNK(status.st_mode)) {
            node->type = NODE_SYMLINK;
        } else {
            node->type = NODE_OTHER;
        }
        /* Apparent sizes include the link's own length, but never its target. */
        if (status.st_size > 0) {
            node->total_size = (uint64_t)status.st_size;
        }
        return node;
    }

    node->type = NODE_DIRECTORY;
    if (depth >= SCAN_MAX_DEPTH) {
        progress_visit(progress, 1, path);
        close_owned_lookup(lookup_fd, owns_lookup_fd);
        mark_scan_error(node, ENAMETOOLONG);
        return node;
    }

    int directory_fd = openat(lookup_fd, lookup_name,
                              O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (directory_fd < 0) {
        int saved_errno = errno;
        progress_visit(progress, 1, path);
        close_owned_lookup(lookup_fd, owns_lookup_fd);
        mark_scan_error(node, saved_errno);
        return node;
    }

    struct stat opened_status;
    if (fstat(directory_fd, &opened_status) != 0) {
        int saved_errno = errno;
        progress_visit(progress, 1, path);
        close(directory_fd);
        close_owned_lookup(lookup_fd, owns_lookup_fd);
        mark_scan_error(node, saved_errno);
        return node;
    }
    if (opened_status.st_dev != status.st_dev || opened_status.st_ino != status.st_ino) {
        progress_visit(progress, 1, path);
        close(directory_fd);
        close_owned_lookup(lookup_fd, owns_lookup_fd);
        mark_scan_error(node, ESTALE);
        return node;
    }
    node->dev = opened_status.st_dev;
    node->ino = opened_status.st_ino;

    {
        struct statfs filesystem_status;

        if (fstatfs(directory_fd, &filesystem_status) == 0) {
            unsigned long filesystem_type = (unsigned long)filesystem_status.f_type;

            node->filesystem_type = filesystem_type;
            if (should_skip_virtual_directory(progress, parent, &status,
                                              filesystem_type)) {
                close(directory_fd);
                close_owned_lookup(lookup_fd, owns_lookup_fd);
                if (parent == NULL) {
                    set_error(error, error_size,
                              "virtual filesystem skipped; use -a to include");
                }
                if (skipped != NULL) {
                    *skipped = 1;
                }
                node_free(node);
                return NULL;
            }
        }
    }
    progress_visit(progress, 1, path);

    for (const Ancestor *ancestor = ancestors; ancestor != NULL; ancestor = ancestor->parent) {
        if (ancestor->dev == opened_status.st_dev && ancestor->ino == opened_status.st_ino) {
            close(directory_fd);
            close_owned_lookup(lookup_fd, owns_lookup_fd);
            mark_scan_error(node, ELOOP);
            return node;
        }
    }

    /* The temporary parent descriptor is no longer needed. The root descriptor
     * remains open for root-relative reopening of subsequent children. */
    close_owned_lookup(lookup_fd, owns_lookup_fd);

    Ancestor current = {
        .dev = opened_status.st_dev,
        .ino = opened_status.st_ino,
        .parent = ancestors,
    };
    DIR *directory = fdopendir(directory_fd);
    if (directory == NULL) {
        int saved_errno = errno;
        close(directory_fd);
        mark_scan_error(node, saved_errno);
        return node;
    }

    NameList names = {0};
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(directory);
        if (entry == NULL) {
            if (errno != 0) {
                mark_scan_error(node, errno);
            }
            break;
        }
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
            continue;
        }
        if (name_list_add(&names, entry->d_name) != 0) {
            set_error(error, error_size, "out of memory");
            *fatal_error = 1;
            closedir(directory);
            name_list_free(&names);
            node_free(node);
            return NULL;
        }
    }
    if (closedir(directory) != 0) {
        mark_scan_error(node, errno);
    }

    for (size_t i = 0; i < names.count; ++i) {
        int parent_fd = open_directory_relative(root_fd, relative_path, &current);
        if (parent_fd < 0) {
            int saved_errno = errno;
            if (node->scan_error == 0) {
                mark_scan_error(node, saved_errno);
            } else {
                node->size_incomplete = 1;
            }
            break;
        }

        char *child_path = join_path(path, names.items[i]);
        char *child_relative = join_path(relative_path, names.items[i]);
        if (child_path == NULL || child_relative == NULL) {
            close(parent_fd);
            free(child_path);
            free(child_relative);
            set_error(error, error_size, "out of memory");
            *fatal_error = 1;
            name_list_free(&names);
            node_free(node);
            return NULL;
        }

        int child_skipped = 0;
        Node *child = scan_node(child_path,
                                names.items[i],
                                root_fd,
                                child_relative,
                                parent_fd,
                                names.items[i],
                                1,
                                node,
                                &current,
                                depth + 1,
                                progress,
                                error,
                                error_size,
                                fatal_error,
                                &child_skipped);
        free(child_path);
        free(child_relative);
        /* scan_node() owns and closes parent_fd on every return path. */
        if (child == NULL) {
            if (child_skipped) {
                continue;
            }
            name_list_free(&names);
            node_free(node);
            return NULL;
        }
        if (add_child(node, child) != 0) {
            set_error(error, error_size, "out of memory");
            *fatal_error = 1;
            node_free(child);
            name_list_free(&names);
            node_free(node);
            return NULL;
        }
        add_size(node, child->total_size);
        if (child->scan_error != 0 || child->size_incomplete) {
            node->size_incomplete = 1;
        }
    }
    name_list_free(&names);
    return node;
}

static Node *scan_directory_impl(const char *path,
                                 char *error,
                                 size_t error_size,
                                 ScanProgress *progress)
{
    int fatal_error = 0;
    if (error != NULL && error_size > 0) {
        error[0] = '\0';
    }
    if (path == NULL || path[0] == '\0') {
        set_error(error, error_size, "path must not be empty");
        return NULL;
    }

    char *normalized_path = strdup(path);
    if (normalized_path == NULL) {
        set_error(error, error_size, "out of memory");
        return NULL;
    }
    size_t path_length = strlen(normalized_path);
    while (path_length > 1 && normalized_path[path_length - 1] == '/') {
        normalized_path[--path_length] = '\0';
    }

    struct stat root_status;
    if (fstatat(AT_FDCWD, normalized_path, &root_status, AT_SYMLINK_NOFOLLOW) != 0) {
        int saved_errno = errno;
        free(normalized_path);
        set_errno_error(error, error_size, saved_errno);
        return NULL;
    }
    if (!S_ISDIR(root_status.st_mode)) {
        free(normalized_path);
        set_error(error, error_size, "path is not a directory");
        return NULL;
    }

    int root_fd = open(normalized_path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (root_fd < 0) {
        int saved_errno = errno;
        free(normalized_path);
        set_errno_error(error, error_size, saved_errno);
        return NULL;
    }
    struct stat opened_root;
    if (fstat(root_fd, &opened_root) != 0) {
        int saved_errno = errno;
        close(root_fd);
        free(normalized_path);
        set_errno_error(error, error_size, saved_errno);
        return NULL;
    }
    if (opened_root.st_dev != root_status.st_dev || opened_root.st_ino != root_status.st_ino) {
        close(root_fd);
        free(normalized_path);
        set_errno_error(error, error_size, ESTALE);
        return NULL;
    }

    Node *root = scan_node(normalized_path,
                           "",
                           root_fd,
                           "",
                           root_fd,
                           ".",
                           0,
                           NULL,
                           NULL,
                           0,
                           progress,
                           error,
                           error_size,
                           &fatal_error,
                           NULL);
    close(root_fd);
    free(normalized_path);
    if (root == NULL) {
        return NULL;
    }
    if (root->scan_error != 0 || root->type != NODE_DIRECTORY) {
        if (root->scan_error != 0) {
            set_errno_error(error, error_size, root->scan_error);
        } else {
            set_error(error, error_size, "path is not a directory");
        }
        node_free(root);
        return NULL;
    }
    if (node_sort(root, SORT_BY_SIZE) != 0) {
        set_error(error, error_size, "out of memory");
        node_free(root);
        return NULL;
    }
    return root;
}

static Node *scan_directory_with_callbacks(const char *path,
                                           const ScanOptions *options,
                                           char *error,
                                           size_t error_size,
                                           ScanProgressCallback callback,
                                           ScanProgressCallbackEx detailed_callback,
                                           void *user_data)
{
    ScanProgress progress;
    Node *root;

    memset(&progress, 0, sizeof(progress));
    progress.callback = callback;
    progress.detailed_callback = detailed_callback;
    progress.user_data = user_data;
    progress.include_virtual = options != NULL && options->include_virtual;
    progress.current_directory = path;
    progress_emit(&progress);
    root = scan_directory_impl(path, error, error_size, &progress);
    /* The scanner owns its normalized path and node paths. Use the caller's
     * path for the final notification so the detailed path is always valid. */
    progress.current_directory = path;
    progress_emit(&progress);
    return root;
}

Node *scan_directory_with_progress(const char *path,
                                   char *error,
                                   size_t error_size,
                                   ScanProgressCallback callback,
                                   void *user_data)
{
    return scan_directory_with_callbacks(path, NULL, error, error_size,
                                         callback, NULL, user_data);
}

Node *scan_directory_with_progress_ex(const char *path,
                                      char *error,
                                      size_t error_size,
                                      ScanProgressCallbackEx callback,
                                      void *user_data)
{
    return scan_directory_with_callbacks(path, NULL, error, error_size,
                                         NULL, callback, user_data);
}

Node *scan_directory_with_progress_options(const char *path,
                                           const ScanOptions *options,
                                           char *error,
                                           size_t error_size,
                                           ScanProgressCallback callback,
                                           void *user_data)
{
    return scan_directory_with_callbacks(path, options, error, error_size,
                                         callback, NULL, user_data);
}

Node *scan_directory_with_progress_ex_options(const char *path,
                                              const ScanOptions *options,
                                              char *error,
                                              size_t error_size,
                                              ScanProgressCallbackEx callback,
                                              void *user_data)
{
    return scan_directory_with_callbacks(path, options, error, error_size,
                                         NULL, callback, user_data);
}

Node *scan_directory_with_options(const char *path,
                                  const ScanOptions *options,
                                  char *error,
                                  size_t error_size)
{
    return scan_directory_with_progress_options(path, options, error, error_size,
                                                NULL, NULL);
}

Node *scan_directory(const char *path, char *error, size_t error_size)
{
    return scan_directory_with_progress(path, error, error_size, NULL, NULL);
}

void node_free(Node *node)
{
    Node *root = node;
    Node *current = node;

    /* Prune leaves iteratively. We always descend through the last child, so
     * removing that child from its parent needs no auxiliary stack. */
    while (current != NULL) {
        if (current->child_count > 0) {
            current = current->children[current->child_count - 1];
            continue;
        }

        Node *parent = current->parent;
        int is_root = current == root;
        if (!is_root && parent != NULL) {
            parent->child_count--;
        }
        free(current->children);
        free(current->name);
        free(current->path);
        free(current);
        if (is_root) {
            break;
        }
        current = parent;
    }
}

static int compare_nodes(const void *left, const void *right, void *argument)
{
    const Node *a = *(Node *const *)left;
    const Node *b = *(Node *const *)right;
    SortMode mode = *(SortMode *)argument;

    if (mode == SORT_BY_SIZE && a->total_size != b->total_size) {
        return a->total_size < b->total_size ? 1 : -1;
    }
    return strcmp(a->name, b->name);
}

typedef struct {
    Node *directory;
    size_t next_child;
} SortFrame;

int node_sort(Node *directory, SortMode mode)
{
    size_t capacity = 16;
    size_t depth = 0;
    SortFrame *frames;

    if (directory == NULL) {
        return 0;
    }
    frames = malloc(capacity * sizeof(*frames));
    if (frames == NULL) {
        return -1;
    }
    frames[0] = (SortFrame){.directory = directory, .next_child = 0};
    for (;;) {
        SortFrame *frame = &frames[depth];
        Node *current = frame->directory;

        if (frame->next_child == 0 && current->child_count > 1) {
            qsort_r(current->children,
                    current->child_count,
                    sizeof(*current->children),
                    compare_nodes,
                    &mode);
        }
        if (frame->next_child < current->child_count) {
            Node *child = current->children[frame->next_child++];
            if (depth + 1 >= capacity) {
                size_t new_capacity;
                SortFrame *new_frames;

                if (capacity > SIZE_MAX / 2) {
                    free(frames);
                    return -1;
                }
                new_capacity = capacity * 2;
                if (new_capacity > SIZE_MAX / sizeof(*frames)) {
                    free(frames);
                    return -1;
                }
                new_frames = realloc(frames, new_capacity * sizeof(*frames));
                if (new_frames == NULL) {
                    free(frames);
                    return -1;
                }
                frames = new_frames;
                capacity = new_capacity;
            }
            ++depth;
            frames[depth] = (SortFrame){.directory = child, .next_child = 0};
        } else if (depth == 0) {
            free(frames);
            return 0;
        } else {
            --depth;
        }
    }
}

const char *node_type_label(const Node *node)
{
    switch (node->type) {
    case NODE_FILE:
        return "Regular file";
    case NODE_DIRECTORY:
        return "Directory";
    case NODE_SYMLINK:
        return "Symbolic link";
    case NODE_OTHER:
        return "Other";
    case NODE_ERROR:
        return "Error";
    }
    return "Unknown";
}

void node_modification_timestamp(const Node *node, char *buffer,
                                 size_t buffer_size)
{
    struct tm local_time;

    if (!node->modification_time_valid ||
        localtime_r(&node->modification_time, &local_time) == NULL ||
        strftime(buffer, buffer_size, "%Y-%m-%d %H:%M:%S", &local_time) == 0) {
        snprintf(buffer, buffer_size, "----------");
    }
}

void node_status_string(const Node *node, char *buffer, size_t buffer_size)
{
    if (node->scan_error != 0) {
        snprintf(buffer, buffer_size, "%s", strerror(node->scan_error));
    } else if (node->size_incomplete) {
        snprintf(buffer, buffer_size, "incomplete sizes");
    } else {
        snprintf(buffer, buffer_size, "OK");
    }
}

void human_size(uint64_t bytes, char *buffer, size_t buffer_size)
{
    static const char *const units[] = {"B", "KiB", "MiB", "GiB", "TiB", "PiB", "EiB"};
    unsigned long long whole = (unsigned long long)bytes;

    if (buffer == NULL || buffer_size == 0) {
        return;
    }
    if (bytes < 1024) {
        snprintf(buffer, buffer_size, "%llu B", whole);
        return;
    }

    long double value = (long double)bytes;
    size_t unit = 0;
    while (value >= 1024.0L && unit + 1 < sizeof(units) / sizeof(units[0])) {
        value /= 1024.0L;
        ++unit;
    }
    snprintf(buffer, buffer_size, "%.1f %s", (double)value, units[unit]);
}
