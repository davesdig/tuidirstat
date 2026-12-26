#include "scan.h"
#include "ui.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    const char *directory;
} ProgressDisplay;

static void print_usage(FILE *stream, const char *program)
{
    fprintf(stream, "Usage: %s [--] [directory]\n", program);
    fprintf(stream, "Scan directory and display a WinDirStat-style terminal treemap.\n");
}

static void show_scan_progress(size_t entries, size_t directories, void *user_data)
{
    const ProgressDisplay *display = user_data;
    const unsigned char *cursor;

    if (display == NULL || display->directory == NULL) {
        return;
    }
    fputs("\rScanning: ", stderr);
    cursor = (const unsigned char *)display->directory;
    while (*cursor != '\0') {
        unsigned char byte = *cursor++;
        if (byte < 32 || byte == 127) {
            fputc('?', stderr);
        } else {
            fputc(byte, stderr);
        }
    }
    fprintf(stderr, " | %zu entries | %zu directories \033[K", entries, directories);
    fflush(stderr);
}

int main(int argc, char **argv)
{
    const char *path = ".";
    char error[256];
    Node *root;
    int result;
    ProgressDisplay progress_display;
    int progress_terminal;

    if (argc == 2 && (strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0)) {
        print_usage(stdout, argv[0]);
        return 0;
    }
    if (argc == 2 && strcmp(argv[1], "--") != 0) {
        path = argv[1];
    } else if (argc == 3 && strcmp(argv[1], "--") == 0) {
        path = argv[2];
    } else if (argc != 1 && argc != 2) {
        print_usage(stderr, argv[0]);
        return 2;
    }

    progress_display.directory = path;
    progress_terminal = isatty(STDERR_FILENO);
    if (!progress_terminal) {
        fprintf(stderr, "Scanning: %s\n", path);
    }
    root = scan_directory_with_progress(path,
                                        error,
                                        sizeof(error),
                                        progress_terminal ? show_scan_progress : NULL,
                                        &progress_display);
    if (progress_terminal) {
        fputc('\n', stderr);
    }
    if (root == NULL) {
        fprintf(stderr, "%s: %s\n", path, error);
        return 1;
    }
    result = ui_run(root);
    node_free(root);
    return result == 0 ? 0 : 1;
}
