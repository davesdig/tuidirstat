#include "scan.h"
#include "ui.h"
#include "picker.h"
#include "splash.h"
#include "output.h"
#include "version.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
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
    fprintf(stream, "Usage: %s [-a] [-q] [-H] [-V] [-o [file]] [--] [directory]\n", program);
    fprintf(stream, "Scan directory and display a WinDirStat-style terminal treemap.\n");
    fprintf(stream, "-a Include virtual filesystem directories such as proc and sysfs.\n");
    fprintf(stream, "-q, --quiet Skip the splash screen; requires a root directory.\n");
    fprintf(stream, "-H, --human-readable Use human-readable sizes with -o.\n");
    fprintf(stream, "-o, --output[=file] Write root-level results as text; implies quiet.\n");
    fprintf(stream, "    Without a file, write to stdout. Use -o file directory or\n");
    fprintf(stream, "    --output=file directory to select a file explicitly.\n");
    fprintf(stream, "-V, --version Print version information.\n");
    fprintf(stream, "With no directory, open the picker in interactive mode.\n");
}

typedef struct {
    const char *value;
    int argument_index;
} PositionalArgument;

typedef struct {
    const char *path;
    const char *output_file;
    int include_virtual;
    int quiet;
    int output_mode;
    int human_readable;
    int show_help;
    int show_version;
} CommandLineOptions;

static void set_command_line_error(char *error, size_t error_size,
                                   const char *message)
{
    if (error != NULL && error_size > 0) {
        snprintf(error, error_size, "%s", message);
    }
}

/* Parse options before applying the optional output filename. Deferring that
 * assignment lets options appear on either side of the directory argument. */
static int parse_command_line(int argc, char **argv, CommandLineOptions *options,
                              char *error, size_t error_size)
{
    size_t capacity = argc > 0 ? (size_t)argc : 1;
    PositionalArgument *positional = calloc(capacity, sizeof(*positional));
    size_t positional_count = 0;
    int end_options = 0;
    int output_index = -1;
    int output_separate = 0;
    int status = -1;
    int i;

    memset(options, 0, sizeof(*options));
    if (positional == NULL) {
        set_command_line_error(error, error_size, "out of memory");
        return -1;
    }

    for (i = 1; i < argc; ++i) {
        const char *argument = argv[i];
        const char *value;

        if (!end_options && strcmp(argument, "--") == 0) {
            end_options = 1;
            continue;
        }
        if (!end_options &&
            (strcmp(argument, "-h") == 0 || strcmp(argument, "--help") == 0)) {
            options->show_help = 1;
            status = 0;
            goto done;
        }
        if (!end_options &&
            (strcmp(argument, "-V") == 0 || strcmp(argument, "--version") == 0)) {
            options->show_version = 1;
            status = 0;
            goto done;
        }
        if (!end_options && strcmp(argument, "-a") == 0) {
            options->include_virtual = 1;
            continue;
        }
        if (!end_options &&
            (strcmp(argument, "-q") == 0 || strcmp(argument, "--quiet") == 0)) {
            options->quiet = 1;
            continue;
        }
        if (!end_options &&
            (strcmp(argument, "-H") == 0 ||
             strcmp(argument, "--human-readable") == 0)) {
            options->human_readable = 1;
            continue;
        }
        if (!end_options &&
            (strcmp(argument, "-o") == 0 || strcmp(argument, "--output") == 0)) {
            if (options->output_mode) {
                set_command_line_error(error, error_size,
                                       "output option specified more than once");
                goto done;
            }
            options->output_mode = 1;
            output_index = i;
            output_separate = 1;
            continue;
        }
        if (!end_options && strncmp(argument, "--output=", 9) == 0) {
            value = argument + 9;
            if (*value == '\0') {
                set_command_line_error(error, error_size,
                                       "output filename cannot be empty");
                goto done;
            }
            if (options->output_mode) {
                set_command_line_error(error, error_size,
                                       "output option specified more than once");
                goto done;
            }
            options->output_mode = 1;
            options->output_file = value;
            output_index = i;
            continue;
        }
        if (!end_options && strncmp(argument, "-o", 2) == 0 &&
            argument[2] != '\0') {
            value = argument + 2;
            if (*value == '=') {
                ++value;
            }
            if (*value == '\0') {
                set_command_line_error(error, error_size,
                                       "output filename cannot be empty");
                goto done;
            }
            if (options->output_mode) {
                set_command_line_error(error, error_size,
                                       "output option specified more than once");
                goto done;
            }
            options->output_mode = 1;
            options->output_file = value;
            output_index = i;
            continue;
        }
        if (!end_options && argument[0] == '-' && argument[1] != '\0' &&
            strcmp(argument, "-") != 0) {
            if (error != NULL && error_size > 0) {
                snprintf(error, error_size, "unknown option: %s", argument);
            }
            goto done;
        }
        positional[positional_count].value = argument;
        positional[positional_count].argument_index = i;
        ++positional_count;
    }

    if (options->output_mode && output_separate) {
        if (positional_count == 0) {
            status = 0;
            goto done;
        }
        if (positional_count == 1) {
            /* One argument is the directory; output goes to stdout. */
            options->path = positional[0].value;
            status = 0;
            goto done;
        }
        if (positional_count != 2) {
            set_command_line_error(error, error_size, "too many arguments");
            goto done;
        }
        if (positional[0].argument_index < output_index &&
            positional[1].argument_index > output_index) {
            /* directory -o file */
            options->path = positional[0].value;
            options->output_file = positional[1].value;
        } else if (positional[0].argument_index > output_index &&
                   positional[1].argument_index > output_index) {
            /* -o file directory */
            options->output_file = positional[0].value;
            options->path = positional[1].value;
        } else {
            set_command_line_error(error, error_size,
                                   "could not determine output file and directory");
            goto done;
        }
    } else {
        if (positional_count > 1) {
            set_command_line_error(error, error_size, "too many arguments");
            goto done;
        }
        if (positional_count == 1) {
            options->path = positional[0].value;
        }
    }
    status = 0;

done:
    free(positional);
    return status;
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
    int include_virtual;
    int quiet;
    int output_mode;
    int human_readable;
    const char *output_file;
    CommandLineOptions command_line;

    if (parse_command_line(argc, argv, &command_line,
                           error, sizeof(error)) != 0) {
        fprintf(stderr, "tuidirstat: %s\n", error);
        print_usage(stderr, argv[0]);
        return 2;
    }
    if (command_line.show_version) {
        printf("tuidirstat %s\n", TUIDIRSTAT_VERSION);
        return 0;
    }
    if (command_line.show_help) {
        print_usage(stdout, argv[0]);
        return 0;
    }

    path = command_line.path;
    include_virtual = command_line.include_virtual;
    quiet = command_line.quiet;
    output_mode = command_line.output_mode;
    human_readable = command_line.human_readable;
    output_file = command_line.output_file;
    if (output_mode) {
        quiet = 1;
    }
    if (path == NULL && quiet) {
        fprintf(stderr, "tuidirstat: quiet mode requires a root directory\n");
        print_usage(stderr, argv[0]);
        return 2;
    }
    if (path == NULL) {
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

    if (output_mode) {
        FILE *stream = stdout;
        int close_stream = 0;

        root = scan_directory_with_options(path, &scan_options,
                                           error, sizeof(error));
        if (root == NULL) {
            fprintf(stderr, "%s: %s\n", path, error);
            return 1;
        }
        if (output_file != NULL && strcmp(output_file, "-") != 0) {
            stream = fopen(output_file, "w");
            if (stream == NULL) {
                fprintf(stderr, "tuidirstat: cannot open %s: %s\n",
                        output_file, strerror(errno));
                node_free(root);
                return 1;
            }
            close_stream = 1;
        }
        result = write_root_level_results_with_options(root, stream, human_readable,
                                                       error, sizeof(error));
        if (close_stream && fclose(stream) != 0 && result == 0) {
            snprintf(error, sizeof(error), "could not close output: %s",
                     strerror(errno));
            result = -1;
        }
        node_free(root);
        if (result != 0) {
            fprintf(stderr, "tuidirstat: %s\n", error);
            return 1;
        }
        return 0;
    }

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
