#define _GNU_SOURCE

#include "scan.h"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <linux/magic.h>
#include <unistd.h>

#define CHECK(condition)                                                        \
    do {                                                                        \
        if (!(condition)) {                                                     \
            fprintf(stderr, "CHECK failed at %s:%d: %s\n",                   \
                    __FILE__, __LINE__, #condition);                            \
            return 1;                                                           \
        }                                                                       \
    } while (0)

static int make_file(const char *path, off_t size)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) {
        return -1;
    }
    if (ftruncate(fd, size) != 0) {
        close(fd);
        return -1;
    }
    return close(fd);
}

static int set_modification_time(const char *path, time_t value)
{
    struct timespec times[2];

    times[0] = (struct timespec){.tv_sec = value, .tv_nsec = 0};
    times[1] = times[0];
    return utimensat(AT_FDCWD, path, times, 0);
}

static Node *find_child(Node *directory, const char *name)
{
    for (size_t i = 0; i < directory->child_count; ++i) {
        if (strcmp(directory->children[i]->name, name) == 0) {
            return directory->children[i];
        }
    }
    return NULL;
}

static int sizes_are_sorted(const Node *directory)
{
    for (size_t i = 1; i < directory->child_count; ++i) {
        const Node *previous = directory->children[i - 1];
        const Node *current = directory->children[i];
        if (previous->total_size < current->total_size) {
            return 0;
        }
        if (previous->total_size == current->total_size &&
            strcmp(previous->name, current->name) > 0) {
            return 0;
        }
    }
    return 1;
}

typedef struct {
    size_t calls;
    size_t entries;
    size_t directories;
} ProgressCapture;

typedef struct {
    size_t calls;
    int saw_current_directory;
} DetailedProgressCapture;

static void capture_progress(size_t entries, size_t directories, void *user_data)
{
    ProgressCapture *capture = user_data;

    ++capture->calls;
    capture->entries = entries;
    capture->directories = directories;
}

static void capture_detailed_progress(size_t entries, size_t directories,
                                      const char *current_directory, void *user_data)
{
    DetailedProgressCapture *capture = user_data;

    (void)entries;
    (void)directories;
    ++capture->calls;
    if (current_directory != NULL && current_directory[0] != '\0') {
        capture->saw_current_directory = 1;
    }
}

int main(void)
{
    char base[] = "/tmp/tuidirstat-scan-XXXXXX";
    char root[512];
    char path[512];
    char other[512];
    char error[256];
    char size[64];
    Node *tree;
    Node *node;
    ProgressCapture progress = {0};

    CHECK(node_sort(NULL, SORT_BY_SIZE) == 0);
    CHECK(mkdtemp(base) != NULL);
    CHECK(snprintf(root, sizeof(root), "%s/tree", base) > 0);
    CHECK(mkdir(root, 0700) == 0);
    CHECK(snprintf(path, sizeof(path), "%s/sub", root) > 0);
    CHECK(mkdir(path, 0700) == 0);

    CHECK(snprintf(path, sizeof(path), "%s/a", root) > 0);
    CHECK(make_file(path, 3) == 0);
    CHECK(set_modification_time(path, (time_t)1600000000) == 0);
    CHECK(snprintf(path, sizeof(path), "%s/.hidden", root) > 0);
    CHECK(make_file(path, 5) == 0);
    CHECK(snprintf(path, sizeof(path), "%s/sub/b", root) > 0);
    CHECK(make_file(path, 7) == 0);
    CHECK(snprintf(path, sizeof(path), "%s/sub", root) > 0);
    CHECK(set_modification_time(path, (time_t)1600000001) == 0);
    CHECK(snprintf(path, sizeof(path), "%s/sparse", root) > 0);
    CHECK(make_file(path, 1024 * 1024) == 0);
    CHECK(snprintf(path, sizeof(path), "%s/link", root) > 0);
    CHECK(symlink("a", path) == 0);
    CHECK(snprintf(path, sizeof(path), "%s/dirlink", root) > 0);
    CHECK(symlink("sub", path) == 0);
    CHECK(snprintf(other, sizeof(other), "%s/root-link", base) > 0);
    CHECK(symlink("tree", other) == 0);

    CHECK(snprintf(path, sizeof(path), "%s///", root) > 0);
    tree = scan_directory_with_progress(path,
                                        error,
                                        sizeof(error),
                                        capture_progress,
                                        &progress);
    CHECK(tree != NULL);
    CHECK(progress.calls >= 2);
    CHECK(progress.entries == 8);
    CHECK(progress.directories == 2);
    CHECK(tree->type == NODE_DIRECTORY);
    CHECK(tree->parent == NULL);
    CHECK(tree->child_count == 6);
    CHECK(tree->total_size == 1024 * 1024 + 19);
    CHECK(tree->size_incomplete == 0);
    CHECK(sizes_are_sorted(tree));
    CHECK(find_child(tree, ".hidden") != NULL);

    node = find_child(tree, "sub");
    CHECK(node != NULL && node->type == NODE_DIRECTORY);
    CHECK(node->child_count == 1 && node->total_size == 7);
    CHECK(node->modification_time_valid == 1);
    CHECK(node->modification_time == (time_t)1600000001);
    CHECK(find_child(node, "b")->total_size == 7);

    node = find_child(tree, "a");
    CHECK(node != NULL && node->type == NODE_FILE);
    CHECK(node->modification_time_valid == 1);
    CHECK(node->modification_time == (time_t)1600000000);

    node = find_child(tree, "sparse");
    CHECK(node != NULL && node->type == NODE_FILE);
    CHECK(node->total_size == 1024 * 1024);

    node = find_child(tree, "link");
    CHECK(node != NULL && node->type == NODE_SYMLINK);
    CHECK(node->child_count == 0 && node->total_size == 1);
    node = find_child(tree, "dirlink");
    CHECK(node != NULL && node->type == NODE_SYMLINK);
    CHECK(node->child_count == 0 && node->total_size == 3);

    CHECK(node_sort(tree, SORT_BY_NAME) == 0);
    CHECK(strcmp(tree->children[0]->name, ".hidden") == 0);
    CHECK(strcmp(tree->children[1]->name, "a") == 0);
    CHECK(strcmp(tree->children[2]->name, "dirlink") == 0);
    CHECK(strcmp(tree->children[3]->name, "link") == 0);
    CHECK(strcmp(tree->children[4]->name, "sparse") == 0);
    CHECK(strcmp(tree->children[5]->name, "sub") == 0);
    {
        Node *detached = find_child(tree, "sub");
        size_t i;

        CHECK(detached != NULL);
        for (i = 0; i < tree->child_count; ++i) {
            if (tree->children[i] == detached) {
                break;
            }
        }
        CHECK(i < tree->child_count);
        memmove(&tree->children[i], &tree->children[i + 1],
                (tree->child_count - i - 1) * sizeof(*tree->children));
        --tree->child_count;
        node_free(detached);
    }
    node_free(tree);

    {
        ScanOptions options = {.include_virtual = 1};

        tree = scan_directory_with_options(root, &options, error, sizeof(error));
        CHECK(tree != NULL);
        CHECK(tree->child_count == 6);
        node_free(tree);
    }

    {
        DetailedProgressCapture detailed = {0};

        CHECK(snprintf(path, sizeof(path), "%s/", root) > 0);
        tree = scan_directory_with_progress_ex(path,
                                                error,
                                                sizeof(error),
                                                capture_detailed_progress,
                                                &detailed);
        CHECK(tree != NULL);
        CHECK(detailed.calls >= 2);
        CHECK(detailed.saw_current_directory == 1);
        node_free(tree);
    }

    CHECK(snprintf(path, sizeof(path), "%s/a", root) > 0);
    CHECK(scan_directory(path, error, sizeof(error)) == NULL);
    CHECK(strstr(error, "not a directory") != NULL);
    CHECK(scan_directory("", error, sizeof(error)) == NULL);
    CHECK(scan_directory(NULL, error, sizeof(error)) == NULL);
    CHECK(snprintf(path, sizeof(path), "%s/missing", base) > 0);
    CHECK(scan_directory(path, error, sizeof(error)) == NULL);
    CHECK(error[0] != '\0');
    CHECK(snprintf(path, sizeof(path), "%s/root-link/", base) > 0);
    CHECK(scan_directory(path, error, sizeof(error)) == NULL);

    {
        struct statfs filesystem_status;

        if (statfs("/proc", &filesystem_status) == 0 &&
            (unsigned long)filesystem_status.f_type == (unsigned long)PROC_SUPER_MAGIC) {
            ScanOptions options = {.include_virtual = 1};

            CHECK(scan_directory("/proc", error, sizeof(error)) == NULL);
            CHECK(strstr(error, "virtual filesystem") != NULL);
            CHECK(strstr(error, "-a") != NULL);
            CHECK(scan_directory("/proc/self/fd", error, sizeof(error)) == NULL);
            tree = scan_directory_with_options("/proc/self/fd", &options,
                                               error, sizeof(error));
            CHECK(tree != NULL);
            node_free(tree);
        }
    }

    if (geteuid() != 0) {
        char locked[512];
        char secret[512];

        CHECK(snprintf(locked, sizeof(locked), "%s/locked", root) > 0);
        CHECK(mkdir(locked, 0700) == 0);
        CHECK(snprintf(secret, sizeof(secret), "%s/secret", locked) > 0);
        CHECK(make_file(secret, 11) == 0);
        CHECK(chmod(locked, 0) == 0);
        tree = scan_directory(root, error, sizeof(error));
        CHECK(tree != NULL);
        CHECK(tree->size_incomplete == 1);
        CHECK(tree->total_size == 1024 * 1024 + 19);
        node = find_child(tree, "locked");
        CHECK(node != NULL && node->scan_error != 0);
        CHECK(node->size_incomplete == 1);
        node_free(tree);
        CHECK(chmod(locked, 0700) == 0);
        CHECK(unlink(secret) == 0);
        CHECK(rmdir(locked) == 0);

        char listed[512];
        char listed_secret[512];
        Node *unreadable_child;

        CHECK(snprintf(listed, sizeof(listed), "%s/listed", root) > 0);
        CHECK(mkdir(listed, 0700) == 0);
        CHECK(snprintf(listed_secret, sizeof(listed_secret), "%s/secret", listed) > 0);
        CHECK(make_file(listed_secret, 13) == 0);
        CHECK(chmod(listed, 0444) == 0);
        tree = scan_directory(root, error, sizeof(error));
        CHECK(tree != NULL);
        CHECK(tree->size_incomplete == 1);
        node = find_child(tree, "listed");
        CHECK(node != NULL && node->child_count == 1);
        unreadable_child = node->children[0];
        CHECK(unreadable_child->type == NODE_ERROR);
        CHECK(unreadable_child->scan_error != 0);
        node_free(tree);
        CHECK(chmod(listed, 0700) == 0);
        CHECK(unlink(listed_secret) == 0);
        CHECK(rmdir(listed) == 0);
    }

    human_size(0, size, sizeof(size));
    CHECK(strcmp(size, "0 B") == 0);
    human_size(1023, size, sizeof(size));
    CHECK(strcmp(size, "1023 B") == 0);
    human_size(1024, size, sizeof(size));
    CHECK(strcmp(size, "1.0 KiB") == 0);
    human_size(1536, size, sizeof(size));
    CHECK(strcmp(size, "1.5 KiB") == 0);
    human_size(UINT64_MAX, size, sizeof(size));
    CHECK(strcmp(size, "16.0 EiB") == 0);
    human_size(1024, NULL, 0);

    CHECK(snprintf(path, sizeof(path), "%s/a", root) > 0);
    CHECK(unlink(path) == 0);
    CHECK(snprintf(path, sizeof(path), "%s/.hidden", root) > 0);
    CHECK(unlink(path) == 0);
    CHECK(snprintf(path, sizeof(path), "%s/sub/b", root) > 0);
    CHECK(unlink(path) == 0);
    CHECK(snprintf(path, sizeof(path), "%s/sparse", root) > 0);
    CHECK(unlink(path) == 0);
    CHECK(snprintf(path, sizeof(path), "%s/link", root) > 0);
    CHECK(unlink(path) == 0);
    CHECK(snprintf(path, sizeof(path), "%s/dirlink", root) > 0);
    CHECK(unlink(path) == 0);
    CHECK(snprintf(path, sizeof(path), "%s/sub", root) > 0);
    CHECK(rmdir(path) == 0);
    CHECK(rmdir(root) == 0);
    CHECK(snprintf(path, sizeof(path), "%s/root-link", base) > 0);
    CHECK(unlink(path) == 0);
    CHECK(rmdir(base) == 0);

    puts("scan tests passed");
    return 0;
}
