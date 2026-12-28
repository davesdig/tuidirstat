#include "scan.h"
#include "ui.h"
#include "picker.h"
#include "splash.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    const char *directory;
    size_t entries;
    size_t directories;
    size_t total_entries;
    size_t animation_step;
    int counting;
    Splash splash;
} ProgressDisplay;

static void print_usage(FILE *stream, const char *program)
{
    fprintf(stream, "Usage: %s [-a] [-q] [--] [directory]\n", program);
    fprintf(stream, "Scan directory and display a WinDirStat-style terminal treemap.\n");
    fprintf(stream, "-a Include virtual filesystem directories such as proc and sysfs.\n");
    fprintf(stream, "-q, --quiet Skip the splash screen; requires a root directory.\n");
    fprintf(stream, "With no directory, open an interactive folder picker.\n");
}

static void show_scan_progress(size_t entries, size_t directories,
                               const char *current_directory, void *user_data)
{
    ProgressDisplay *display = user_data;

    if (display == NULL || display->directory == NULL) {
        return;
    }
    display->entries = entries;
    display->directories = directories;
    splash_update(&display->splash, current_directory, entries, directories,
                  display->counting, display->total_entries,
                  display->animation_step);
    ++display->animation_step;
}

int main(int argc, char **argv)
{
    const char *path = NULL;
    char picked_path[PICKER_PATH_MAX];
    char error[256];
    Node *count_tree;
    Node *root;
    int result;
    ProgressDisplay progress_display;
    ScanOptions scan_options;
    int progress_terminal;
    int include_virtual = 0;
    int quiet = 0;
    int argument = 1;

    while (argument < argc) {
        if (strcmp(argv[argument], "--") == 0) {
            ++argument;
            break;
        }
        if (strcmp(argv[argument], "-a") == 0) {
            include_virtual = 1;
            ++argument;
            continue;
        }
        if (strcmp(argv[argument], "-q") == 0 ||
            strcmp(argv[argument], "--quiet") == 0) {
            quiet = 1;
            ++argument;
            continue;
        }
        if (strcmp(argv[argument], "-h") == 0 || strcmp(argv[argument], "--help") == 0) {
            print_usage(stdout, argv[0]);
            return 0;
        }
        break;
    }
    if (argument >= argc && quiet) {
        fprintf(stderr, "tuidirstat: quiet mode requires a root directory\n");
        print_usage(stderr, argv[0]);
        return 2;
    }
    if (argument < argc) {
        if (argc - argument != 1) {
            print_usage(stderr, argv[0]);
            return 2;
        }
        path = argv[argument];
    } else {
        int pick_result = picker_run(picked_path, sizeof(picked_path), error, sizeof(error));

        if (pick_result == 1) {
            return 0;
        }
        if (pick_result != 0) {
            fprintf(stderr, "tuidirstat: %s\n", error);
            return 1;
        }
        path = picked_path;
    }
    scan_options.include_virtual = include_virtual;

    memset(&progress_display, 0, sizeof(progress_display));
    progress_display.directory = path;
    progress_display.counting = 1;
    progress_terminal = isatty(STDERR_FILENO) && !quiet;
    if (progress_terminal) {
        splash_start_with_options(&progress_display.splash, path, !include_virtual);
    } else {
        if (!include_virtual) {
            fprintf(stderr, "Skipping virtual filesystems (use -a to include)\n");
        }
        fprintf(stderr, "Scanning: %s\nCounting entries...\n", path);
    }

    /* The first pass establishes a denominator for a real percentage. */
    count_tree = scan_directory_with_progress_ex_options(
        path, &scan_options, error, sizeof(error), show_scan_progress,
        &progress_display);
    if (count_tree == NULL) {
        if (progress_terminal) {
            splash_abort(&progress_display.splash);
        }
        fprintf(stderr, "%s: %s\n", path, error);
        return 1;
    }
    progress_display.total_entries = progress_display.entries;
    node_free(count_tree);

    progress_display.counting = 0;
    progress_display.animation_step = 0;
    if (!progress_terminal) {
        fprintf(stderr, "Scanning: %s (%zu entries)\n", path, progress_display.total_entries);
    }
    root = scan_directory_with_progress_ex_options(
        path, &scan_options, error, sizeof(error), show_scan_progress,
        &progress_display);
    if (progress_terminal) {
        if (root != NULL) {
            splash_complete(&progress_display.splash, path,
                            progress_display.entries, progress_display.directories);
        } else {
            splash_abort(&progress_display.splash);
        }
    }
    if (root == NULL) {
        fprintf(stderr, "%s: %s\n", path, error);
        return 1;
    }
    result = ui_run_with_options(root, &scan_options);
    node_free(root);
    return result == 0 ? 0 : 1;
}
