#define _DEFAULT_SOURCE
#define _XOPEN_SOURCE 700

#include "ui.h"
#include "layout.h"

#include <errno.h>
#include <limits.h>
#include <locale.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <wchar.h>
#include <wctype.h>

#define MIN_COLUMNS 20
#define MIN_ROWS 8
#define ESCAPE_TIMEOUT_MS 40
#define DOUBLE_CLICK_MS 500

typedef enum {
    ACTION_NONE,
    ACTION_QUIT,
    ACTION_RESIZE,
    ACTION_RENDER,
    ACTION_UP,
    ACTION_DOWN,
    ACTION_PAGE_UP,
    ACTION_PAGE_DOWN,
    ACTION_HOME,
    ACTION_END,
    ACTION_OPEN,
    ACTION_PARENT,
    ACTION_MOUSE_PRESS,
    ACTION_MOUSE_RELEASE,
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

typedef struct {
    Node *current;
    size_t selected;
    size_t list_scroll;
    Rect *rectangles;
    size_t rectangle_count;
    int treemap_error;
    UiLayout layout;
    int last_click_valid;
    int last_click_x;
    int last_click_y;
    Node *last_click_directory;
    Node *last_click_entry;
    int64_t last_click_time;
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
    char horizontal = node->type == NODE_DIRECTORY ? '=' : '-';

    if (rectangle.width == 1 || rectangle.height == 1) {
        for (int row = 0; row < rectangle.height; ++row) {
            cursor_to(rectangle.y + row, rectangle.x);
            fputs(style, stdout);
            if (rectangle.width == 1 && rectangle.height == 1) {
                fputc('+', stdout);
            } else if (rectangle.height == 1) {
                for (int column = 0; column < rectangle.width; ++column) {
                    fputc(horizontal, stdout);
                }
            } else {
                fputc('|', stdout);
            }
            fputs("\033[0m", stdout);
        }
        return;
    }

    cursor_to(rectangle.y, rectangle.x);
    fputs(style, stdout);
    fputc('+', stdout);
    for (int column = 1; column < rectangle.width - 1; ++column) {
        fputc(horizontal, stdout);
    }
    fputc('+', stdout);
    fputs("\033[0m", stdout);

    for (int row = 1; row < rectangle.height - 1; ++row) {
        cursor_to(rectangle.y + row, rectangle.x);
        fputs(style, stdout);
        fputc('|', stdout);
        fputs("\033[0m", stdout);
        cursor_to(rectangle.y + row, rectangle.x + rectangle.width - 1);
        fputs(style, stdout);
        fputc('|', stdout);
        fputs("\033[0m", stdout);
    }

    if (rectangle.height > 1) {
        cursor_to(rectangle.y + rectangle.height - 1, rectangle.x);
        fputs(style, stdout);
        fputc('+', stdout);
        for (int column = 1; column < rectangle.width - 1; ++column) {
            fputc(horizontal, stdout);
        }
        fputc('+', stdout);
        fputs("\033[0m", stdout);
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

static void draw_list(Ui *ui)
{
    size_t count = ui->current->child_count;
    size_t visible = ui->layout.list.height > 0 ? (size_t)ui->layout.list.height : 0;

    draw_text(ui->layout.list_header_y, 0, "    Type  Size       Name",
              ui->layout.columns);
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
        char prefix[64];
        int prefix_length;
        int selected;

        if (index >= count) {
            break;
        }
        node = ui->current->children[index];
        selected = index == ui->selected;
        human_size(node->total_size, size, sizeof(size));
        prefix_length = snprintf(prefix, sizeof(prefix), "%c %c %10s  ",
                                 selected ? '>' : ' ', node_type_marker(node), size);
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
        if (selected) {
            fputs("\033[0m", stdout);
        }
    }
}

static void render(Ui *ui)
{
    char size[32];
    char status[256];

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
    draw_text(1, 0, status, ui->layout.columns);

    if (refresh_treemap(ui)) {
        draw_treemap(ui);
    } else {
        draw_text(ui->layout.treemap.y, 1, "Treemap layout unavailable",
                  ui->layout.treemap.width - 2);
    }
    draw_list(ui);
    draw_text(ui->layout.footer_y, 0,
              "q quit  Enter open  Back space parent  arrows select  click/double-click  wheel scroll",
              ui->layout.columns);
    fflush(stdout);
}

static int rectangle_contains(Rect rectangle, int x, int y)
{
    return rectangle.width > 0 && rectangle.height > 0 &&
           x >= rectangle.x && y >= rectangle.y &&
           (int64_t)x < (int64_t)rectangle.x + rectangle.width &&
           (int64_t)y < (int64_t)rectangle.y + rectangle.height;
}

static void open_selected(Ui *ui)
{
    if (ui->selected < ui->current->child_count) {
        Node *child = ui->current->children[ui->selected];
        if (child->type == NODE_DIRECTORY && child->scan_error == 0) {
            ui->current = child;
            ui->selected = 0;
            ui->list_scroll = 0;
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

static void handle_mouse(Ui *ui, const Input *input)
{
    int x;
    int y;
    size_t index = 0;
    int found = 0;

    if (!ui->layout.valid) {
        ui->last_click_valid = 0;
        return;
    }
    x = input->x - 1;
    y = input->y - 1;
    if (input->action == ACTION_WHEEL_UP || input->action == ACTION_WHEEL_DOWN) {
        ui->last_click_valid = 0;
        move_selection(ui, 3, input->action == ACTION_WHEEL_DOWN);
        return;
    }
    if (input->action != ACTION_MOUSE_PRESS) {
        return;
    }

    if (rectangle_contains(ui->layout.list, x, y)) {
        index = ui->list_scroll + (size_t)(y - ui->layout.list.y);
        if (index < ui->current->child_count) {
            found = 1;
        }
    } else if (!ui->treemap_error && ui->rectangle_count == ui->current->child_count) {
        for (size_t i = 0; i < ui->current->child_count; ++i) {
            if (rectangle_contains(ui->rectangles[i], x, y)) {
                index = i;
                found = 1;
                break;
            }
        }
    }
    if (!found) {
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
    } else if (button == 0) {
        input->action = ACTION_MOUSE_PRESS;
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
    case '~':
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
        return status == 0 ? ACTION_QUIT : ACTION_NONE;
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

static Input read_input(void)
{
    Input input = {.action = ACTION_NONE, .x = 0, .y = 0};
    unsigned char byte;
    ssize_t bytes_read;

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
    case 12:
        input.action = ACTION_RENDER;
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

int ui_run(Node *root)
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
    fputs("\033[?1049h\033[?25l\033[?1000h\033[?1006h", stdout);

    while (running && !stop_requested) {
        if (needs_render || resize_requested) {
            resize_requested = 0;
            render(&ui);
            needs_render = 0;
        }
        Input input = read_input();
        if (input.action != ACTION_MOUSE_PRESS && input.action != ACTION_MOUSE_RELEASE) {
            ui.last_click_valid = 0;
        }
        switch (input.action) {
        case ACTION_QUIT:
            running = 0;
            break;
        case ACTION_RESIZE:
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
        case ACTION_MOUSE_PRESS:
        case ACTION_MOUSE_RELEASE:
        case ACTION_WHEEL_UP:
        case ACTION_WHEEL_DOWN:
            handle_mouse(&ui, &input);
            needs_render = 1;
            break;
        case ACTION_NONE:
            break;
        }
    }

    fputs("\033[0m\033[?1006l\033[?1000l\033[?25h\033[?1049l", stdout);
    fflush(stdout);
    free(ui.rectangles);
    if (terminal_raw) {
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &original);
    }
    return 0;
}
