#define _DEFAULT_SOURCE
#define _XOPEN_SOURCE 700

#include "ui.h"
#include "layout.h"
#include "delete.h"
#include "version.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <locale.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <wchar.h>
#include <wctype.h>

#define MIN_COLUMNS 20
#define MIN_ROWS 8
#define ESCAPE_TIMEOUT_MS 40
#define DOUBLE_CLICK_MS 500
#define CONTEXT_MENU_OPTION_COUNT 2
#define CONTEXT_MENU_WIDTH 20
#define CONTEXT_MENU_HEIGHT 4

typedef enum {
    ACTION_NONE,
    ACTION_QUIT,
    ACTION_RESIZE,
    ACTION_RENDER,
    ACTION_TIMEOUT,
    ACTION_UP,
    ACTION_DOWN,
    ACTION_PAGE_UP,
    ACTION_PAGE_DOWN,
    ACTION_HOME,
    ACTION_END,
    ACTION_OPEN,
    ACTION_PARENT,
    ACTION_DELETE,
    ACTION_YES,
    ACTION_CANCEL,
    ACTION_CONTEXT_MENU,
    ACTION_HELP,
    ACTION_MOUSE_PRESS,
    ACTION_MOUSE_RELEASE,
    ACTION_MOUSE_MOVE,
    ACTION_WHEEL_UP,
    ACTION_WHEEL_DOWN
} Action;

typedef struct {
    Action action;
    int x;
    int y;
} Input;

typedef struct {
    int columns;
    int rows;
    int valid;
    Rect treemap;
    Rect list;
    int list_header_y;
    int footer_y;
} UiLayout;

typedef enum {
    LEGEND_DIRECTORY,
    LEGEND_FILE_GREEN,
    LEGEND_FILE_YELLOW,
    LEGEND_FILE_CYAN,
    LEGEND_FILE_MAGENTA,
    LEGEND_FILE_PALETTE,
    LEGEND_LINK,
    LEGEND_INCOMPLETE,
    LEGEND_ERROR,
    LEGEND_SELECTED,
    LEGEND_ITEM_COUNT
} LegendId;

typedef struct {
    int row;
    int x;
    int width;
    LegendId id;
} LegendRegion;

typedef struct {
    Node *current;
    int include_virtual;
    size_t selected;
    size_t list_scroll;
    Rect *rectangles;
    size_t rectangle_count;
    int treemap_error;
    UiLayout layout;
    LegendRegion legend_regions[LEGEND_ITEM_COUNT];
    size_t legend_region_count;
    int hovered_legend;
    int last_click_valid;
    int last_click_x;
    int last_click_y;
    Node *last_click_directory;
    Node *last_click_entry;
    int64_t last_click_time;
    int confirm_delete;
    Node *delete_node;
    size_t delete_index;
    int context_menu_open;
    int context_menu_selected;
    size_t context_menu_index;
    Rect context_menu_rect;
    int details_open;
    Node *details_node;
    int help_open;
    size_t help_scroll;
    char notice[256];
    int64_t notice_expires;
} Ui;

static volatile sig_atomic_t stop_requested = 0;
static volatile sig_atomic_t resize_requested = 0;

static void handle_stop_signal(int signal_number)
{
    (void)signal_number;
    stop_requested = 1;
}

static void handle_resize_signal(int signal_number)
{
    (void)signal_number;
    resize_requested = 1;
}

static int64_t monotonic_milliseconds(void)
{
    struct timespec now;

    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
        return 0;
    }
    return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static int notice_expired(Ui *ui)
{
    if (ui->notice_expires == 0 ||
        monotonic_milliseconds() < ui->notice_expires) {
        return 0;
    }
    ui->notice[0] = '\0';
    ui->notice_expires = 0;
    return 1;
}

static void cursor_to(int row, int column)
{
    printf("\033[%d;%dH", row + 1, column + 1);
}

/* Print UTF-8 without allowing filenames to inject terminal control sequences.
 * Invalid bytes and control characters are made visible. */
static void print_clipped(const char *text, int maximum_width)
{
    size_t length = strlen(text);
    size_t offset = 0;
    int used = 0;
    mbstate_t state;

    if (maximum_width <= 0) {
        return;
    }
    memset(&state, 0, sizeof(state));
    while (offset < length && used < maximum_width) {
        unsigned char byte = (unsigned char)text[offset];

        if (byte < 32 || byte == 127) {
            if (used + 2 > maximum_width) {
                break;
            }
            fputc('^', stdout);
            fputc(byte == 127 ? '?' : byte + 64, stdout);
            used += 2;
            ++offset;
            memset(&state, 0, sizeof(state));
            continue;
        }

        wchar_t wide_character;
        size_t converted = mbrtowc(&wide_character,
                                   text + offset,
                                   length - offset,
                                   &state);
        if (converted == (size_t)-1 || converted == (size_t)-2) {
            if (used + 1 > maximum_width) {
                break;
            }
            fputc('?', stdout);
            ++used;
            ++offset;
            memset(&state, 0, sizeof(state));
            continue;
        }
        if (converted == 0) {
            break;
        }

        int character_width = wcwidth(wide_character);
        if (character_width < 0) {
            if (used + 1 > maximum_width) {
                break;
            }
            fputc('?', stdout);
            ++used;
            offset += converted;
            continue;
        }
        if (used + character_width > maximum_width) {
            break;
        }
        fwrite(text + offset, 1, converted, stdout);
        used += character_width;
        offset += converted;
    }
}

static void draw_text(int row, int column, const char *text, int maximum_width)
{
    if (maximum_width <= 0) {
        return;
    }
    cursor_to(row, column);
    print_clipped(text, maximum_width);
}

static void draw_spaces(int row, int column, int width, const char *style)
{
    cursor_to(row, column);
    fputs(style, stdout);
    for (int i = 0; i < width; ++i) {
        fputc(' ', stdout);
    }
    fputs("\033[0m", stdout);
}

static void compute_layout(UiLayout *layout)
{
    struct winsize size;

    memset(layout, 0, sizeof(*layout));
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &size) == 0 &&
        size.ws_col > 0 && size.ws_row > 0) {
        layout->columns = size.ws_col;
        layout->rows = size.ws_row;
    } else {
        layout->columns = 80;
        layout->rows = 24;
    }
    if (layout->columns < MIN_COLUMNS || layout->rows < MIN_ROWS) {
        return;
    }

    layout->valid = 1;
    int treemap_height = (layout->rows - 5) / 2;
    if (treemap_height < 3) {
        treemap_height = 3;
    }
    layout->treemap = (Rect){0, 2, layout->columns, treemap_height};
    layout->list_header_y = 2 + treemap_height;
    layout->footer_y = layout->rows - 1;
    layout->list = (Rect){
        .x = 0,
        .y = layout->list_header_y + 1,
        .width = layout->columns,
        .height = layout->footer_y - layout->list_header_y - 1,
    };
}

static void ensure_visible(Ui *ui)
{
    size_t count = ui->current->child_count;
    size_t visible = ui->layout.list.height > 0 ? (size_t)ui->layout.list.height : 0;
    size_t maximum_scroll = count > visible ? count - visible : 0;

    if (count == 0) {
        ui->selected = 0;
        ui->list_scroll = 0;
        return;
    }
    if (ui->selected >= count) {
        ui->selected = count - 1;
    }
    if (ui->list_scroll > maximum_scroll) {
        ui->list_scroll = maximum_scroll;
    }
    if (visible == 0) {
        return;
    }
    if (ui->selected < ui->list_scroll) {
        ui->list_scroll = ui->selected;
    } else if (ui->selected >= ui->list_scroll + visible) {
        ui->list_scroll = ui->selected - visible + 1;
    }
}

static int refresh_treemap(Ui *ui)
{
    size_t count = ui->current->child_count;
    uint64_t *sizes = NULL;
    int result = 0;

    if (ui->rectangle_count != count) {
        Rect *new_rectangles = NULL;

        if (count > 0) {
            if (count > SIZE_MAX / sizeof(*new_rectangles)) {
                ui->treemap_error = 1;
                return 0;
            }
            new_rectangles = malloc(count * sizeof(*new_rectangles));
            if (new_rectangles == NULL) {
                ui->treemap_error = 1;
                return 0;
            }
        }
        free(ui->rectangles);
        ui->rectangles = new_rectangles;
        ui->rectangle_count = count;
    }
    if (count == 0) {
        ui->treemap_error = 0;
        return 1;
    }
    if (count > SIZE_MAX / sizeof(*sizes)) {
        ui->treemap_error = 1;
        return 0;
    }
    sizes = malloc(count * sizeof(*sizes));
    if (sizes == NULL) {
        ui->treemap_error = 1;
        return 0;
    }
    for (size_t i = 0; i < count; ++i) {
        sizes[i] = ui->current->children[i]->total_size;
    }
    result = treemap_layout(sizes, count, ui->layout.treemap, ui->rectangles);
    free(sizes);
    ui->treemap_error = result != 0;
    return result == 0;
}

static const char *node_style(const Node *node, size_t index, int selected)
{
    if (selected) {
        return "\033[30;47m";
    }
    if (node->scan_error != 0) {
        return "\033[37;41m";
    }
    if (node->size_incomplete) {
        return "\033[30;43m";
    }
    switch (node->type) {
    case NODE_DIRECTORY:
        return "\033[37;44m";
    case NODE_SYMLINK:
        return "\033[37;45m";
    case NODE_OTHER:
        return "\033[30;43m";
    case NODE_ERROR:
        return "\033[37;41m";
    case NODE_FILE:
    default:
        switch (index % 4) {
        case 0:
            return "\033[30;42m";
        case 1:
            return "\033[30;43m";
        case 2:
            return "\033[30;46m";
        default:
            return "\033[30;45m";
        }
    }
}

static const char *border_style(const Node *node, int selected)
{
    if (selected) {
        return "\033[1;37;40m";
    }
    if (node->scan_error != 0 || node->type == NODE_ERROR) {
        return "\033[1;31;40m";
    }
    if (node->size_incomplete) {
        return "\033[1;33;40m";
    }
    switch (node->type) {
    case NODE_DIRECTORY:
        return "\033[1;36;40m";
    case NODE_SYMLINK:
        return "\033[1;35;40m";
    case NODE_OTHER:
        return "\033[1;33;40m";
    case NODE_FILE:
    default:
        return "\033[1;32;40m";
    }
}

static void draw_border(Rect rectangle, const Node *node, int selected)
{
    const char *style = border_style(node, selected);

    if (rectangle.width == 1 || rectangle.height == 1) {
        for (int row = 0; row < rectangle.height; ++row) {
            cursor_to(rectangle.y + row, rectangle.x);
            fputs(style, stdout);
            if (rectangle.width == 1 && rectangle.height == 1) {
                fputs("┼", stdout);
            } else if (rectangle.height == 1) {
                for (int column = 0; column < rectangle.width; ++column) {
                    fputs("─", stdout);
                }
            } else {
                fputs("│", stdout);
            }
            fputs("\033[0m", stdout);
        }
        return;
    }

    cursor_to(rectangle.y, rectangle.x);
    fputs(style, stdout);
    fputs("┌", stdout);
    for (int column = 1; column < rectangle.width - 1; ++column) {
        fputs("─", stdout);
    }
    fputs("┐\033[0m", stdout);

    for (int row = 1; row < rectangle.height - 1; ++row) {
        cursor_to(rectangle.y + row, rectangle.x);
        fputs(style, stdout);
        fputs("│\033[0m", stdout);
        cursor_to(rectangle.y + row, rectangle.x + rectangle.width - 1);
        fputs(style, stdout);
        fputs("│\033[0m", stdout);
    }

    if (rectangle.height > 1) {
        cursor_to(rectangle.y + rectangle.height - 1, rectangle.x);
        fputs(style, stdout);
        fputs("└", stdout);
        for (int column = 1; column < rectangle.width - 1; ++column) {
            fputs("─", stdout);
        }
        fputs("┘\033[0m", stdout);
    }
}

static char node_type_marker(const Node *node)
{
    if (node->scan_error != 0) {
        return '!';
    }
    if (node->size_incomplete) {
        return '~';
    }
    switch (node->type) {
    case NODE_DIRECTORY:
        return 'D';
    case NODE_FILE:
        return 'F';
    case NODE_SYMLINK:
        return 'L';
    case NODE_OTHER:
        return 'O';
    case NODE_ERROR:
        return '!';
    }
    return '?';
}

static const char *node_type_name(const Node *node)
{
    switch (node->type) {
    case NODE_DIRECTORY:
        return "Directory";
    case NODE_FILE:
        return "Regular file";
    case NODE_SYMLINK:
        return "Symbolic link";
    case NODE_OTHER:
        return "Other";
    case NODE_ERROR:
        return "Error";
    }
    return "Unknown";
}

static void draw_list_type_block(int row, const Node *node, size_t index)
{
    cursor_to(row, 2);
    /* Reset reverse video so the type keeps its legend color when selected. */
    fputs("\033[0m", stdout);
    fputs(node_style(node, index, 0), stdout);
    fputc(node_type_marker(node), stdout);
    fputs("\033[0m", stdout);
}

static void draw_treemap(Ui *ui)
{
    Node *directory = ui->current;

    for (size_t i = 0; i < directory->child_count; ++i) {
        Rect rectangle = ui->rectangles[i];
        Node *node = directory->children[i];
        const char *style;
        char size[32];

        if (rectangle.width <= 0 || rectangle.height <= 0) {
            continue;
        }
        style = node_style(node, i, i == ui->selected);
        for (int row = 0; row < rectangle.height; ++row) {
            draw_spaces(rectangle.y + row, rectangle.x, rectangle.width, style);
        }
        draw_border(rectangle, node, i == ui->selected);
        if (rectangle.width >= 5 && rectangle.height >= 3) {
            int label_width = rectangle.width - 2;

            cursor_to(rectangle.y + 1, rectangle.x + 1);
            fputs(style, stdout);
            print_clipped(node->name, label_width);
            if (rectangle.height >= 4 && label_width >= 8) {
                human_size(node->total_size, size, sizeof(size));
                cursor_to(rectangle.y + 2, rectangle.x + 1);
                fputs(style, stdout);
                print_clipped(size, label_width);
            }
            fputs("\033[0m", stdout);
        }
    }
    if (directory->child_count == 0) {
        if (directory->scan_error != 0 || directory->size_incomplete) {
            draw_text(ui->layout.treemap.y, 1, "Directory unavailable or incomplete",
                      ui->layout.treemap.width - 2);
        } else {
            draw_text(ui->layout.treemap.y, 1, "Empty directory",
                      ui->layout.treemap.width - 2);
        }
    } else if (ui->treemap_error) {
        draw_text(ui->layout.treemap.y, 1,
                  "Treemap layout unavailable; use the list below",
                  ui->layout.treemap.width - 2);
    }
}

typedef struct {
    LegendId id;
    const char *style;
    const char *block;
    const char *label;
    const char *tooltip;
    int space_after;
} LegendItem;

static const LegendItem legend_items[LEGEND_ITEM_COUNT] = {
    [LEGEND_DIRECTORY] = {
        .id = LEGEND_DIRECTORY,
        .style = "\033[37;44m",
        .block = " ",
        .label = "D=Dir",
        .tooltip = "Blue: directory entry.",
        .space_after = 1,
    },
    [LEGEND_FILE_GREEN] = {
        .id = LEGEND_FILE_GREEN,
        .style = "\033[30;42m",
        .block = "G",
        .label = "",
        .tooltip = "Green file color (cycle position 1); visual only.",
        .space_after = 0,
    },
    [LEGEND_FILE_YELLOW] = {
        .id = LEGEND_FILE_YELLOW,
        .style = "\033[30;43m",
        .block = "Y",
        .label = "",
        .tooltip = "Yellow file color (cycle position 2); visual only.",
        .space_after = 0,
    },
    [LEGEND_FILE_CYAN] = {
        .id = LEGEND_FILE_CYAN,
        .style = "\033[30;46m",
        .block = "C",
        .label = "",
        .tooltip = "Cyan file color (cycle position 3); visual only.",
        .space_after = 0,
    },
    [LEGEND_FILE_MAGENTA] = {
        .id = LEGEND_FILE_MAGENTA,
        .style = "\033[30;45m",
        .block = "M",
        .label = "",
        .tooltip = "Magenta file color (cycle position 4); not a link.",
        .space_after = 0,
    },
    [LEGEND_FILE_PALETTE] = {
        .id = LEGEND_FILE_PALETTE,
        .style = "",
        .block = "",
        .label = "=File colors",
        .tooltip = "Regular-file colors cycle G/Y/C/M for visual distinction only.",
        .space_after = 1,
    },
    [LEGEND_LINK] = {
        .id = LEGEND_LINK,
        .style = "\033[37;45m",
        .block = " ",
        .label = "L=Link",
        .tooltip = "Magenta: symbolic link; targets are not followed.",
        .space_after = 1,
    },
    [LEGEND_INCOMPLETE] = {
        .id = LEGEND_INCOMPLETE,
        .style = "\033[30;43m",
        .block = " ",
        .label = "~=Incomplete/other",
        .tooltip = "Yellow: incomplete size information or another entry type.",
        .space_after = 1,
    },
    [LEGEND_ERROR] = {
        .id = LEGEND_ERROR,
        .style = "\033[37;41m",
        .block = " ",
        .label = "!=Error",
        .tooltip = "Red: entry could not be scanned.",
        .space_after = 1,
    },
    [LEGEND_SELECTED] = {
        .id = LEGEND_SELECTED,
        .style = "\033[30;47m",
        .block = " ",
        .label = "S=Selected",
        .tooltip = "White: selected entry; also shown by reverse video.",
        .space_after = 0,
    },
};

static void draw_legend_entry(Ui *ui, int row, int *column, int maximum_width,
                              const LegendItem *item)
{
    int start = *column;
    int block_length = (int)strlen(item->block);
    int label_length = (int)strlen(item->label);
    int full_width = block_length + label_length + item->space_after;
    int available = maximum_width - start;
    int visible_width;

    if (start >= maximum_width || full_width <= 0 || available <= 0) {
        return;
    }
    visible_width = full_width < available ? full_width : available;
    if (ui->legend_region_count < (size_t)LEGEND_ITEM_COUNT) {
        ui->legend_regions[ui->legend_region_count++] = (LegendRegion){
            .row = row,
            .x = start,
            .width = visible_width,
            .id = item->id,
        };
    }

    if (block_length > 0) {
        int block_width = block_length < visible_width ? block_length : visible_width;

        cursor_to(row, start);
        if (item->style[0] != '\0') {
            fputs(item->style, stdout);
        }
        print_clipped(item->block, block_width);
        if (item->style[0] != '\0') {
            fputs("\033[0m", stdout);
        }
    }
    if (label_length > 0 && visible_width > block_length) {
        draw_text(row, start + block_length, item->label, visible_width - block_length);
    }
    if (item->space_after != 0 && visible_width > block_length + label_length) {
        draw_text(row, start + block_length + label_length, " ", 1);
    }
    *column = start + visible_width;
}

static int legend_hit_test(const Ui *ui, int x, int y)
{
    for (size_t i = 0; i < ui->legend_region_count; ++i) {
        const LegendRegion *region = &ui->legend_regions[i];

        if (region->row == y && x >= region->x && x < region->x + region->width) {
            return region->id;
        }
    }
    return -1;
}

static void draw_tooltip(Ui *ui)
{
    const char *text;

    if (ui->confirm_delete || ui->context_menu_open || ui->details_open ||
        ui->help_open || ui->hovered_legend < 0 ||
        ui->hovered_legend >= LEGEND_ITEM_COUNT) {
        return;
    }
    text = legend_items[ui->hovered_legend].tooltip;
    draw_text(ui->layout.footer_y, 0, "Tooltip: ", ui->layout.columns);
    if (ui->layout.columns > 9) {
        draw_text(ui->layout.footer_y, 9, text, ui->layout.columns - 9);
    }
}

static void draw_legend(Ui *ui)
{
    int row = ui->layout.list_header_y;
    int columns = ui->layout.columns;
    int column = columns < 8 ? columns : 8;

    ui->legend_region_count = 0;
    draw_text(row, 0, "Legend: ", columns);
    for (size_t i = 0; i < sizeof(legend_items) / sizeof(legend_items[0]); ++i) {
        draw_legend_entry(ui, row, &column, columns, &legend_items[i]);
    }
}

static void format_modification_date(const Node *node, char *buffer, size_t buffer_size)
{
    struct tm local_time;

    if (!node->modification_time_valid ||
        localtime_r(&node->modification_time, &local_time) == NULL ||
        strftime(buffer, buffer_size, "%Y-%m-%d", &local_time) == 0) {
        snprintf(buffer, buffer_size, "----------");
    }
}

static void format_modification_timestamp(const Node *node, char *buffer,
                                          size_t buffer_size)
{
    struct tm local_time;

    if (!node->modification_time_valid ||
        localtime_r(&node->modification_time, &local_time) == NULL ||
        strftime(buffer, buffer_size, "%Y-%m-%d %H:%M:%S", &local_time) == 0) {
        snprintf(buffer, buffer_size, "----------");
    }
}

static void draw_list(Ui *ui)
{
    size_t count = ui->current->child_count;
    size_t visible = ui->layout.list.height > 0 ? (size_t)ui->layout.list.height : 0;

    draw_legend(ui);
    if (count == 0) {
        const char *message = ui->current->scan_error != 0 ? "Directory unreadable" :
                              ui->current->size_incomplete ? "Directory contents incomplete" :
                              "(empty directory)";
        draw_text(ui->layout.list.y, 2, message, ui->layout.columns - 2);
        return;
    }

    for (size_t row = 0; row < visible; ++row) {
        size_t index = ui->list_scroll + row;
        Node *node;
        char size[32];
        char date[32];
        char prefix[64];
        int prefix_length;
        int selected;
        /* Keep at least eight columns for the name on narrow terminals. */
        int show_date = ui->layout.columns >= 36;

        if (index >= count) {
            break;
        }
        node = ui->current->children[index];
        selected = index == ui->selected;
        human_size(node->total_size, size, sizeof(size));
        format_modification_date(node, date, sizeof(date));
        if (show_date) {
            prefix_length = snprintf(prefix, sizeof(prefix), "%c %c %10s  %s  ",
                                     selected ? '>' : ' ', node_type_marker(node), size, date);
        } else {
            prefix_length = snprintf(prefix, sizeof(prefix), "%c %c %10s  ",
                                     selected ? '>' : ' ', node_type_marker(node), size);
        }
        if (prefix_length < 0) {
            continue;
        }
        if ((size_t)prefix_length >= sizeof(prefix)) {
            prefix_length = (int)sizeof(prefix) - 1;
        }

        cursor_to(ui->layout.list.y + (int)row, 0);
        if (selected) {
            fputs("\033[7m", stdout);
        }
        for (int column = 0; column < ui->layout.columns; ++column) {
            fputc(' ', stdout);
        }
        cursor_to(ui->layout.list.y + (int)row, 0);
        print_clipped(prefix, ui->layout.columns);
        if (prefix_length < ui->layout.columns) {
            print_clipped(node->name, ui->layout.columns - prefix_length);
        }
        draw_list_type_block(ui->layout.list.y + (int)row, node, index);
        if (selected) {
            fputs("\033[0m", stdout);
        }
    }
}

static void draw_popup_frame(Rect rectangle, int filled)
{
    const char *fill_style = filled ? "\033[47;30m" : "\033[0m";

    if (rectangle.width < 2 || rectangle.height < 2) {
        return;
    }
    for (int row = 0; row < rectangle.height; ++row) {
        draw_spaces(rectangle.y + row, rectangle.x, rectangle.width, fill_style);
    }

    cursor_to(rectangle.y, rectangle.x);
    fputs("\033[1;30;47m┌", stdout);
    for (int column = 1; column < rectangle.width - 1; ++column) {
        fputs("─", stdout);
    }
    fputs("┐\033[0m", stdout);
    for (int row = 1; row < rectangle.height - 1; ++row) {
        cursor_to(rectangle.y + row, rectangle.x);
        fputs("\033[1;30;47m│\033[0m", stdout);
        cursor_to(rectangle.y + row, rectangle.x + rectangle.width - 1);
        fputs("\033[1;30;47m│\033[0m", stdout);
    }
    cursor_to(rectangle.y + rectangle.height - 1, rectangle.x);
    fputs("\033[1;30;47m└", stdout);
    for (int column = 1; column < rectangle.width - 1; ++column) {
        fputs("─", stdout);
    }
    fputs("┘\033[0m", stdout);
}

static void draw_context_menu(Ui *ui)
{
    static const char *const labels[CONTEXT_MENU_OPTION_COUNT] = {
        "Delete", "Details"
    };
    Rect rectangle = ui->context_menu_rect;

    draw_popup_frame(rectangle, 1);
    for (size_t i = 0; i < CONTEXT_MENU_OPTION_COUNT; ++i) {
        int selected = ui->context_menu_selected == (int)i;
        const char *style = selected ? "\033[37;40m" : "\033[30;47m";
        int row = rectangle.y + 1 + (int)i;

        draw_spaces(row, rectangle.x + 1, rectangle.width - 2, style);
        fputs(style, stdout);
        draw_text(row, rectangle.x + 2, labels[i], rectangle.width - 4);
        fputs("\033[0m", stdout);
    }
}

static void draw_detail_line(Rect dialog, int row, const char *text)
{
    if (row > dialog.y && row < dialog.y + dialog.height - 1) {
        fputs("\033[30;47m", stdout);
        draw_text(row, dialog.x + 1, text, dialog.width - 2);
        fputs("\033[0m", stdout);
    }
}

static void draw_detail_title(Rect dialog, int row, const char *text)
{
    if (row > dialog.y && row < dialog.y + dialog.height - 1) {
        fputs("\033[1;30;47m", stdout);
        draw_text(row, dialog.x + 1, text, dialog.width - 2);
        fputs("\033[0m", stdout);
    }
}

static void draw_details_dialog(Ui *ui)
{
    Node *node = ui->details_node;
    Rect dialog;
    char size[32];
    char timestamp[32];
    char line[1024];
    int width = ui->layout.columns - 4;
    int height = 12;
    int row;

    if (node == NULL) {
        return;
    }
    if (width > 64) {
        width = 64;
    }
    if (width < 20) {
        width = ui->layout.columns;
    }
    if (height > ui->layout.rows - 2) {
        height = ui->layout.rows - 2;
    }
    if (height < 4) {
        height = 4;
    }
    dialog = (Rect){
        .x = (ui->layout.columns - width) / 2,
        .y = (ui->layout.rows - height) / 2,
        .width = width,
        .height = height,
    };
    draw_popup_frame(dialog, 1);
    row = dialog.y + 1;
    draw_detail_title(dialog, row++, "Details");
    /* Keep the title visually separate from the metadata. */
    ++row;
    snprintf(line, sizeof(line), "Name: %s", node->name);
    draw_detail_line(dialog, row++, line);
    snprintf(line, sizeof(line), "Path: %s", node->path);
    draw_detail_line(dialog, row++, line);
    snprintf(line, sizeof(line), "Type: %s", node_type_name(node));
    draw_detail_line(dialog, row++, line);
    human_size(node->total_size, size, sizeof(size));
    snprintf(line, sizeof(line), "Size: %s (%llu bytes)", size,
             (unsigned long long)node->total_size);
    draw_detail_line(dialog, row++, line);
    format_modification_timestamp(node, timestamp, sizeof(timestamp));
    snprintf(line, sizeof(line), "Modified: %s", timestamp);
    draw_detail_line(dialog, row++, line);
    snprintf(line, sizeof(line), "Device: %llu  Inode: %llu",
             (unsigned long long)node->dev, (unsigned long long)node->ino);
    draw_detail_line(dialog, row++, line);
    if (node->type == NODE_DIRECTORY) {
        snprintf(line, sizeof(line), "Entries: %zu", node->child_count);
        draw_detail_line(dialog, row++, line);
    }
    if (node->scan_error != 0) {
        snprintf(line, sizeof(line), "Status: %s", strerror(node->scan_error));
    } else if (node->size_incomplete) {
        snprintf(line, sizeof(line), "Status: incomplete sizes");
    } else {
        snprintf(line, sizeof(line), "Status: OK");
    }
    draw_detail_line(dialog, row, line);
}

static const char *const help_text_lines[] = {
    "Key bindings",
    "Up/Down, k/j       Move selection",
    "Home/End, g/G      First/last entry",
    "Page Up/Down, b/f  Scroll one page",
    "Enter/Right/l      Open directory/view file",
    "Backspace/Left/h   Parent directory",
    "d/Delete           Delete (confirms first)",
    "Mouse click        Select entry",
    "Mouse double-click Open directory/view file",
    "Mouse right-click  Delete/Details menu",
    "Mouse wheel        Move selection",
    "? / F1             Show this help",
    "q/Ctrl-C quit; Ctrl-L redraw",
    "",
    "About",
    "Apparent bytes; hidden files included.",
    "Symbolic links are not followed.",
    "Virtual filesystems skipped by default.",
    "Use -a to include them.",
    "Delete always asks for confirmation.",
    "Graphical file viewing uses the system viewer.",
};
#define HELP_TEXT_COUNT (sizeof(help_text_lines) / sizeof(help_text_lines[0]))

static void draw_help_text(Rect dialog, int row, int column, int width,
                           const char *text, int bold)
{
    if (row <= dialog.y || row >= dialog.y + dialog.height - 1 || width <= 0) {
        return;
    }
    fputs(bold ? "\033[1;30;47m" : "\033[30;47m", stdout);
    draw_text(row, column, text, width);
    fputs("\033[0m\033[47;30m", stdout);
}

static Rect help_dialog_rect(const Ui *ui)
{
    int width = ui->layout.columns;
    int height = ui->layout.rows;

    if (width > 80) {
        width = 80;
    }
    if (height > 26) {
        height = 26;
    }
    if (width < 20) {
        width = ui->layout.columns;
    }
    if (height < 6) {
        height = 6;
    }
    return (Rect){
        .x = (ui->layout.columns - width) / 2,
        .y = (ui->layout.rows - height) / 2,
        .width = width,
        .height = height,
    };
}

static int help_visible_rows(const Ui *ui)
{
    int visible = help_dialog_rect(ui).height - 6;

    return visible > 0 ? visible : 0;
}

static size_t help_max_scroll(const Ui *ui)
{
    size_t visible = (size_t)help_visible_rows(ui);

    return HELP_TEXT_COUNT > visible ? HELP_TEXT_COUNT - visible : 0;
}

static void clamp_help_scroll(Ui *ui)
{
    size_t maximum = help_max_scroll(ui);

    if (ui->help_scroll > maximum) {
        ui->help_scroll = maximum;
    }
}

static void draw_help_dialog(Ui *ui)
{
    Rect dialog = help_dialog_rect(ui);
    char version[128];
    char footer[128];
    int visible = help_visible_rows(ui);
    size_t maximum;
    int row;

    clamp_help_scroll(ui);
    maximum = help_max_scroll(ui);
    snprintf(version, sizeof(version), "tuidirstat %s  |  directory size explorer",
             TUIDIRSTAT_VERSION);
    draw_popup_frame(dialog, 1);
    fputs("\033[47;30m", stdout);

    draw_help_text(dialog, dialog.y + 1, dialog.x + 1, dialog.width - 2,
                   "Help", 1);
    draw_help_text(dialog, dialog.y + 2, dialog.x + 1, dialog.width - 2,
                   version, 0);
    for (row = 0; row < visible &&
                ui->help_scroll + (size_t)row < HELP_TEXT_COUNT; ++row) {
        const char *text = help_text_lines[ui->help_scroll + (size_t)row];
        int bold = strcmp(text, "Key bindings") == 0 || strcmp(text, "About") == 0;

        draw_help_text(dialog, dialog.y + 4 + row, dialog.x + 1,
                       dialog.width - 2, text, bold);
    }

    if (maximum > 0) {
        snprintf(footer, sizeof(footer),
                 "Up/Down scroll  Home/End  Enter/Esc close");
    } else {
        snprintf(footer, sizeof(footer), "Enter/Esc/? close help");
    }
    draw_help_text(dialog, dialog.y + dialog.height - 2, dialog.x + 1,
                   dialog.width - 2, footer, 0);
    fputs("\033[0m", stdout);
}

static void draw_delete_confirmation(Ui *ui)
{
    char prompt[512];

    if (ui->delete_node->type == NODE_DIRECTORY) {
        snprintf(prompt, sizeof(prompt), "Delete directory '%s' recursively? ",
                 ui->delete_node->name);
    } else {
        snprintf(prompt, sizeof(prompt), "Delete '%s'? ", ui->delete_node->name);
    }
    draw_text(1, 0, prompt, ui->layout.columns);
}

static void render(Ui *ui)
{
    char size[32];
    char status[512];
    int confirming = ui->confirm_delete && ui->delete_node != NULL;

    compute_layout(&ui->layout);
    fputs("\033[H\033[2J", stdout);
    if (!ui->layout.valid) {
        draw_text(0, 0, "Terminal too small", ui->layout.columns);
        if (ui->layout.rows > 1) {
            draw_text(1, 0, "Need at least 20 columns by 8 rows; q quits",
                      ui->layout.columns);
        }
        fflush(stdout);
        return;
    }

    ensure_visible(ui);
    draw_text(0, 0, "tuidirstat  ", ui->layout.columns);
    draw_text(0, 12, ui->current->path, ui->layout.columns - 12);
    if (confirming) {
        draw_delete_confirmation(ui);
    } else {
        human_size(ui->current->total_size, size, sizeof(size));
        snprintf(status, sizeof(status), "Total: %s  Entries: %zu%s",
                 size, ui->current->child_count,
                 ui->current->size_incomplete ? "  [incomplete sizes]" : "");
        if (ui->current->scan_error != 0) {
            size_t used = strlen(status);
            if (used < sizeof(status)) {
                snprintf(status + used, sizeof(status) - used, "  [%s]",
                         strerror(ui->current->scan_error));
            }
        }
        if (ui->notice[0] != '\0') {
            size_t used = strlen(status);
            if (used < sizeof(status)) {
                snprintf(status + used, sizeof(status) - used, "  [%s]", ui->notice);
            }
        }
        draw_text(1, 0, status, ui->layout.columns);
    }

    if (refresh_treemap(ui)) {
        draw_treemap(ui);
    } else {
        draw_text(ui->layout.treemap.y, 1, "Treemap layout unavailable",
                  ui->layout.treemap.width - 2);
    }
    draw_list(ui);
    if (confirming) {
        draw_text(ui->layout.footer_y, 0,
                  "y confirm deletion; any other key cancels", ui->layout.columns);
    } else if (ui->context_menu_open) {
        draw_text(ui->layout.footer_y, 0,
                  "arrows choose  Enter select  Esc close", ui->layout.columns);
    } else if (ui->details_open) {
        draw_text(ui->layout.footer_y, 0, "Enter/Esc close details",
                  ui->layout.columns);
    } else if (ui->help_open) {
        draw_text(ui->layout.footer_y, 0,
                  "Up/Down scroll  Enter/Esc/? close help", ui->layout.columns);
    } else {
        draw_text(ui->layout.footer_y, 0,
                  "q quit  d delete  Enter open  Backspace parent  arrows select  ? help  mouse",
                  ui->layout.columns);
    }
    draw_tooltip(ui);
    if (ui->context_menu_open && !confirming) {
        draw_context_menu(ui);
    }
    if (ui->details_open && !confirming) {
        draw_details_dialog(ui);
    }
    if (ui->help_open && !confirming) {
        draw_help_dialog(ui);
    }
    fflush(stdout);
}

static int rectangle_contains(Rect rectangle, int x, int y)
{
    return rectangle.width > 0 && rectangle.height > 0 &&
           x >= rectangle.x && y >= rectangle.y &&
           (int64_t)x < (int64_t)rectangle.x + rectangle.width &&
           (int64_t)y < (int64_t)rectangle.y + rectangle.height;
}

static int entry_at(Ui *ui, int x, int y, size_t *index)
{
    if (rectangle_contains(ui->layout.list, x, y)) {
        size_t list_index = ui->list_scroll + (size_t)(y - ui->layout.list.y);

        if (list_index >= ui->current->child_count) {
            return 0;
        }
        *index = list_index;
        return 1;
    }
    if (!ui->treemap_error && ui->rectangle_count == ui->current->child_count) {
        for (size_t i = 0; i < ui->current->child_count; ++i) {
            if (rectangle_contains(ui->rectangles[i], x, y)) {
                *index = i;
                return 1;
            }
        }
    }
    return 0;
}

static void view_file(Ui *ui, const Node *node);

static void open_selected(Ui *ui)
{
    if (ui->selected < ui->current->child_count) {
        Node *child = ui->current->children[ui->selected];
        if (child->type == NODE_DIRECTORY && child->scan_error == 0) {
            ui->current = child;
            ui->selected = 0;
            ui->list_scroll = 0;
        } else if (child->type == NODE_FILE) {
            view_file(ui, child);
        }
    }
}

static void go_parent(Ui *ui)
{
    Node *child = ui->current;
    Node *parent = child->parent;

    if (parent == NULL) {
        return;
    }
    for (size_t i = 0; i < parent->child_count; ++i) {
        if (parent->children[i] == child) {
            ui->selected = i;
            break;
        }
    }
    ui->current = parent;
    ui->list_scroll = 0;
    ensure_visible(ui);
}

static void move_selection(Ui *ui, size_t amount, int forwards)
{
    size_t count = ui->current->child_count;

    if (count == 0) {
        return;
    }
    if (ui->selected >= count) {
        ui->selected = count - 1;
    }
    if (forwards) {
        if (amount >= count - 1 - ui->selected) {
            ui->selected = count - 1;
        } else {
            ui->selected += amount;
        }
    } else if (amount > ui->selected) {
        ui->selected = 0;
    } else {
        ui->selected -= amount;
    }
}

static void recompute_sizes(Node *directory)
{
    Node *node = directory;

    while (node != NULL && node->type == NODE_DIRECTORY) {
        uint64_t total = 0;
        int incomplete = node->scan_error != 0;

        for (size_t i = 0; i < node->child_count; ++i) {
            Node *child = node->children[i];
            if (child->scan_error != 0 || child->size_incomplete) {
                incomplete = 1;
            }
            if (UINT64_MAX - total < child->total_size) {
                total = UINT64_MAX;
                incomplete = 1;
            } else {
                total += child->total_size;
            }
        }
        node->total_size = total;
        node->size_incomplete = incomplete;
        node = node->parent;
    }
}

static void remove_child(Node *parent, size_t index)
{
    Node *child = parent->children[index];

    child->parent = NULL;
    memmove(parent->children + index, parent->children + index + 1,
            (parent->child_count - index - 1) * sizeof(*parent->children));
    --parent->child_count;
    parent->children[parent->child_count] = NULL;
    node_free(child);
}

static int refresh_current(Ui *ui, char *error, size_t error_size)
{
    Node *current = ui->current;
    ScanOptions options = {.include_virtual = ui->include_virtual};
    Node *fresh = scan_directory_with_options(current->path, &options,
                                               error, error_size);
    Node **old_children;
    size_t old_count;

    if (fresh == NULL) {
        return -1;
    }
    if (fresh->dev != current->dev || fresh->ino != current->ino) {
        node_free(fresh);
        if (error != NULL && error_size > 0) {
            snprintf(error, error_size, "directory changed while refreshing");
        }
        return -1;
    }

    old_children = current->children;
    old_count = current->child_count;
    for (size_t i = 0; i < old_count; ++i) {
        old_children[i]->parent = NULL;
    }
    for (size_t i = 0; i < old_count; ++i) {
        node_free(old_children[i]);
    }
    free(old_children);

    current->children = fresh->children;
    current->child_count = fresh->child_count;
    current->child_capacity = fresh->child_capacity;
    for (size_t i = 0; i < current->child_count; ++i) {
        current->children[i]->parent = current;
    }
    current->total_size = fresh->total_size;
    current->scan_error = fresh->scan_error;
    current->size_incomplete = fresh->size_incomplete;
    fresh->children = NULL;
    fresh->child_count = 0;
    fresh->child_capacity = 0;
    node_free(fresh);

    recompute_sizes(current);
    if (ui->selected >= current->child_count) {
        ui->selected = current->child_count > 0 ? current->child_count - 1 : 0;
    }
    return 0;
}

static void set_notice(Ui *ui, const char *text)
{
    size_t length = strlen(text);

    if (length >= sizeof(ui->notice)) {
        length = sizeof(ui->notice) - 1;
    }
    memcpy(ui->notice, text, length);
    ui->notice[length] = '\0';
    ui->notice_expires = 0;
}

static void set_timed_notice(Ui *ui, const char *text, int duration_ms)
{
    set_notice(ui, text);
    ui->notice_expires = monotonic_milliseconds() + duration_ms;
}

static int graphical_session(void)
{
    const char *display = getenv("DISPLAY");
    const char *wayland = getenv("WAYLAND_DISPLAY");

    return (display != NULL && display[0] != '\0') ||
           (wayland != NULL && wayland[0] != '\0');
}

static int launch_viewer(const char *path)
{
    pid_t intermediate = fork();
    int status;
    pid_t waited;

    if (intermediate < 0) {
        return -1;
    }
    if (intermediate == 0) {
        pid_t viewer = fork();
        int null_fd;

        if (viewer < 0) {
            _exit(127);
        }
        if (viewer > 0) {
            _exit(0);
        }
        (void)setsid();
        null_fd = open("/dev/null", O_RDWR);
        if (null_fd >= 0) {
            if (dup2(null_fd, STDIN_FILENO) < 0 ||
                dup2(null_fd, STDOUT_FILENO) < 0 ||
                dup2(null_fd, STDERR_FILENO) < 0) {
                _exit(127);
            }
            if (null_fd > STDERR_FILENO) {
                close(null_fd);
            }
        }
        execlp("xdg-open", "xdg-open", path, (char *)NULL);
        _exit(127);
    }

    do {
        waited = waitpid(intermediate, &status, 0);
    } while (waited < 0 && errno == EINTR);
    if (waited < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        return -1;
    }
    return 0;
}

static void view_file(Ui *ui, const Node *node)
{
    if (node == NULL) {
        return;
    }
    if (!graphical_session()) {
        set_timed_notice(ui, "file can't be viewed in a non-graphical session", 2000);
        return;
    }
    if (launch_viewer(node->path) != 0) {
        set_timed_notice(ui, "file can't be viewed: could not open viewer", 2000);
        return;
    }
    set_notice(ui, "");
}

static void append_notice(Ui *ui, const char *text)
{
    size_t used = strlen(ui->notice);
    size_t length = strlen(text);

    if (used >= sizeof(ui->notice)) {
        return;
    }
    if (length > sizeof(ui->notice) - used - 1) {
        length = sizeof(ui->notice) - used - 1;
    }
    memcpy(ui->notice + used, text, length);
    ui->notice[used + length] = '\0';
}

static void delete_selected(Ui *ui)
{
    Node *node = ui->delete_node;
    size_t index = ui->delete_index;
    char error[256];
    char refresh_error[256];
    char message[512];
    struct stat status;
    int failed = 0;

    ui->confirm_delete = 0;
    ui->delete_node = NULL;
    ui->last_click_valid = 0;
    if (node == NULL || ui->current == NULL || index >= ui->current->child_count ||
        ui->current->children[index] != node) {
        set_notice(ui, "delete cancelled: entry is no longer selected");
        return;
    }

    if (lstat(node->path, &status) != 0) {
        snprintf(error, sizeof(error), "%s", strerror(errno));
        failed = 1;
    } else if (status.st_dev != node->dev || status.st_ino != node->ino) {
        snprintf(error, sizeof(error), "entry changed; refusing to delete");
        failed = 1;
    } else if (delete_path(node->path, error, sizeof(error)) != 0) {
        failed = 1;
    }

    if (!failed) {
        snprintf(message, sizeof(message), "deleted '%s'", node->name);
        set_notice(ui, message);
        remove_child(ui->current, index);
    } else {
        snprintf(message, sizeof(message), "delete failed: %s", error);
        set_notice(ui, message);
        if (refresh_current(ui, refresh_error, sizeof(refresh_error)) == 0) {
            append_notice(ui, "; view refreshed");
        } else {
            snprintf(message, sizeof(message), "; refresh failed: %s", refresh_error);
            append_notice(ui, message);
        }
    }
    if (ui->selected >= ui->current->child_count) {
        ui->selected = ui->current->child_count > 0 ? ui->current->child_count - 1 : 0;
    }
    ensure_visible(ui);
}

static void close_context_menu(Ui *ui)
{
    ui->context_menu_open = 0;
    ui->context_menu_selected = 0;
    ui->context_menu_index = 0;
}

static void close_details(Ui *ui)
{
    ui->details_open = 0;
    ui->details_node = NULL;
}

static void close_help(Ui *ui)
{
    ui->help_open = 0;
    ui->help_scroll = 0;
}

static void request_delete(Ui *ui, size_t index)
{
    if (ui->current == NULL || index >= ui->current->child_count) {
        return;
    }
    ui->confirm_delete = 1;
    ui->delete_node = ui->current->children[index];
    ui->delete_index = index;
    ui->context_menu_open = 0;
    ui->details_open = 0;
    ui->details_node = NULL;
    close_help(ui);
    set_notice(ui, "");
}

static void show_details(Ui *ui, size_t index)
{
    if (ui->current == NULL || index >= ui->current->child_count) {
        return;
    }
    ui->details_node = ui->current->children[index];
    ui->details_open = 1;
    ui->context_menu_open = 0;
    close_help(ui);
}

static void show_help(Ui *ui)
{
    close_context_menu(ui);
    close_details(ui);
    ui->help_open = 1;
    ui->help_scroll = 0;
    ui->hovered_legend = -1;
    ui->last_click_valid = 0;
}

static void activate_context_menu(Ui *ui)
{
    if (ui->context_menu_index >= ui->current->child_count) {
        close_context_menu(ui);
        return;
    }
    if (ui->context_menu_selected == 0) {
        request_delete(ui, ui->context_menu_index);
    } else {
        show_details(ui, ui->context_menu_index);
    }
}

static int context_menu_option_at(Ui *ui, const Input *input)
{
    int x = input->x - 1;
    int y = input->y - 1;

    if (!ui->context_menu_open) {
        return -1;
    }
    for (int i = 0; i < CONTEXT_MENU_OPTION_COUNT; ++i) {
        Rect option = {
            .x = ui->context_menu_rect.x + 1,
            .y = ui->context_menu_rect.y + 1 + i,
            .width = ui->context_menu_rect.width - 2,
            .height = 1,
        };

        if (rectangle_contains(option, x, y)) {
            return i;
        }
    }
    return -1;
}

static int handle_context_menu_input(Ui *ui, const Input *input)
{
    int option;

    switch (input->action) {
    case ACTION_CANCEL:
        close_context_menu(ui);
        return 1;
    case ACTION_OPEN:
        activate_context_menu(ui);
        return 1;
    case ACTION_DELETE:
        request_delete(ui, ui->context_menu_index);
        return 1;
    case ACTION_UP:
    case ACTION_DOWN:
        ui->context_menu_selected = 1 - ui->context_menu_selected;
        return 1;
    case ACTION_MOUSE_MOVE:
        option = context_menu_option_at(ui, input);
        if (option >= 0 && option != ui->context_menu_selected) {
            ui->context_menu_selected = option;
            return 1;
        }
        return 0;
    case ACTION_MOUSE_PRESS:
        option = context_menu_option_at(ui, input);
        if (option >= 0) {
            ui->context_menu_selected = option;
            activate_context_menu(ui);
        } else {
            close_context_menu(ui);
        }
        return 1;
    case ACTION_CONTEXT_MENU:
        close_context_menu(ui);
        return 1;
    default:
        return 0;
    }
}

static int handle_help_input(Ui *ui, const Input *input)
{
    size_t maximum = help_max_scroll(ui);
    size_t page = (size_t)help_visible_rows(ui);

    if (page == 0) {
        page = 1;
    }
    switch (input->action) {
    case ACTION_HELP:
    case ACTION_CANCEL:
    case ACTION_OPEN:
    case ACTION_MOUSE_PRESS:
    case ACTION_CONTEXT_MENU:
    case ACTION_RESIZE:
        close_help(ui);
        return 1;
    case ACTION_RENDER:
        return 1;
    case ACTION_UP:
    case ACTION_WHEEL_UP:
        if (ui->help_scroll > 0) {
            --ui->help_scroll;
        }
        return 1;
    case ACTION_DOWN:
    case ACTION_WHEEL_DOWN:
        if (ui->help_scroll < maximum) {
            ++ui->help_scroll;
        }
        return 1;
    case ACTION_PAGE_UP:
        ui->help_scroll = page > ui->help_scroll ? 0 : ui->help_scroll - page;
        return 1;
    case ACTION_PAGE_DOWN:
        ui->help_scroll += page;
        clamp_help_scroll(ui);
        return 1;
    case ACTION_HOME:
        ui->help_scroll = 0;
        return 1;
    case ACTION_END:
        ui->help_scroll = maximum;
        return 1;
    default:
        return 0;
    }
}

static void position_context_menu(Ui *ui, int x, int y)
{
    int menu_x = x;
    int menu_y = y;

    if (menu_x > ui->layout.columns - CONTEXT_MENU_WIDTH) {
        menu_x = ui->layout.columns - CONTEXT_MENU_WIDTH;
    }
    if (menu_y > ui->layout.rows - CONTEXT_MENU_HEIGHT) {
        menu_y = ui->layout.rows - CONTEXT_MENU_HEIGHT;
    }
    if (menu_x < 0) {
        menu_x = 0;
    }
    if (menu_y < 0) {
        menu_y = 0;
    }
    ui->context_menu_rect = (Rect){
        .x = menu_x,
        .y = menu_y,
        .width = CONTEXT_MENU_WIDTH,
        .height = CONTEXT_MENU_HEIGHT,
    };
}

static void handle_mouse(Ui *ui, const Input *input)
{
    int x;
    int y;
    size_t index = 0;

    if (!ui->layout.valid) {
        ui->last_click_valid = 0;
        ui->hovered_legend = -1;
        ui->context_menu_open = 0;
        ui->details_open = 0;
        ui->details_node = NULL;
        close_help(ui);
        return;
    }
    x = input->x - 1;
    y = input->y - 1;
    if (input->action == ACTION_MOUSE_MOVE || input->action == ACTION_MOUSE_PRESS) {
        ui->hovered_legend = legend_hit_test(ui, x, y);
    }
    if (input->action == ACTION_MOUSE_MOVE) {
        return;
    }
    if (input->action == ACTION_WHEEL_UP || input->action == ACTION_WHEEL_DOWN) {
        ui->last_click_valid = 0;
        move_selection(ui, 3, input->action == ACTION_WHEEL_DOWN);
        return;
    }
    if (input->action == ACTION_CONTEXT_MENU) {
        if (!entry_at(ui, x, y, &index)) {
            ui->last_click_valid = 0;
            return;
        }
        ui->selected = index;
        ensure_visible(ui);
        ui->context_menu_index = index;
        ui->context_menu_selected = 0;
        ui->context_menu_open = 1;
        ui->details_open = 0;
        ui->details_node = NULL;
        close_help(ui);
        ui->last_click_valid = 0;
        position_context_menu(ui, x, y);
        return;
    }
    if (input->action != ACTION_MOUSE_PRESS) {
        return;
    }
    if (!entry_at(ui, x, y, &index)) {
        ui->last_click_valid = 0;
        return;
    }

    Node *entry = ui->current->children[index];
    int64_t now = monotonic_milliseconds();
    int double_click = ui->last_click_valid && ui->last_click_x == input->x &&
                       ui->last_click_y == input->y &&
                       ui->last_click_directory == ui->current &&
                       ui->last_click_entry == entry && now >= ui->last_click_time &&
                       now - ui->last_click_time <= DOUBLE_CLICK_MS;
    if (double_click) {
        ui->last_click_valid = 0;
    } else {
        ui->last_click_valid = 1;
        ui->last_click_x = input->x;
        ui->last_click_y = input->y;
        ui->last_click_directory = ui->current;
        ui->last_click_entry = entry;
        ui->last_click_time = now;
    }

    ui->selected = index;
    ensure_visible(ui);
    if (double_click) {
        open_selected(ui);
    }
}

static int read_byte_timeout(unsigned char *byte, int timeout_ms)
{
    struct pollfd descriptor;
    int result;

    descriptor.fd = STDIN_FILENO;
    descriptor.events = POLLIN;
    descriptor.revents = 0;
    do {
        result = poll(&descriptor, 1, timeout_ms);
    } while (result < 0 && errno == EINTR && !stop_requested && !resize_requested);
    if (result == 0) {
        return 0;
    }
    if (result < 0) {
        return -1;
    }

    ssize_t bytes_read = read(STDIN_FILENO, byte, 1);
    if (bytes_read == 1) {
        return 1;
    }
    if (bytes_read < 0 && errno == EINTR) {
        return -1;
    }
    return -1;
}

static int parse_mouse_sequence(const char *parameters, char final, Input *input)
{
    char *end;
    long button;
    long x;
    long y;

    if (final == 'm') {
        input->action = ACTION_MOUSE_RELEASE;
        return 1;
    }
    if (final != 'M') {
        return 0;
    }
    errno = 0;
    button = strtol(parameters, &end, 10);
    if (end == parameters || *end != ';' || errno == ERANGE) {
        return 0;
    }
    parameters = end + 1;
    errno = 0;
    x = strtol(parameters, &end, 10);
    if (end == parameters || *end != ';' || errno == ERANGE) {
        return 0;
    }
    parameters = end + 1;
    errno = 0;
    y = strtol(parameters, &end, 10);
    if (end == parameters || *end != '\0' || errno == ERANGE ||
        button < 0 || x <= 0 || y <= 0 ||
        button > INT_MAX || x > INT_MAX || y > INT_MAX) {
        return 0;
    }

    if (button == 64) {
        input->action = ACTION_WHEEL_UP;
    } else if (button == 65) {
        input->action = ACTION_WHEEL_DOWN;
    } else if ((button & 32) != 0) {
        /* SGR motion events include bit 32; 35 means no button is pressed. */
        input->action = ACTION_MOUSE_MOVE;
        input->x = (int)x;
        input->y = (int)y;
    } else if (button == 0) {
        input->action = ACTION_MOUSE_PRESS;
        input->x = (int)x;
        input->y = (int)y;
    } else if ((button & 3) == 2) {
        input->action = ACTION_CONTEXT_MENU;
        input->x = (int)x;
        input->y = (int)y;
    } else {
        input->action = ACTION_NONE;
    }
    return 1;
}

static Action escape_action(unsigned char final, const char *parameters)
{
    switch (final) {
    case 'A':
        return ACTION_UP;
    case 'B':
        return ACTION_DOWN;
    case 'C':
        return ACTION_OPEN;
    case 'D':
        return ACTION_PARENT;
    case 'H':
        return ACTION_HOME;
    case 'F':
        return ACTION_END;
    case 'P':
        return ACTION_HELP;
    case '~':
        if (strcmp(parameters, "3") == 0) {
            return ACTION_DELETE;
        }
        if (strcmp(parameters, "1") == 0 || strcmp(parameters, "7") == 0) {
            return ACTION_HOME;
        }
        if (strcmp(parameters, "4") == 0 || strcmp(parameters, "8") == 0) {
            return ACTION_END;
        }
        if (strcmp(parameters, "5") == 0) {
            return ACTION_PAGE_UP;
        }
        if (strcmp(parameters, "6") == 0) {
            return ACTION_PAGE_DOWN;
        }
        if (strcmp(parameters, "11") == 0) {
            return ACTION_HELP;
        }
        return ACTION_NONE;
    default:
        return ACTION_NONE;
    }
}

static Action read_escape_sequence(Input *input)
{
    unsigned char second;
    unsigned char third;
    char parameters[64];
    size_t parameter_count = 0;
    int status = read_byte_timeout(&second, ESCAPE_TIMEOUT_MS);

    if (status <= 0) {
        if (resize_requested) {
            return ACTION_RESIZE;
        }
        if (stop_requested) {
            return ACTION_QUIT;
        }
        return status == 0 ? ACTION_CANCEL : ACTION_NONE;
    }
    if (second != '[' && second != 'O') {
        return ACTION_NONE;
    }
    status = read_byte_timeout(&third, ESCAPE_TIMEOUT_MS);
    if (status <= 0) {
        return resize_requested ? ACTION_RESIZE : ACTION_NONE;
    }

    if (second == '[' && third == '<') {
        char final = '\0';
        int too_long = 0;

        parameter_count = 0;
        for (;;) {
            unsigned char byte;
            status = read_byte_timeout(&byte, ESCAPE_TIMEOUT_MS);
            if (status <= 0) {
                return ACTION_NONE;
            }
            if (byte == 'M' || byte == 'm') {
                final = (char)byte;
                break;
            }
            if (parameter_count + 1 < sizeof(parameters)) {
                parameters[parameter_count++] = (char)byte;
            } else {
                too_long = 1;
            }
        }
        parameters[parameter_count] = '\0';
        if (final == '\0' || too_long) {
            return ACTION_NONE;
        }
        Input parsed = {.action = ACTION_NONE, .x = 0, .y = 0};
        if (!parse_mouse_sequence(parameters, final, &parsed)) {
            return ACTION_NONE;
        }
        *input = parsed;
        return parsed.action;
    }

    unsigned char final = third;
    while (!(final >= 0x40 && final <= 0x7e)) {
        if (parameter_count + 1 < sizeof(parameters)) {
            parameters[parameter_count++] = (char)final;
        }
        int read_status = read_byte_timeout(&final, ESCAPE_TIMEOUT_MS);
        if (read_status <= 0) {
            return ACTION_NONE;
        }
    }
    parameters[parameter_count] = '\0';
    return escape_action(final, parameters);
}

static Input read_input_timeout(int timeout_ms)
{
    Input input = {.action = ACTION_NONE, .x = 0, .y = 0};
    unsigned char byte;
    ssize_t bytes_read;

    if (timeout_ms >= 0) {
        struct pollfd descriptor;
        int result;

        descriptor.fd = STDIN_FILENO;
        descriptor.events = POLLIN;
        descriptor.revents = 0;
        do {
            result = poll(&descriptor, 1, timeout_ms);
        } while (result < 0 && errno == EINTR &&
                 !stop_requested && !resize_requested);
        if (result == 0) {
            input.action = ACTION_TIMEOUT;
            return input;
        }
        if (result < 0) {
            if (resize_requested) {
                input.action = ACTION_RESIZE;
            } else if (stop_requested) {
                input.action = ACTION_QUIT;
            }
            return input;
        }
    }

    do {
        bytes_read = read(STDIN_FILENO, &byte, 1);
    } while (bytes_read < 0 && errno == EINTR && !stop_requested && !resize_requested);
    if (bytes_read == 0 || stop_requested) {
        input.action = ACTION_QUIT;
        return input;
    }
    if (bytes_read < 0) {
        input.action = resize_requested ? ACTION_RESIZE : ACTION_QUIT;
        return input;
    }

    switch (byte) {
    case 3:
    case 'q':
    case 'Q':
        input.action = ACTION_QUIT;
        break;
    case '\r':
    case '\n':
    case 'l':
        input.action = ACTION_OPEN;
        break;
    case 8:
    case 127:
    case 'h':
        input.action = ACTION_PARENT;
        break;
    case 'k':
        input.action = ACTION_UP;
        break;
    case 'j':
        input.action = ACTION_DOWN;
        break;
    case 'b':
        input.action = ACTION_PAGE_UP;
        break;
    case 'f':
        input.action = ACTION_PAGE_DOWN;
        break;
    case 'g':
        input.action = ACTION_HOME;
        break;
    case 'G':
        input.action = ACTION_END;
        break;
    case 'd':
    case 'D':
        input.action = ACTION_DELETE;
        break;
    case 'y':
    case 'Y':
        input.action = ACTION_YES;
        break;
    case 12:
        input.action = ACTION_RENDER;
        break;
    case '?':
        input.action = ACTION_HELP;
        break;
    case 27: {
        Action action = read_escape_sequence(&input);
        input.action = action;
        break;
    }
    default:
        input.action = ACTION_NONE;
        break;
    }
    return input;
}

static int install_signal_handlers(void)
{
    struct sigaction action;

    memset(&action, 0, sizeof(action));
    sigemptyset(&action.sa_mask);
    action.sa_handler = handle_stop_signal;
    if (sigaction(SIGINT, &action, NULL) != 0 ||
        sigaction(SIGTERM, &action, NULL) != 0 ||
        sigaction(SIGHUP, &action, NULL) != 0) {
        return -1;
    }
    action.sa_handler = handle_resize_signal;
    if (sigaction(SIGWINCH, &action, NULL) != 0) {
        return -1;
    }
    return 0;
}

int ui_run_with_options(Node *root, const ScanOptions *options)
{
    struct termios original;
    struct termios raw;
    Ui ui;
    int terminal_raw = 0;
    int running = 1;
    int needs_render = 1;

    if (root == NULL) {
        fprintf(stderr, "tuidirstat: no directory tree supplied\n");
        return -1;
    }
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
        fprintf(stderr, "tuidirstat: standard input and output must be a terminal\n");
        return -1;
    }
    if (tcgetattr(STDIN_FILENO, &original) != 0) {
        fprintf(stderr, "tuidirstat: cannot read terminal settings: %s\n", strerror(errno));
        return -1;
    }
    raw = original;
    cfmakeraw(&raw);
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) != 0) {
        fprintf(stderr, "tuidirstat: cannot set terminal settings: %s\n", strerror(errno));
        return -1;
    }
    terminal_raw = 1;
    if (install_signal_handlers() != 0) {
        fprintf(stderr, "tuidirstat: cannot install signal handlers: %s\n", strerror(errno));
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &original);
        return -1;
    }

    setlocale(LC_CTYPE, "");
    stop_requested = 0;
    resize_requested = 0;
    memset(&ui, 0, sizeof(ui));
    ui.current = root;
    ui.include_virtual = options != NULL && options->include_virtual;
    ui.hovered_legend = -1;
    fputs("\033[?1049h\033[?25l\033[?1000h\033[?1003h\033[?1006h", stdout);

    while (running && !stop_requested) {
        if (notice_expired(&ui) || needs_render || resize_requested) {
            if (resize_requested) {
                close_context_menu(&ui);
                close_details(&ui);
                close_help(&ui);
            }
            resize_requested = 0;
            render(&ui);
            needs_render = 0;
        }
        int input_timeout = -1;
        if (ui.notice_expires != 0) {
            int64_t remaining = ui.notice_expires - monotonic_milliseconds();

            if (remaining <= 0) {
                input_timeout = 0;
            } else if (remaining > INT_MAX) {
                input_timeout = INT_MAX;
            } else {
                input_timeout = (int)remaining;
            }
        }
        Input input = read_input_timeout(input_timeout);
        if (input.action == ACTION_TIMEOUT) {
            if (notice_expired(&ui)) {
                needs_render = 1;
            }
            continue;
        }
        if (ui.confirm_delete) {
            /* A menu selection is made on mouse press; ignore its release so
             * it cannot cancel the confirmation that was just opened. */
            if (input.action == ACTION_MOUSE_RELEASE) {
                continue;
            }
            if (input.action == ACTION_RESIZE || input.action == ACTION_RENDER) {
                needs_render = 1;
            } else if (input.action == ACTION_YES) {
                delete_selected(&ui);
                needs_render = 1;
            } else {
                ui.confirm_delete = 0;
                ui.delete_node = NULL;
                set_notice(&ui, "delete cancelled");
                needs_render = 1;
            }
            continue;
        }
        if (ui.help_open) {
            if (input.action == ACTION_QUIT) {
                running = 0;
            } else if (input.action == ACTION_MOUSE_RELEASE) {
                continue;
            } else if (handle_help_input(&ui, &input)) {
                needs_render = 1;
            }
            continue;
        }
        if (ui.details_open) {
            if (input.action == ACTION_QUIT) {
                running = 0;
            } else if (input.action == ACTION_RESIZE) {
                close_details(&ui);
                needs_render = 1;
            } else if (input.action == ACTION_RENDER) {
                needs_render = 1;
            } else if (input.action == ACTION_CANCEL ||
                       input.action == ACTION_OPEN ||
                       input.action == ACTION_MOUSE_PRESS ||
                       input.action == ACTION_CONTEXT_MENU) {
                close_details(&ui);
                needs_render = 1;
            }
            continue;
        }
        if (ui.context_menu_open) {
            if (input.action == ACTION_QUIT) {
                running = 0;
            } else if (input.action == ACTION_RESIZE) {
                close_context_menu(&ui);
                needs_render = 1;
            } else if (input.action == ACTION_RENDER) {
                needs_render = 1;
            } else if (handle_context_menu_input(&ui, &input)) {
                needs_render = 1;
            }
            continue;
        }
        if (input.action != ACTION_MOUSE_PRESS && input.action != ACTION_MOUSE_RELEASE) {
            ui.last_click_valid = 0;
        }
        switch (input.action) {
        case ACTION_HELP:
            show_help(&ui);
            needs_render = 1;
            break;
        case ACTION_CANCEL:
        case ACTION_QUIT:
            running = 0;
            break;
        case ACTION_RESIZE:
            ui.hovered_legend = -1;
            needs_render = 1;
            break;
        case ACTION_RENDER:
            needs_render = 1;
            break;
        case ACTION_UP:
            move_selection(&ui, 1, 0);
            needs_render = 1;
            break;
        case ACTION_DOWN:
            move_selection(&ui, 1, 1);
            needs_render = 1;
            break;
        case ACTION_PAGE_UP:
            move_selection(&ui, ui.layout.list.height > 0 ? (size_t)ui.layout.list.height : 1, 0);
            needs_render = 1;
            break;
        case ACTION_PAGE_DOWN:
            move_selection(&ui, ui.layout.list.height > 0 ? (size_t)ui.layout.list.height : 1, 1);
            needs_render = 1;
            break;
        case ACTION_HOME:
            ui.selected = 0;
            needs_render = 1;
            break;
        case ACTION_END:
            if (ui.current->child_count > 0) {
                ui.selected = ui.current->child_count - 1;
            }
            needs_render = 1;
            break;
        case ACTION_OPEN:
            open_selected(&ui);
            needs_render = 1;
            break;
        case ACTION_PARENT:
            go_parent(&ui);
            needs_render = 1;
            break;
        case ACTION_DELETE:
            if (ui.selected < ui.current->child_count) {
                request_delete(&ui, ui.selected);
            } else {
                set_notice(&ui, "no entry selected");
            }
            needs_render = 1;
            break;
        case ACTION_TIMEOUT:
        case ACTION_YES:
        case ACTION_NONE:
            break;
        case ACTION_MOUSE_MOVE: {
            int previous_hover = ui.hovered_legend;

            handle_mouse(&ui, &input);
            if (previous_hover != ui.hovered_legend) {
                needs_render = 1;
            }
            break;
        }
        case ACTION_CONTEXT_MENU:
        case ACTION_MOUSE_PRESS:
        case ACTION_MOUSE_RELEASE:
        case ACTION_WHEEL_UP:
        case ACTION_WHEEL_DOWN:
            handle_mouse(&ui, &input);
            needs_render = 1;
            break;
        }
    }

    fputs("\033[0m\033[?1006l\033[?1003l\033[?1000l\033[?25h\033[?1049l", stdout);
    fflush(stdout);
    free(ui.rectangles);
    if (terminal_raw) {
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &original);
    }
    return 0;
}

int ui_run(Node *root)
{
    return ui_run_with_options(root, NULL);
}
