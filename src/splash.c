#define _GNU_SOURCE

#include "splash.h"

#include <locale.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <wchar.h>
#include <wctype.h>

static char fallback_logo[] = "  TUIDirStat\n";

static void cursor_to(int row, int column)
{
    fprintf(stderr, "\033[%d;%dH", row + 1, column + 1);
}

/* Write text without allowing a scanned path to inject terminal controls. */
static void write_clipped(const char *text, int maximum_width)
{
    size_t length;
    size_t offset = 0;
    int used = 0;
    mbstate_t state;

    if (text == NULL || maximum_width <= 0) {
        return;
    }
    length = strlen(text);
    memset(&state, 0, sizeof(state));
    while (offset < length && used < maximum_width) {
        unsigned char byte = (unsigned char)text[offset];
        wchar_t wide_character;
        size_t converted;
        int character_width;

        if (byte < 32 || byte == 127) {
            if (used + 2 > maximum_width) {
                break;
            }
            fputc('^', stderr);
            fputc(byte == 127 ? '?' : byte + 64, stderr);
            used += 2;
            ++offset;
            memset(&state, 0, sizeof(state));
            continue;
        }
        converted = mbrtowc(&wide_character, text + offset, length - offset, &state);
        if (converted == (size_t)-1 || converted == (size_t)-2) {
            if (used + 1 > maximum_width) {
                break;
            }
            fputc('?', stderr);
            ++used;
            ++offset;
            memset(&state, 0, sizeof(state));
            continue;
        }
        if (converted == 0) {
            break;
        }
        character_width = wcwidth(wide_character);
        if (character_width < 0) {
            if (used + 1 > maximum_width) {
                break;
            }
            fputc('?', stderr);
            ++used;
            offset += converted;
            continue;
        }
        if (used + character_width > maximum_width) {
            break;
        }
        fwrite(text + offset, 1, converted, stderr);
        used += character_width;
        offset += converted;
    }
}

/* The logo is trusted ASCII art with ANSI SGR color sequences. Preserve those
 * sequences while clipping printable characters to the terminal width. */
static void write_logo_line(const char *line, size_t length, size_t skip,
                            int maximum_width)
{
    size_t offset = 0;
    size_t skipped = 0;
    int width = 0;

    if (maximum_width <= 0) {
        return;
    }
    while (offset < length && width < maximum_width) {
        unsigned char byte = (unsigned char)line[offset];

        if (byte == 27 && offset + 1 < length && line[offset + 1] == '[') {
            size_t start = offset;

            offset += 2;
            while (offset < length) {
                unsigned char final = (unsigned char)line[offset++];

                if (final >= 0x40 && final <= 0x7e) {
                    break;
                }
            }
            fwrite(line + start, 1, offset - start, stderr);
            continue;
        }
        if (byte >= 32 && byte != 127) {
            if (skipped < skip) {
                ++skipped;
            } else {
                fputc(byte, stderr);
                ++width;
            }
        }
        ++offset;
    }
    fputs("\033[0m", stderr);
}

static char *read_logo_file(const char *path, size_t *length)
{
    FILE *file = fopen(path, "rb");
    long file_size;
    char *data;
    size_t amount;

    if (file == NULL) {
        return NULL;
    }
    if (fseek(file, 0, SEEK_END) != 0 || (file_size = ftell(file)) < 0 ||
        fseek(file, 0, SEEK_SET) != 0) {
        fclose(file);
        return NULL;
    }
    if ((uintmax_t)file_size > (uintmax_t)(SIZE_MAX - 1)) {
        fclose(file);
        return NULL;
    }
    data = malloc((size_t)file_size + 1);
    if (data == NULL) {
        fclose(file);
        return NULL;
    }
    amount = fread(data, 1, (size_t)file_size, file);
    if (amount != (size_t)file_size) {
        free(data);
        fclose(file);
        return NULL;
    }
    data[amount] = '\0';
    *length = amount;
    fclose(file);
    return data;
}

static char *load_logo(size_t *length)
{
    char *data = read_logo_file("logo-ascii-color.txt", length);
    char executable[4096];
    ssize_t count;

    if (data != NULL && *length > 0) {
        return data;
    }
    free(data);

    count = readlink("/proc/self/exe", executable, sizeof(executable) - 1);
    if (count > 0 && (size_t)count < sizeof(executable)) {
        char *slash;

        executable[count] = '\0';
        slash = strrchr(executable, '/');
        if (slash != NULL) {
            static const char suffix[] = "/logo-ascii-color.txt";
            size_t directory_length = (size_t)(slash - executable);
            char candidate[4096];

            if (directory_length + sizeof(suffix) <= sizeof(candidate)) {
                memcpy(candidate, executable, directory_length);
                memcpy(candidate + directory_length, suffix, sizeof(suffix));
                data = read_logo_file(candidate, length);
                if (data != NULL && *length > 0) {
                    return data;
                }
                free(data);
            }
        }
    }
    return NULL;
}

static int terminal_size(Splash *splash)
{
    struct winsize size;
    int rows = splash->rows > 0 ? splash->rows : 24;
    int columns = splash->columns > 0 ? splash->columns : 80;
    int changed;

    if (ioctl(STDERR_FILENO, TIOCGWINSZ, &size) == 0 &&
        size.ws_col > 0 && size.ws_row > 0) {
        columns = (int)size.ws_col;
        rows = (int)size.ws_row;
    }
    changed = rows != splash->rows || columns != splash->columns;
    splash->rows = rows;
    splash->columns = columns;
    return changed;
}

static size_t splash_percentage(size_t entries, size_t total_entries,
                                int counting, int complete)
{
    double percentage;

    if (complete) {
        return 100;
    }
    if (counting || total_entries == 0) {
        return 0;
    }
    if (entries >= total_entries) {
        return 99;
    }
    percentage = (double)entries * 100.0 / (double)total_entries;
    if (percentage >= 99.0) {
        return 99;
    }
    return (size_t)percentage;
}

static void render_progress(Splash *splash, const char *current_directory,
                            size_t entries, size_t directories, int counting,
                            size_t total_entries, size_t animation_step, int complete)
{
    char bar[11];
    char line[256];
    size_t percentage;
    size_t i;

    if (current_directory == NULL) {
        current_directory = splash->root;
    }
    if (current_directory == NULL) {
        current_directory = "";
    }
    percentage = splash_percentage(entries, total_entries, counting, complete);
    for (i = 0; i < 10; ++i) {
        int marked = counting && !complete ? i == animation_step % 10 :
                     i < percentage / 10;

        bar[i] = (char)(marked ? '#' : ' ');
    }
    bar[10] = '\0';

    if (splash->rows > 0) {
        cursor_to(0, 0);
        fputs("\033[K", stderr);
        write_clipped("TUIDirStat | scanning", splash->columns);
    }
    if (splash->rows > 1) {
        cursor_to(1, 0);
        fputs("\033[K", stderr);
        write_clipped("Scanning: ", splash->columns);
        if (splash->columns > 10) {
            write_clipped(current_directory, splash->columns - 10);
        }
    }
    if (counting && !complete) {
        snprintf(line, sizeof(line),
                 "Counting entries | [%s] | %zu entries | %zu directories",
                 bar, entries, directories);
    } else {
        snprintf(line, sizeof(line), "[%s] %3zu%% | %zu entries | %zu directories",
                 bar, percentage, entries, directories);
    }
    if (splash->rows > 2) {
        cursor_to(2, 0);
        fputs("\033[K", stderr);
        write_clipped(line, splash->columns);
    }
    fflush(stderr);
}

static size_t logo_line_width(const char *line, size_t length)
{
    size_t offset = 0;
    size_t width = 0;

    while (offset < length) {
        unsigned char byte = (unsigned char)line[offset];

        if (byte == 27 && offset + 1 < length && line[offset + 1] == '[') {
            offset += 2;
            while (offset < length) {
                unsigned char final = (unsigned char)line[offset++];

                if (final >= 0x40 && final <= 0x7e) {
                    break;
                }
            }
            continue;
        }
        if (byte >= 32 && byte != 127) {
            ++width;
        }
        ++offset;
    }
    return width;
}

static size_t logo_dimensions(const char *logo, size_t length, size_t *line_count)
{
    size_t offset = 0;
    size_t maximum_width = 0;

    *line_count = 0;
    while (offset < length) {
        size_t start = offset;
        size_t end;
        size_t width;

        while (offset < length && logo[offset] != '\n') {
            ++offset;
        }
        end = offset;
        if (end > start && logo[end - 1] == '\r') {
            --end;
        }
        width = logo_line_width(logo + start, end - start);
        if (width > maximum_width) {
            maximum_width = width;
        }
        ++*line_count;
        if (offset < length && logo[offset] == '\n') {
            ++offset;
        }
    }
    return maximum_width;
}

static void draw_logo(Splash *splash)
{
    size_t line_count;
    size_t maximum_width;
    size_t available;
    size_t first_line = 0;
    size_t visible_lines;
    size_t source_skip = 0;
    size_t offset = 0;
    size_t line_index = 0;
    int row_offset = 4;
    int terminal_column = 0;
    int line_width;

    if (splash->rows <= 4 || splash->columns <= 0 || splash->logo_length == 0) {
        return;
    }
    available = (size_t)(splash->rows - 4);
    maximum_width = logo_dimensions(splash->logo, splash->logo_length, &line_count);
    if (line_count == 0 || maximum_width == 0) {
        return;
    }

    if (line_count > available) {
        visible_lines = available;
        first_line = (line_count - available) / 2;
    } else {
        visible_lines = line_count;
        row_offset += (int)((available - line_count) / 2);
    }

    if (maximum_width <= (size_t)splash->columns) {
        terminal_column = (int)(((size_t)splash->columns - maximum_width) / 2);
        line_width = splash->columns - terminal_column;
    } else {
        source_skip = (maximum_width - (size_t)splash->columns) / 2;
        line_width = splash->columns;
    }

    while (offset < splash->logo_length &&
           line_index < first_line + visible_lines) {
        size_t start = offset;
        size_t end;

        while (offset < splash->logo_length && splash->logo[offset] != '\n') {
            ++offset;
        }
        end = offset;
        if (end > start && splash->logo[end - 1] == '\r') {
            --end;
        }
        if (line_index >= first_line) {
            cursor_to(row_offset + (int)(line_index - first_line), terminal_column);
            write_logo_line(splash->logo + start, end - start,
                            source_skip, line_width);
        }
        ++line_index;
        if (offset < splash->logo_length && splash->logo[offset] == '\n') {
            ++offset;
        }
    }
    fputs("\033[0m", stderr);
}

static void redraw_splash(Splash *splash, const char *current_directory,
                          size_t entries, size_t directories, int counting,
                          size_t total_entries, size_t animation_step, int complete)
{
    fputs("\033[0m\033[H\033[2J", stderr);
    render_progress(splash, current_directory, entries, directories,
                    counting, total_entries, animation_step, complete);
    draw_logo(splash);
    fflush(stderr);
}

static void close_splash(Splash *splash)
{
    if (splash->active) {
        /* Leave a clean screen for the error message or the interactive UI. */
        fputs("\033[0m\033[H\033[2J", stderr);
        fflush(stderr);
        splash->active = 0;
    }
    if (splash->logo_owned) {
        free(splash->logo);
    }
    splash->logo = NULL;
    splash->logo_length = 0;
    splash->logo_owned = 0;
}

void splash_start(Splash *splash, const char *root)
{
    if (splash == NULL) {
        return;
    }
    memset(splash, 0, sizeof(*splash));
    splash->root = root;
    terminal_size(splash);
    splash->logo = load_logo(&splash->logo_length);
    if (splash->logo == NULL) {
        splash->logo = fallback_logo;
        splash->logo_length = strlen(fallback_logo);
    } else {
        splash->logo_owned = 1;
    }
    splash->active = 1;
    setlocale(LC_CTYPE, "");
    redraw_splash(splash, root, 0, 0, 1, 0, 0, 0);
}

void splash_update(Splash *splash, const char *current_directory,
                   size_t entries, size_t directories, int counting,
                   size_t total_entries, size_t animation_step)
{
    if (splash == NULL || !splash->active) {
        return;
    }
    if (terminal_size(splash)) {
        redraw_splash(splash, current_directory, entries, directories,
                      counting, total_entries, animation_step, 0);
    } else {
        render_progress(splash, current_directory, entries, directories,
                        counting, total_entries, animation_step, 0);
    }
}

void splash_complete(Splash *splash, const char *current_directory,
                     size_t entries, size_t directories)
{
    if (splash == NULL) {
        return;
    }
    if (splash->active) {
        if (terminal_size(splash)) {
            redraw_splash(splash, current_directory, entries, directories,
                          0, entries, 1, 1);
        } else {
            render_progress(splash, current_directory, entries, directories,
                            0, entries, 1, 1);
        }
    }
    close_splash(splash);
}

void splash_abort(Splash *splash)
{
    if (splash != NULL) {
        close_splash(splash);
    }
}
