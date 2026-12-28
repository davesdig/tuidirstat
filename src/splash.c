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

#define PROGRESS_BAR_RIGHT_OFFSET 3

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

static char *load_logo(const char *filename, size_t *length)
{
    char *data;
    char executable[4096];
    ssize_t count;

    *length = 0;
    data = read_logo_file(filename, length);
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
            size_t directory_length = (size_t)(slash - executable);
            char candidate[4096];

            if (directory_length < sizeof(candidate)) {
                int written = snprintf(candidate + directory_length,
                                       sizeof(candidate) - directory_length,
                                       "/%s", filename);

                if (written > 0 &&
                    (size_t)written < sizeof(candidate) - directory_length) {
                    data = read_logo_file(candidate, length);
                    if (data != NULL && *length > 0) {
                        return data;
                    }
                    free(data);
                }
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

static int logo_fits(const char *logo, size_t length, int rows, int columns)
{
    size_t line_count;
    size_t width;
    size_t logo_rows;

    if (logo == NULL || length == 0 || rows < 4 || columns <= 0) {
        return 0;
    }
    width = logo_dimensions(logo, length, &line_count);
    logo_rows = (size_t)(rows - 4);
    return logo_rows > 0 && line_count <= logo_rows &&
           width <= (size_t)columns;
}

static void select_logo(const Splash *splash, int rows, int columns,
                        const char **logo, size_t *length)
{
    const char *full = splash->logo_owned ? splash->logo : NULL;
    const char *two_thirds = splash->logo_two_thirds_owned ?
                             splash->logo_two_thirds : NULL;
    const char *half = splash->logo_half_owned ? splash->logo_half : NULL;
    size_t full_length = splash->logo_length;
    size_t two_thirds_length = splash->logo_two_thirds_length;
    size_t half_length = splash->logo_half_length;

    if (full != NULL && logo_fits(full, full_length, rows, columns)) {
        *logo = full;
        *length = full_length;
        return;
    }
    if (two_thirds != NULL &&
        logo_fits(two_thirds, two_thirds_length, rows, columns)) {
        *logo = two_thirds;
        *length = two_thirds_length;
        return;
    }
    /* Use the smallest available logo when neither larger one fits. The
     * layout retains its existing cropping behavior for very small terms. */
    if (half != NULL) {
        *logo = half;
        *length = half_length;
        return;
    }
    if (two_thirds != NULL) {
        *logo = two_thirds;
        *length = two_thirds_length;
        return;
    }
    if (full != NULL) {
        *logo = full;
        *length = full_length;
        return;
    }
    *logo = splash->logo;
    *length = splash->logo_length;
}

/* Return the interior bounds of a blank row between two vertical border
 * characters. ANSI color sequences do not contribute to the column positions. */
static int logo_blank_interior_bounds(const char *line, size_t length,
                                      size_t *start, size_t *end)
{
    size_t offset = 0;
    size_t column = 0;
    size_t first_pipe = SIZE_MAX;
    size_t second_pipe = SIZE_MAX;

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
        ++offset;
        if (byte < 32 || byte == 127) {
            continue;
        }
        if (byte == '|') {
            if (first_pipe == SIZE_MAX) {
                first_pipe = column;
            } else if (second_pipe == SIZE_MAX) {
                second_pipe = column;
            } else {
                return 0;
            }
        } else if (byte != ' ') {
            return 0;
        }
        ++column;
    }
    if (first_pipe == SIZE_MAX || second_pipe == SIZE_MAX ||
        second_pipe <= first_pipe + 1) {
        return 0;
    }
    *start = first_pipe + 1;
    *end = second_pipe;
    return 1;
}

/* Find the lowest blank interior row, which is the natural place for the bar
 * without covering the logo's text or its bottom border. */
static size_t find_logo_bar_line(const char *logo, size_t length,
                                 size_t *interior_start, size_t *interior_end)
{
    size_t offset = 0;
    size_t line_index = 0;
    size_t candidate = SIZE_MAX;

    *interior_start = 0;
    *interior_end = 0;
    while (offset < length) {
        size_t line_start = offset;
        size_t line_end;
        size_t start;
        size_t end;

        while (offset < length && logo[offset] != '\n') {
            ++offset;
        }
        line_end = offset;
        if (line_end > line_start && logo[line_end - 1] == '\r') {
            --line_end;
        }
        if (logo_blank_interior_bounds(logo + line_start, line_end - line_start,
                                       &start, &end)) {
            candidate = line_index;
            *interior_start = start;
            *interior_end = end;
        }
        ++line_index;
        if (offset < length && logo[offset] == '\n') {
            ++offset;
        }
    }
    return candidate;
}

typedef struct {
    const char *logo;
    size_t logo_length;
    size_t line_count;
    size_t maximum_width;
    size_t first_line;
    size_t visible_lines;
    size_t source_skip;
    int row_offset;
    int terminal_column;
    int line_width;
    int bar_row;
    int bar_left;
    int bar_width;
    int bar_inside;
    int footer_row;
    int counts_row;
    int footer_left;
    int footer_width;
    int valid;
} LogoLayout;

/* Lay out the logo, its optional interior bar, and the counts below it. */
static void calculate_logo_layout(const Splash *splash, LogoLayout *layout)
{
    int rows = splash->rows > 0 ? splash->rows : 24;
    int columns = splash->columns > 0 ? splash->columns : 80;
    size_t available_rows;
    size_t logo_rows;
    size_t block_height;
    size_t bar_source_line;
    size_t interior_start;
    size_t interior_end;
    size_t visible_source_width;
    size_t visible_source_end;
    int logo_width;

    memset(layout, 0, sizeof(*layout));
    select_logo(splash, rows, columns, &layout->logo, &layout->logo_length);
    layout->row_offset = 2;
    layout->bar_row = -1;
    layout->footer_row = rows - 2;
    layout->counts_row = rows - 1;
    layout->footer_width = columns;
    if (rows < 4 || columns <= 0) {
        layout->footer_row = -1;
        layout->counts_row = -1;
        return;
    }
    if (layout->logo_length == 0) {
        return;
    }

    available_rows = (size_t)(rows - 2);
    logo_rows = available_rows - 2;
    if (logo_rows == 0) {
        return;
    }
    layout->maximum_width = logo_dimensions(layout->logo, layout->logo_length,
                                             &layout->line_count);
    if (layout->line_count == 0 || layout->maximum_width == 0) {
        return;
    }
    bar_source_line = find_logo_bar_line(layout->logo, layout->logo_length,
                                         &interior_start, &interior_end);

    if (layout->line_count > logo_rows) {
        layout->visible_lines = logo_rows;
        /* Keep the bottom border and its interior bar row visible. */
        layout->first_line = bar_source_line != SIZE_MAX ?
                             layout->line_count - logo_rows :
                             (layout->line_count - logo_rows) / 2;
        layout->row_offset = 2;
    } else {
        layout->visible_lines = layout->line_count;
        block_height = layout->line_count + 2;
        layout->row_offset = 2 + (int)((available_rows - block_height) / 2);
    }

    if (layout->maximum_width <= (size_t)columns) {
        layout->terminal_column = (int)(((size_t)columns - layout->maximum_width) / 2);
        layout->line_width = columns - layout->terminal_column;
        logo_width = (int)layout->maximum_width;
    } else {
        layout->source_skip = (layout->maximum_width - (size_t)columns) / 2;
        layout->line_width = columns;
        layout->terminal_column = 0;
        logo_width = columns;
    }
    layout->footer_left = layout->terminal_column;
    layout->footer_width = logo_width;

    visible_source_width = layout->maximum_width <= (size_t)columns ?
                           layout->maximum_width : (size_t)columns;
    visible_source_end = layout->source_skip + visible_source_width;
    if (bar_source_line != SIZE_MAX &&
        bar_source_line >= layout->first_line &&
        bar_source_line < layout->first_line + layout->visible_lines &&
        layout->first_line + layout->visible_lines >= layout->line_count &&
        layout->source_skip <= interior_start - 1 &&
        visible_source_end >= interior_end + 1) {
        layout->bar_row = layout->row_offset +
                          (int)(bar_source_line - layout->first_line);
        layout->bar_left = layout->terminal_column +
                           (int)(interior_start - layout->source_skip);
        layout->bar_width = (int)(interior_end - interior_start);
        layout->bar_inside = 1;
        layout->counts_row = layout->row_offset + (int)layout->visible_lines;
        layout->footer_row = -1;
    } else {
        layout->footer_row = layout->row_offset + (int)layout->visible_lines;
        layout->counts_row = layout->footer_row + 1;
    }
    layout->valid = 1;
}

static void write_centered_text(int row, int left, int width, const char *text,
                                int right_offset)
{
    size_t length;
    int padding = 0;

    if (row < 0 || width <= 0 || right_offset < 0 || right_offset >= width) {
        return;
    }
    length = strlen(text);
    if (length < (size_t)width) {
        padding = (int)(((size_t)width - length) / 2);
    }
    if (padding + right_offset >= width) {
        return;
    }
    cursor_to(row, left + padding + right_offset);
    write_clipped(text, width - padding - right_offset);
}

static void clear_region(int row, int left, int width)
{
    int column;

    if (row < 0 || width <= 0) {
        return;
    }
    cursor_to(row, left);
    for (column = 0; column < width; ++column) {
        fputc(' ', stderr);
    }
}

typedef struct {
    int red;
    int green;
    int blue;
} ProgressColor;

static void write_progress_color(size_t percentage)
{
    static const ProgressColor stops[] = {
        {138, 90, 54},   /* brown */
        {200, 107, 54},  /* orange */
        {242, 193, 78},  /* yellow */
        {168, 224, 99},  /* light green */
        {76, 175, 80},   /* green */
    };
    const size_t stop_count = sizeof(stops) / sizeof(stops[0]);
    ProgressColor color = stops[0];
    size_t scaled;
    size_t index;
    size_t fraction;

    if (percentage >= 100) {
        color = stops[stop_count - 1];
    } else if (percentage > 0) {
        scaled = percentage * (stop_count - 1);
        index = scaled / 100;
        fraction = scaled % 100;
        if (index >= stop_count - 1) {
            color = stops[stop_count - 1];
        } else {
            color.red = stops[index].red +
                        (int)(((stops[index + 1].red - stops[index].red) *
                               (int)fraction) / 100);
            color.green = stops[index].green +
                          (int)(((stops[index + 1].green - stops[index].green) *
                                 (int)fraction) / 100);
            color.blue = stops[index].blue +
                         (int)(((stops[index + 1].blue - stops[index].blue) *
                                (int)fraction) / 100);
        }
    }
    fprintf(stderr, "\033[38;2;%d;%d;%dm", color.red, color.green, color.blue);
}

static void render_progress(Splash *splash, const char *current_directory,
                            size_t entries, size_t directories, int counting,
                            size_t total_entries, size_t animation_step, int complete)
{
    char bar[11];
    char bar_line[32];
    char counts_line[256];
    size_t percentage;
    size_t i;
    int bar_cells = 10;
    int bar_area_width;
    int counts_left;
    int counts_width;
    LogoLayout layout;

    if (current_directory == NULL) {
        current_directory = splash->root;
    }
    if (current_directory == NULL) {
        current_directory = "";
    }
    calculate_logo_layout(splash, &layout);
    bar_area_width = layout.bar_inside ? layout.bar_width : layout.footer_width;
    percentage = splash_percentage(entries, total_entries, counting, complete);
    if (bar_area_width < bar_cells + 7) {
        bar_cells = bar_area_width - 7;
        if (bar_cells < 1) {
            bar_cells = 1;
        }
    }
    for (i = 0; i < (size_t)bar_cells; ++i) {
        int marked = counting && !complete ?
                     i == animation_step % (size_t)bar_cells :
                     i < percentage * (size_t)bar_cells / 100;

        bar[i] = (char)(marked ? '#' : '-');
    }
    bar[(size_t)bar_cells] = '\0';
    snprintf(bar_line, sizeof(bar_line), "[%s] %3zu%%", bar, percentage);
    if (counting && !complete) {
        snprintf(counts_line, sizeof(counts_line),
                 "Counting entries | %zu entries | %zu directories",
                 entries, directories);
    } else {
        snprintf(counts_line, sizeof(counts_line), "%zu entries | %zu directories",
                 entries, directories);
    }
    /* Counts live outside the logo border and may use the full terminal. */
    counts_left = 0;
    counts_width = splash->columns;

    if (splash->rows > 0) {
        const char *title = "TUIDirStat | scanning";

        if (splash->skip_virtual) {
            title = splash->columns >= 60 ?
                    "TUIDirStat | scanning | skipping virtual FS (-a includes)" :
                    "TUIDirStat | skip virtual FS (-a)";
        }
        cursor_to(0, 0);
        fputs("\033[K", stderr);
        write_clipped(title, splash->columns);
    }
    if (splash->rows > 1) {
        cursor_to(1, 0);
        fputs("\033[K", stderr);
        write_clipped("Scanning: ", splash->columns);
        if (splash->columns > 10) {
            write_clipped(current_directory, splash->columns - 10);
        }
    }
    if (layout.bar_inside && layout.bar_row >= 0 && layout.bar_row < splash->rows) {
        /* Clear only the interior, preserving both vertical border characters. */
        clear_region(layout.bar_row, layout.bar_left, layout.bar_width);
        write_progress_color(percentage);
        write_centered_text(layout.bar_row, layout.bar_left,
                            layout.bar_width, bar_line, PROGRESS_BAR_RIGHT_OFFSET);
        fputs("\033[0m", stderr);
    } else if (layout.footer_row >= 0 && layout.footer_row < splash->rows) {
        /* A narrow or very short terminal may not show the complete border. */
        cursor_to(layout.footer_row, 0);
        fputs("\033[K", stderr);
        write_progress_color(percentage);
        write_centered_text(layout.footer_row, layout.footer_left,
                            layout.footer_width, bar_line, PROGRESS_BAR_RIGHT_OFFSET);
        fputs("\033[0m", stderr);
    }
    if (layout.counts_row >= 0 && layout.counts_row < splash->rows) {
        cursor_to(layout.counts_row, 0);
        fputs("\033[K", stderr);
        write_centered_text(layout.counts_row, counts_left, counts_width, counts_line, 0);
    }
    fflush(stderr);
}

static void draw_logo(Splash *splash)
{
    LogoLayout layout;
    const char *logo;
    size_t logo_length;
    size_t offset = 0;
    size_t line_index = 0;

    calculate_logo_layout(splash, &layout);
    if (!layout.valid) {
        return;
    }
    logo = layout.logo;
    logo_length = layout.logo_length;
    while (offset < logo_length &&
           line_index < layout.first_line + layout.visible_lines) {
        size_t start = offset;
        size_t end;

        while (offset < logo_length && logo[offset] != '\n') {
            ++offset;
        }
        end = offset;
        if (end > start && logo[end - 1] == '\r') {
            --end;
        }
        if (line_index >= layout.first_line) {
            cursor_to(layout.row_offset + (int)(line_index - layout.first_line),
                      layout.terminal_column);
            write_logo_line(logo + start, end - start,
                            layout.source_skip, layout.line_width);
        }
        ++line_index;
        if (offset < logo_length && logo[offset] == '\n') {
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
    draw_logo(splash);
    render_progress(splash, current_directory, entries, directories,
                    counting, total_entries, animation_step, complete);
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
    if (splash->logo_two_thirds_owned) {
        free(splash->logo_two_thirds);
    }
    if (splash->logo_half_owned) {
        free(splash->logo_half);
    }
    splash->logo = NULL;
    splash->logo_length = 0;
    splash->logo_two_thirds = NULL;
    splash->logo_two_thirds_length = 0;
    splash->logo_half = NULL;
    splash->logo_half_length = 0;
    splash->logo_owned = 0;
    splash->logo_two_thirds_owned = 0;
    splash->logo_half_owned = 0;
}

void splash_start_with_options(Splash *splash, const char *root, int skip_virtual)
{
    if (splash == NULL) {
        return;
    }
    memset(splash, 0, sizeof(*splash));
    splash->root = root;
    splash->skip_virtual = skip_virtual != 0;
    terminal_size(splash);
    splash->logo = load_logo("logo-ascii-color.txt", &splash->logo_length);
    if (splash->logo != NULL) {
        splash->logo_owned = 1;
    }
    splash->logo_two_thirds = load_logo("logo-ascii-color-two-thirds.txt",
                                        &splash->logo_two_thirds_length);
    if (splash->logo_two_thirds != NULL) {
        splash->logo_two_thirds_owned = 1;
    }
    splash->logo_half = load_logo("logo-ascii-color-half.txt",
                                  &splash->logo_half_length);
    if (splash->logo_half != NULL) {
        splash->logo_half_owned = 1;
    }
    if (splash->logo == NULL && splash->logo_two_thirds == NULL &&
        splash->logo_half == NULL) {
        splash->logo = fallback_logo;
        splash->logo_length = strlen(fallback_logo);
    }
    splash->active = 1;
    setlocale(LC_CTYPE, "");
    redraw_splash(splash, root, 0, 0, 1, 0, 0, 0);
}

void splash_start(Splash *splash, const char *root)
{
    splash_start_with_options(splash, root, 0);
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
