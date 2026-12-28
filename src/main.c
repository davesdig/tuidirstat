#include "scan.h"
#include "ui.h"
#include "picker.h"
#include "splash.h"
#include "output.h"
#include "version.h"

#include <errno.h>
#include <stdint.h>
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

static void print_usage_option(FILE *stream, const char *option,
                               const char *description)
{
    fprintf(stream, "  %-24s %s\n", option, description);
}

static void print_usage(FILE *stream, const char *program)
{
    fprintf(stream, "Usage: %s [options] [directory]\n\n", program);
    fprintf(stream, "Scan a directory and display a WinDirStat-style terminal treemap.\n");
    fprintf(stream, "With no directory and no output option, open the picker.\n\n");
    fprintf(stream, "Options:\n");
    print_usage_option(stream, "-a",
                       "Include virtual filesystems such as proc and sysfs.");
    print_usage_option(stream, "-q, --quiet",
                       "Skip the splash screen; requires a directory.");
    print_usage_option(stream, "-H, --human-readable",
                       "Use human-readable sizes with -o.");
    print_usage_option(stream, "-v, --verbose",
                       "Show details metadata; implies output mode.");
    print_usage_option(stream, "-p, --pretty",
                       "Pretty-print JSON; implies --json.");
    print_usage_option(stream, "-o, --output[=file]",
                       "Write root-level text results; implies quiet.");
    print_usage_option(stream, "-j, --json[=file]",
                       "Write a JSON tree; implies quiet.");
    print_usage_option(stream, "-d, --depth N",
                       "Set JSON depth (default 1; 0 is root only).");
    print_usage_option(stream, "-V, --version", "Print version information.");
    print_usage_option(stream, "-h, --help", "Show this help.");
    fprintf(stream, "\nOutput files:\n");
    fprintf(stream, "  Without a filename, -o and -j write to stdout.\n");
    fprintf(stream, "  Use -o file directory or -j file directory to select a file.\n");
    fprintf(stream, "  Attached forms: --output=file and --json=file.\n");
    fprintf(stream, "  Use - as the filename for stdout explicitly.\n\n");
    fprintf(stream, "Examples:\n");
    fprintf(stream, "  %s /path\n", program);
    fprintf(stream, "  %s -o /path | head\n", program);
    fprintf(stream, "  %s --json --depth 2 /path\n", program);
    fprintf(stream, "  %s --pretty --verbose /path\n", program);
    fprintf(stream, "\nUse -- before a directory name beginning with '-'.\n");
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
    int json_mode;
    int human_readable;
    int verbose;
    int pretty;
    int depth_set;
    size_t depth;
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

static int parse_depth_argument(const char *value, size_t *depth,
                                char *error, size_t error_size)
{
    char *end;
    unsigned long long parsed;

    if (value == NULL || value[0] < '0' || value[0] > '9') {
        set_command_line_error(error, error_size,
                               "depth must be a non-negative integer");
        return -1;
    }
    errno = 0;
    parsed = strtoull(value, &end, 10);
    if (errno != 0 || *end != '\0' || parsed > (unsigned long long)SIZE_MAX) {
        set_command_line_error(error, error_size,
                               "depth must be a non-negative integer");
        return -1;
    }
    *depth = (size_t)parsed;
    return 0;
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
    options->depth = 1;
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
            (strcmp(argument, "-v") == 0 || strcmp(argument, "--verbose") == 0)) {
            options->verbose = 1;
            continue;
        }
        if (!end_options &&
            (strcmp(argument, "-p") == 0 || strcmp(argument, "--pretty") == 0)) {
            options->pretty = 1;
            continue;
        }
        if (!end_options &&
            (strcmp(argument, "-d") == 0 || strcmp(argument, "--depth") == 0)) {
            if (i + 1 >= argc ||
                parse_depth_argument(argv[i + 1], &options->depth,
                                     error, error_size) != 0) {
                if (i + 1 >= argc) {
                    set_command_line_error(error, error_size,
                                           "depth requires a value");
                }
                goto done;
            }
            options->depth_set = 1;
            ++i;
            continue;
        }
        if (!end_options && strncmp(argument, "--depth=", 8) == 0) {
            if (parse_depth_argument(argument + 8, &options->depth,
                                     error, error_size) != 0) {
                goto done;
            }
            options->depth_set = 1;
            continue;
        }
        if (!end_options && strncmp(argument, "-d", 2) == 0 &&
            argument[2] != '\0') {
            value = argument + 2;
            if (*value == '=') {
                ++value;
            }
            if (parse_depth_argument(value, &options->depth,
                                     error, error_size) != 0) {
                goto done;
            }
            options->depth_set = 1;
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
        if (!end_options &&
            (strcmp(argument, "-j") == 0 || strcmp(argument, "--json") == 0)) {
            if (options->output_mode) {
                set_command_line_error(error, error_size,
                                       "output option specified more than once");
                goto done;
            }
            options->output_mode = 1;
            options->json_mode = 1;
            output_index = i;
            output_separate = 1;
            continue;
        }
        if (!end_options && strncmp(argument, "--json=", 7) == 0) {
            value = argument + 7;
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
            options->json_mode = 1;
            options->output_file = value;
            output_index = i;
            continue;
        }
        if (!end_options && strncmp(argument, "-j", 2) == 0 &&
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
            options->json_mode = 1;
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

    if (options->pretty && !options->json_mode) {
        if (options->output_mode) {
            set_command_line_error(error, error_size, "--pretty requires --json");
            goto done;
        }
        options->output_mode = 1;
        options->json_mode = 1;
    }
    if (options->verbose && !options->output_mode) {
        options->output_mode = 1;
    }
    if (options->depth_set && !options->json_mode) {
        set_command_line_error(error, error_size, "--depth requires --json");
        goto done;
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
    int json_mode;
    int human_readable;
    int verbose;
    int pretty;
    size_t depth;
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
    json_mode = command_line.json_mode;
    human_readable = command_line.human_readable;
    verbose = command_line.verbose;
    pretty = command_line.pretty;
    depth = command_line.depth;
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
        if (json_mode) {
            result = write_json_results_with_options(root, stream, depth, verbose,
                                                     pretty, error, sizeof(error));
        } else if (verbose) {
            result = write_verbose_results(root, stream, error, sizeof(error));
        } else {
            result = write_root_level_results_with_options(root, stream,
                                                           human_readable,
                                                           error, sizeof(error));
        }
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
