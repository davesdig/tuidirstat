#define _GNU_SOURCE

#include "picker.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <locale.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <wchar.h>
#include <wctype.h>

#define PICKER_ESCAPE_TIMEOUT_MS 40
#define PICKER_DOUBLE_CLICK_MS 500

typedef struct {
    char *name;
    int is_parent;
} PickerEntry;

typedef struct {
    PickerEntry *items;
    size_t count;
    size_t capacity;
} EntryList;

typedef enum {
    P_KEY_NONE,
    P_KEY_UP,
    P_KEY_DOWN,
    P_KEY_LEFT,
    P_KEY_RIGHT,
    P_KEY_HOME,
    P_KEY_END,
    P_KEY_PAGE_UP,
    P_KEY_PAGE_DOWN,
    P_KEY_ENTER,
    P_KEY_BACKSPACE,
    P_KEY_TAB,
    P_KEY_ESCAPE,
    P_KEY_CANCEL,
    P_KEY_CLEAR_INPUT,
    P_KEY_RENDER,
    P_KEY_CHAR,
    P_KEY_MOUSE_PRESS,
    P_KEY_MOUSE_RELEASE,
    P_KEY_WHEEL_UP,
    P_KEY_WHEEL_DOWN
} PickerKeyAction;

typedef struct {
    PickerKeyAction action;
    int x;
    int y;
    unsigned char ch;
} PickerInput;

typedef struct {
    char current[PICKER_PATH_MAX];
    char input[PICKER_PATH_MAX];
    int input_mode;
    EntryList entries;
    size_t selected;
    size_t scroll;
    int columns;
    int rows;
    int valid;
    int list_y;
    int list_height;
    int button_y;
    int footer_y;
    int needs_render;
    int last_click_valid;
    int last_click_x;
    int last_click_y;
    int64_t last_click_time;
    char last_click_current[PICKER_PATH_MAX];
    char last_click_name[PICKER_PATH_MAX];
    char message[256];
    char *selected_path;
    size_t selected_path_size;
    int finished;
    int result;
} Picker;

static volatile sig_atomic_t picker_stop = 0;
static volatile sig_atomic_t picker_resize = 0;

static void handle_picker_stop(int signal_number)
{
    (void)signal_number;
    picker_stop = 1;
}

static void handle_picker_resize(int signal_number)
{
    (void)signal_number;
    picker_resize = 1;
}

static void set_error(char *error, size_t error_size, const char *message)
{
    if (error != NULL && error_size > 0) {
        snprintf(error, error_size, "%s", message);
    }
}

static void set_message(Picker *picker, const char *format, ...)
{
    va_list arguments;

    va_start(arguments, format);
    vsnprintf(picker->message, sizeof(picker->message), format, arguments);
    va_end(arguments);
}

static int copy_path(char *destination, size_t destination_size, const char *source)
{
    size_t length = strlen(source);

    if (length >= destination_size) {
        return -1;
    }
    memcpy(destination, source, length + 1);
    return 0;
}

static int join_path(char *destination, size_t destination_size,
                     const char *directory, const char *name)
{
    size_t directory_length = strlen(directory);
    size_t name_length = strlen(name);
    size_t separator = directory_length > 0 && directory[directory_length - 1] != '/';

    if (directory_length > SIZE_MAX - name_length - 2 ||
        directory_length + separator + name_length + 1 > destination_size) {
        return -1;
    }
    memcpy(destination, directory, directory_length);
    if (separator != 0) {
        destination[directory_length] = '/';
    }
    memcpy(destination + directory_length + separator, name, name_length + 1);
    return 0;
}

static void strip_trailing_slashes(char *path)
{
    size_t length = strlen(path);

    while (length > 1 && path[length - 1] == '/') {
        path[--length] = '\0';
    }
}

static int parent_path(const char *path, char *destination, size_t destination_size)
{
    char *slash;

    if (copy_path(destination, destination_size, path) != 0) {
        return -1;
    }
    strip_trailing_slashes(destination);
    slash = strrchr(destination, '/');
    if (slash == NULL) {
        return copy_path(destination, destination_size, ".");
    }
    if (slash == destination) {
        destination[1] = '\0';
    } else {
        *slash = '\0';
    }
    return 0;
}

static void entry_list_free(EntryList *list)
{
    for (size_t i = 0; i < list->count; ++i) {
        free(list->items[i].name);
    }
    free(list->items);
    memset(list, 0, sizeof(*list));
}

static int entry_list_add(EntryList *list, const char *name, int is_parent)
{
    PickerEntry *items;
    char *copy;
    size_t capacity;

    if (list->count == list->capacity) {
        capacity = list->capacity == 0 ? 8 : list->capacity * 2;
        if (capacity < list->capacity || capacity > SIZE_MAX / sizeof(*items)) {
            return -1;
        }
        items = realloc(list->items, capacity * sizeof(*items));
        if (items == NULL) {
            return -1;
        }
        list->items = items;
        list->capacity = capacity;
    }
    copy = strdup(name);
    if (copy == NULL) {
        return -1;
    }
    list->items[list->count].name = copy;
    list->items[list->count].is_parent = is_parent;
    ++list->count;
    return 0;
}

static int compare_entries(const void *left, const void *right)
{
    const PickerEntry *a = left;
    const PickerEntry *b = right;

    if (a->is_parent != b->is_parent) {
        return a->is_parent ? -1 : 1;
    }
    return strcmp(a->name, b->name);
}

static int read_directory_entries(const char *path, int include_parent, EntryList *list,
                                  char *error, size_t error_size)
{
    DIR *directory;
    struct dirent *entry;
    int read_errno = 0;

    memset(list, 0, sizeof(*list));
    if (include_parent && entry_list_add(list, "..", 1) != 0) {
        set_error(error, error_size, "out of memory");
        entry_list_free(list);
        return -1;
    }
    directory = opendir(path);
    if (directory == NULL) {
        set_error(error, error_size, strerror(errno));
        entry_list_free(list);
        return -1;
    }

    for (;;) {
        struct stat status;

        errno = 0;
        entry = readdir(directory);
        if (entry == NULL) {
            read_errno = errno;
            break;
        }
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
            continue;
        }
        if (fstatat(dirfd(directory), entry->d_name, &status, AT_SYMLINK_NOFOLLOW) != 0 ||
            !S_ISDIR(status.st_mode)) {
            continue;
        }
        if (entry_list_add(list, entry->d_name, 0) != 0) {
            set_error(error, error_size, "out of memory");
            closedir(directory);
            entry_list_free(list);
            return -1;
        }
    }
    if (closedir(directory) != 0 && read_errno == 0) {
        read_errno = errno;
    }
    if (read_errno != 0) {
        set_error(error, error_size, strerror(read_errno));
        entry_list_free(list);
        return -1;
    }
    if (list->count > 1) {
        qsort(list->items, list->count, sizeof(*list->items), compare_entries);
    }
    return 0;
}

static void cursor_to(int row, int column)
{
    printf("\033[%d;%dH", row + 1, column + 1);
}

/* Print UTF-8 without allowing names or paths to inject terminal controls. */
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
        wchar_t wide_character;
        size_t converted;
        int character_width;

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
        converted = mbrtowc(&wide_character, text + offset, length - offset, &state);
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
        character_width = wcwidth(wide_character);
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

static int64_t monotonic_milliseconds(void)
{
    struct timespec now;

    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
        return 0;
    }
    return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static void reload_entries(Picker *picker)
{
    EntryList entries = {0};
    char error[256];

    entry_list_free(&picker->entries);
    if (read_directory_entries(picker->current, 1, &entries, error, sizeof(error)) != 0) {
        set_message(picker, "%s", error);
    }
    picker->entries = entries;
    picker->selected = 0;
    picker->scroll = 0;
}

static void ensure_visible(Picker *picker)
{
    size_t visible = picker->list_height > 0 ? (size_t)picker->list_height : 0;
    size_t maximum_scroll = picker->entries.count > visible ?
                            picker->entries.count - visible : 0;

    if (picker->entries.count == 0) {
        picker->selected = 0;
        picker->scroll = 0;
        return;
    }
    if (picker->selected >= picker->entries.count) {
        picker->selected = picker->entries.count - 1;
    }
    if (picker->scroll > maximum_scroll) {
        picker->scroll = maximum_scroll;
    }
    if (visible == 0) {
        return;
    }
    if (picker->selected < picker->scroll) {
        picker->scroll = picker->selected;
    } else if (picker->selected >= picker->scroll + visible) {
        picker->scroll = picker->selected - visible + 1;
    }
}

static void move_selection(Picker *picker, size_t amount, int forwards)
{
    size_t count = picker->entries.count;

    if (count == 0) {
        return;
    }
    if (picker->selected >= count) {
        picker->selected = count - 1;
    }
    if (forwards) {
        if (amount >= count - 1 - picker->selected) {
            picker->selected = count - 1;
        } else {
            picker->selected += amount;
        }
    } else if (amount > picker->selected) {
        picker->selected = 0;
    } else {
        picker->selected -= amount;
    }
    ensure_visible(picker);
}

static int entry_path(const Picker *picker, const PickerEntry *entry,
                      char *destination, size_t destination_size)
{
    if (entry->is_parent) {
        return parent_path(picker->current, destination, destination_size);
    }
    return join_path(destination, destination_size, picker->current, entry->name);
}

static int set_current(Picker *picker, const char *path)
{
    char canonical[PICKER_PATH_MAX];
    struct stat status;

    if (realpath(path, canonical) == NULL) {
        set_message(picker, "Cannot open directory: %s", strerror(errno));
        return -1;
    }
    if (stat(canonical, &status) != 0 || !S_ISDIR(status.st_mode)) {
        set_message(picker, "Not a directory: %s", path);
        return -1;
    }
    if (copy_path(picker->current, sizeof(picker->current), canonical) != 0) {
        set_message(picker, "Directory path is too long");
        return -1;
    }
    picker->input[0] = '\0';
    picker->input_mode = 0;
    picker->message[0] = '\0';
    reload_entries(picker);
    return 0;
}

static void go_parent(Picker *picker)
{
    char parent[PICKER_PATH_MAX];

    if (parent_path(picker->current, parent, sizeof(parent)) == 0) {
        set_current(picker, parent);
    } else {
        set_message(picker, "Directory path is too long");
    }
}

static void enter_selected(Picker *picker)
{
    char path[PICKER_PATH_MAX];

    if (picker->selected >= picker->entries.count) {
        return;
    }
    if (entry_path(picker, &picker->entries.items[picker->selected],
                   path, sizeof(path)) != 0) {
        set_message(picker, "Directory path is too long");
        return;
    }
    set_current(picker, path);
}

static void select_current(Picker *picker)
{
    if (copy_path(picker->selected_path, picker->selected_path_size,
                  picker->current) != 0) {
        set_message(picker, "Selected path is too long");
        return;
    }
    picker->result = 0;
    picker->finished = 1;
}

static void select_path(Picker *picker, const char *source)
{
    char resolved[PICKER_PATH_MAX];
    char canonical[PICKER_PATH_MAX];
    struct stat status;

    if (source[0] == '/') {
        if (copy_path(resolved, sizeof(resolved), source) != 0) {
            set_message(picker, "Directory path is too long");
            return;
        }
    } else if (join_path(resolved, sizeof(resolved), picker->current, source) != 0) {
        set_message(picker, "Directory path is too long");
        return;
    }
    strip_trailing_slashes(resolved);
    if (lstat(resolved, &status) != 0) {
        set_message(picker, "Cannot select '%s': %s", resolved, strerror(errno));
        return;
    }
    if (!S_ISDIR(status.st_mode)) {
        set_message(picker, "Not a directory: %s", resolved);
        return;
    }
    if (realpath(resolved, canonical) == NULL) {
        set_message(picker, "Cannot resolve '%s': %s", resolved, strerror(errno));
        return;
    }
    if (copy_path(picker->selected_path, picker->selected_path_size, canonical) != 0) {
        set_message(picker, "Selected path is too long");
        return;
    }
    picker->result = 0;
    picker->finished = 1;
}

static void select_input(Picker *picker)
{
    select_path(picker, picker->input[0] != '\0' ? picker->input : picker->current);
}

static void select_browse_selection(Picker *picker)
{
    char path[PICKER_PATH_MAX];

    if (picker->input_mode) {
        select_input(picker);
        return;
    }
    if (picker->selected < picker->entries.count &&
        !picker->entries.items[picker->selected].is_parent) {
        if (entry_path(picker, &picker->entries.items[picker->selected],
                       path, sizeof(path)) != 0) {
            set_message(picker, "Directory path is too long");
            return;
        }
        select_path(picker, path);
        return;
    }
    select_current(picker);
}

static void complete_input(Picker *picker)
{
    const char *slash = strrchr(picker->input, '/');
    size_t prefix_length = slash != NULL ? (size_t)(slash - picker->input) + 1 : 0;
    const char *base = slash != NULL ? slash + 1 : picker->input;
    size_t base_length = strlen(base);
    char directory_part[PICKER_PATH_MAX];
    char resolved_directory[PICKER_PATH_MAX];
    char common[PICKER_PATH_MAX];
    EntryList entries = {0};
    char error[256];
    size_t matches = 0;
    size_t common_length = 0;
    const char *completion = NULL;
    size_t completion_length = 0;
    int add_slash = 0;
    char completed[PICKER_PATH_MAX];
    size_t used;

    picker->input_mode = 1;
    if (prefix_length > 0 && copy_path(directory_part, sizeof(directory_part),
                                      picker->input) != 0) {
        set_message(picker, "Directory path is too long");
        return;
    }
    if (prefix_length > 0) {
        directory_part[prefix_length] = '\0';
    } else {
        directory_part[0] = '\0';
    }
    if (directory_part[0] == '\0') {
        if (copy_path(resolved_directory, sizeof(resolved_directory), picker->current) != 0) {
            set_message(picker, "Directory path is too long");
            return;
        }
    } else if (directory_part[0] == '/') {
        if (copy_path(resolved_directory, sizeof(resolved_directory), directory_part) != 0) {
            set_message(picker, "Directory path is too long");
            return;
        }
    } else if (join_path(resolved_directory, sizeof(resolved_directory),
                         picker->current, directory_part) != 0) {
        set_message(picker, "Directory path is too long");
        return;
    }

    if (read_directory_entries(resolved_directory, 0, &entries, error, sizeof(error)) != 0) {
        set_message(picker, "%s", error);
        entry_list_free(&entries);
        return;
    }
    for (size_t i = 0; i < entries.count; ++i) {
        const char *name = entries.items[i].name;
        size_t name_length = strlen(name);

        if (strncmp(name, base, base_length) != 0) {
            continue;
        }
        if (matches == 0) {
            if (copy_path(common, sizeof(common), name) != 0) {
                set_message(picker, "Directory name is too long");
                entry_list_free(&entries);
                return;
            }
            common_length = name_length;
        } else {
            size_t limit = common_length < name_length ? common_length : name_length;
            size_t matched = 0;

            while (matched < limit && common[matched] == name[matched]) {
                ++matched;
            }
            common_length = matched;
        }
        ++matches;
        if (matches == 1) {
            completion = name;
            completion_length = name_length;
        }
    }

    if (matches == 0) {
        set_message(picker, "No matching directories");
    } else if (matches == 1) {
        add_slash = 1;
    } else if (common_length > base_length) {
        completion = common;
        completion_length = common_length;
    } else {
        set_message(picker, "%zu matching directories", matches);
        entry_list_free(&entries);
        return;
    }

    if (completion == NULL ||
        prefix_length + completion_length + (add_slash ? 1u : 0u) + 1 >
            sizeof(picker->input)) {
        set_message(picker, "Completed path is too long");
        entry_list_free(&entries);
        return;
    }
    memcpy(completed, picker->input, prefix_length);
    memcpy(completed + prefix_length, completion, completion_length);
    used = prefix_length + completion_length;
    if (add_slash != 0) {
        completed[used++] = '/';
    }
    completed[used] = '\0';
    if (copy_path(picker->input, sizeof(picker->input), completed) != 0) {
        set_message(picker, "Completed path is too long");
    } else if (add_slash != 0) {
        set_message(picker, "Completed directory; Enter selects it");
    } else {
        set_message(picker, "Completed common prefix; Tab again for matches");
    }
    entry_list_free(&entries);
}

static void render(Picker *picker)
{
    struct winsize size;

    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &size) == 0 &&
        size.ws_col > 0 && size.ws_row > 0) {
        picker->columns = size.ws_col;
        picker->rows = size.ws_row;
    } else {
        picker->columns = 80;
        picker->rows = 24;
    }
    fputs("\033[H\033[2J", stdout);
    picker->valid = picker->columns >= 20 && picker->rows >= 8;
    if (!picker->valid) {
        draw_text(0, 0, "Terminal too small; need at least 20 columns by 8 rows", picker->columns);
        draw_text(1, 0, "q or Escape cancels", picker->columns);
        fflush(stdout);
        return;
    }

    picker->list_y = 4;
    picker->list_height = picker->rows - 7;
    picker->button_y = picker->rows - 2;
    picker->footer_y = picker->rows - 1;
    ensure_visible(picker);

    draw_text(0, 0, "tuidirstat: choose root directory", picker->columns);
    draw_text(1, 0, "Root: ", picker->columns);
    if (picker->columns > 6) {
        draw_text(1, 6, picker->current, picker->columns - 6);
    }
    draw_text(2, 0, "Path: ", picker->columns);
    if (picker->input[0] == '\0') {
        draw_text(2, 6, picker->input_mode ? "editing path; Tab completes" :
                  "press : or / to type a path", picker->columns - 6);
    } else if (picker->columns > 6) {
        draw_text(2, 6, picker->input, picker->columns - 6);
    }
    draw_text(3, 0, "Directories: Up/Down select; Right/double-click open", picker->columns);

    for (int row = 0; row < picker->list_height; ++row) {
        size_t index = picker->scroll + (size_t)row;
        PickerEntry *entry;
        int selected;
        char prefix[8];
        int prefix_length;

        if (index >= picker->entries.count) {
            break;
        }
        entry = &picker->entries.items[index];
        selected = index == picker->selected;
        draw_spaces(picker->list_y + row, 0, picker->columns, selected ? "\033[7m" : "");
        cursor_to(picker->list_y + row, 0);
        if (selected) {
            fputs("\033[7m", stdout);
        }
        prefix_length = snprintf(prefix, sizeof(prefix), "%c D ", selected ? '>' : ' ');
        if (prefix_length < 0) {
            continue;
        }
        print_clipped(prefix, picker->columns);
        if (prefix_length < picker->columns) {
            print_clipped(entry->name, picker->columns - prefix_length);
        }
        if (selected) {
            fputs("\033[0m", stdout);
        }
    }
    if (picker->entries.count == 0) {
        draw_text(picker->list_y, 2, "No readable subdirectories", picker->columns - 2);
    }

    draw_text(picker->button_y, 0, "[ Select root ]", picker->columns);
    if (picker->columns > 18) {
        draw_text(picker->button_y, 18, "[ Cancel ]", picker->columns - 18);
    }
    if (picker->message[0] != '\0') {
        draw_text(picker->footer_y, 0, picker->message, picker->columns);
    } else if (picker->input_mode) {
        draw_text(picker->footer_y, 0,
                  "Tab complete  Enter select  Esc back  Ctrl-C cancel", picker->columns);
    } else {
        draw_text(picker->footer_y, 0,
                  ": or / path input  Enter select  Right open  q cancel", picker->columns);
    }
    fflush(stdout);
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
    } while (result < 0 && errno == EINTR && !picker_stop && !picker_resize);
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

static int parse_mouse(const char *parameters, char final, PickerInput *input)
{
    char *end;
    long button;
    long x;
    long y;

    if (final == 'm') {
        input->action = P_KEY_MOUSE_RELEASE;
        return 0;
    }
    if (final != 'M') {
        return -1;
    }
    errno = 0;
    button = strtol(parameters, &end, 10);
    if (end == parameters || *end != ';' || errno == ERANGE) {
        return -1;
    }
    parameters = end + 1;
    errno = 0;
    x = strtol(parameters, &end, 10);
    if (end == parameters || *end != ';' || errno == ERANGE) {
        return -1;
    }
    parameters = end + 1;
    errno = 0;
    y = strtol(parameters, &end, 10);
    if (end == parameters || *end != '\0' || errno == ERANGE ||
        button < 0 || x <= 0 || y <= 0 || button > INT_MAX ||
        x > INT_MAX || y > INT_MAX) {
        return -1;
    }
    if (button == 64) {
        input->action = P_KEY_WHEEL_UP;
    } else if (button == 65) {
        input->action = P_KEY_WHEEL_DOWN;
    } else if (button == 0) {
        input->action = P_KEY_MOUSE_PRESS;
        input->x = (int)x;
        input->y = (int)y;
    }
    return 0;
}

static int read_escape(PickerInput *input)
{
    unsigned char second;
    unsigned char third;
    unsigned char final;
    char parameters[64];
    size_t parameter_count = 0;
    int status = read_byte_timeout(&second, PICKER_ESCAPE_TIMEOUT_MS);

    if (status < 0) {
        return -1;
    }
    if (status == 0) {
        input->action = P_KEY_ESCAPE;
        return 0;
    }
    if (second != '[' && second != 'O') {
        input->action = P_KEY_NONE;
        return 0;
    }
    status = read_byte_timeout(&third, PICKER_ESCAPE_TIMEOUT_MS);
    if (status < 0) {
        return -1;
    }
    if (status == 0) {
        input->action = P_KEY_NONE;
        return 0;
    }

    if (second == '[' && third == '<') {
        int too_long = 0;

        parameter_count = 0;
        for (;;) {
            unsigned char byte;

            status = read_byte_timeout(&byte, PICKER_ESCAPE_TIMEOUT_MS);
            if (status < 0) {
                return -1;
            }
            if (status == 0) {
                input->action = P_KEY_NONE;
                return 0;
            }
            if (byte == 'M' || byte == 'm') {
                final = byte;
                break;
            }
            if (parameter_count + 1 < sizeof(parameters)) {
                parameters[parameter_count++] = (char)byte;
            } else {
                too_long = 1;
            }
        }
        parameters[parameter_count] = '\0';
        if (final == '\0' || too_long || parse_mouse(parameters, (char)final, input) != 0) {
            input->action = P_KEY_NONE;
        }
        return 0;
    }

    final = third;
    while (!(final >= 0x40 && final <= 0x7e)) {
        if (parameter_count + 1 < sizeof(parameters)) {
            parameters[parameter_count++] = (char)final;
        }
        status = read_byte_timeout(&final, PICKER_ESCAPE_TIMEOUT_MS);
        if (status < 0) {
            return -1;
        }
        if (status == 0) {
            input->action = P_KEY_NONE;
            return 0;
        }
    }
    parameters[parameter_count] = '\0';
    switch (final) {
    case 'A':
        input->action = P_KEY_UP;
        break;
    case 'B':
        input->action = P_KEY_DOWN;
        break;
    case 'C':
        input->action = P_KEY_RIGHT;
        break;
    case 'D':
        input->action = P_KEY_LEFT;
        break;
    case 'H':
        input->action = P_KEY_HOME;
        break;
    case 'F':
        input->action = P_KEY_END;
        break;
    case '~':
        if (strcmp(parameters, "1") == 0 || strcmp(parameters, "7") == 0) {
            input->action = P_KEY_HOME;
        } else if (strcmp(parameters, "4") == 0 || strcmp(parameters, "8") == 0) {
            input->action = P_KEY_END;
        } else if (strcmp(parameters, "5") == 0) {
            input->action = P_KEY_PAGE_UP;
        } else if (strcmp(parameters, "6") == 0) {
            input->action = P_KEY_PAGE_DOWN;
        }
        break;
    default:
        break;
    }
    return 0;
}

static int read_key(PickerInput *input)
{
    unsigned char byte;
    ssize_t bytes_read;

    memset(input, 0, sizeof(*input));
    do {
        bytes_read = read(STDIN_FILENO, &byte, 1);
    } while (bytes_read < 0 && errno == EINTR && !picker_stop && !picker_resize);
    if (bytes_read == 0) {
        input->action = P_KEY_CANCEL;
        return 0;
    }
    if (bytes_read < 0) {
        return -1;
    }
    input->ch = byte;
    switch (byte) {
    case 3:
        input->action = P_KEY_CANCEL;
        break;
    case 21:
        input->action = P_KEY_CLEAR_INPUT;
        break;
    case 12:
        input->action = P_KEY_RENDER;
        break;
    case '\r':
    case '\n':
        input->action = P_KEY_ENTER;
        break;
    case 9:
        input->action = P_KEY_TAB;
        break;
    case 8:
    case 127:
        input->action = P_KEY_BACKSPACE;
        break;
    case 27:
        return read_escape(input);
    default:
        input->action = P_KEY_CHAR;
        break;
    }
    return 0;
}

static void handle_mouse(Picker *picker, const PickerInput *input)
{
    int x;
    int y;

    if (!picker->valid) {
        return;
    }
    if (input->action == P_KEY_WHEEL_UP || input->action == P_KEY_WHEEL_DOWN) {
        move_selection(picker, 3, input->action == P_KEY_WHEEL_DOWN);
        return;
    }
    if (input->action != P_KEY_MOUSE_PRESS) {
        return;
    }
    x = input->x - 1;
    y = input->y - 1;
    if (y == picker->button_y) {
        if (x >= 0 && x < 15) {
            select_browse_selection(picker);
        } else if (x >= 18 && x < 28) {
            picker->result = 1;
            picker->finished = 1;
        }
        return;
    }
    if (y < picker->list_y || y >= picker->list_y + picker->list_height) {
        return;
    }
    size_t index = picker->scroll + (size_t)(y - picker->list_y);
    if (index >= picker->entries.count) {
        return;
    }
    PickerEntry *entry = &picker->entries.items[index];
    int64_t now = monotonic_milliseconds();
    int double_click = picker->last_click_valid &&
                       picker->last_click_x == input->x && picker->last_click_y == input->y &&
                       strcmp(picker->last_click_current, picker->current) == 0 &&
                       strcmp(picker->last_click_name, entry->name) == 0 &&
                       now >= picker->last_click_time &&
                       now - picker->last_click_time <= PICKER_DOUBLE_CLICK_MS;

    picker->selected = index;
    ensure_visible(picker);
    if (double_click) {
        picker->last_click_valid = 0;
        enter_selected(picker);
    } else {
        picker->last_click_valid = 1;
        picker->last_click_x = input->x;
        picker->last_click_y = input->y;
        picker->last_click_time = now;
        copy_path(picker->last_click_current, sizeof(picker->last_click_current), picker->current);
        copy_path(picker->last_click_name, sizeof(picker->last_click_name), entry->name);
    }
}

static void append_input(Picker *picker, unsigned char byte)
{
    size_t length = strlen(picker->input);

    if (length + 1 >= sizeof(picker->input)) {
        set_message(picker, "Path is too long");
        return;
    }
    picker->input[length] = (char)byte;
    picker->input[length + 1] = '\0';
    picker->message[0] = '\0';
}

typedef struct {
    struct sigaction interrupt;
    struct sigaction terminate;
    struct sigaction hangup;
    struct sigaction resize;
    int interrupt_installed;
    int terminate_installed;
    int hangup_installed;
    int resize_installed;
} PickerSignalState;

static int install_one_signal_handler(int signal_number, void (*handler)(int),
                                      struct sigaction *previous, int *installed)
{
    struct sigaction action;

    memset(&action, 0, sizeof(action));
    sigemptyset(&action.sa_mask);
    action.sa_handler = handler;
    if (sigaction(signal_number, &action, previous) != 0) {
        return -1;
    }
    *installed = 1;
    return 0;
}

static void restore_one_signal_handler(int signal_number,
                                       const struct sigaction *previous, int installed)
{
    if (installed != 0) {
        (void)sigaction(signal_number, previous, NULL);
    }
}

static void restore_signal_handlers(PickerSignalState *state)
{
    restore_one_signal_handler(SIGWINCH, &state->resize, state->resize_installed);
    restore_one_signal_handler(SIGHUP, &state->hangup, state->hangup_installed);
    restore_one_signal_handler(SIGTERM, &state->terminate, state->terminate_installed);
    restore_one_signal_handler(SIGINT, &state->interrupt, state->interrupt_installed);
    memset(state, 0, sizeof(*state));
}

static int install_signal_handlers(PickerSignalState *state)
{
    int saved_errno;

    memset(state, 0, sizeof(*state));
    if (install_one_signal_handler(SIGINT, handle_picker_stop,
                                   &state->interrupt, &state->interrupt_installed) != 0 ||
        install_one_signal_handler(SIGTERM, handle_picker_stop,
                                   &state->terminate, &state->terminate_installed) != 0 ||
        install_one_signal_handler(SIGHUP, handle_picker_stop,
                                   &state->hangup, &state->hangup_installed) != 0 ||
        install_one_signal_handler(SIGWINCH, handle_picker_resize,
                                   &state->resize, &state->resize_installed) != 0) {
        saved_errno = errno;
        restore_signal_handlers(state);
        errno = saved_errno;
        return -1;
    }
    return 0;
}

int picker_run(char *selected_path, size_t selected_path_size,
               char *error, size_t error_size)
{
    struct termios original;
    struct termios raw;
    Picker picker;
    PickerSignalState signals;
    int terminal_raw = 0;

    if (selected_path == NULL || selected_path_size == 0) {
        set_error(error, error_size, "invalid selected-path buffer");
        return -1;
    }
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
        set_error(error, error_size, "a terminal is required for directory selection");
        return -1;
    }
    if (tcgetattr(STDIN_FILENO, &original) != 0) {
        set_error(error, error_size, strerror(errno));
        return -1;
    }

    memset(&picker, 0, sizeof(picker));
    picker.selected_path = selected_path;
    picker.selected_path_size = selected_path_size;
    picker.result = 1;
    picker.needs_render = 1;
    if (getcwd(picker.current, sizeof(picker.current)) == NULL) {
        set_error(error, error_size, strerror(errno));
        return -1;
    }

    raw = original;
    cfmakeraw(&raw);
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) != 0) {
        set_error(error, error_size, strerror(errno));
        return -1;
    }
    terminal_raw = 1;
    picker_stop = 0;
    picker_resize = 0;
    if (install_signal_handlers(&signals) != 0) {
        set_error(error, error_size, strerror(errno));
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &original);
        return -1;
    }
    setlocale(LC_CTYPE, "");
    fputs("\033[?1049h\033[?25l\033[?1000h\033[?1006h", stdout);
    reload_entries(&picker);

    while (!picker.finished && !picker_stop) {
        PickerInput input;

        if (picker_resize) {
            picker_resize = 0;
            picker.last_click_valid = 0;
            picker.needs_render = 1;
        }
        if (picker.needs_render) {
            render(&picker);
            picker.needs_render = 0;
        }
        if (read_key(&input) != 0) {
            if (picker_stop || picker_resize) {
                continue;
            }
            set_error(error, error_size, strerror(errno));
            picker.result = -1;
            break;
        }
        if (picker_stop) {
            break;
        }
        if (picker_resize) {
            picker_resize = 0;
            picker.last_click_valid = 0;
            picker.needs_render = 1;
            continue;
        }
        if (input.action != P_KEY_MOUSE_PRESS &&
            input.action != P_KEY_MOUSE_RELEASE) {
            picker.last_click_valid = 0;
        }

        switch (input.action) {
        case P_KEY_CANCEL:
            picker.result = 1;
            picker.finished = 1;
            break;
        case P_KEY_RENDER:
            picker.needs_render = 1;
            break;
        case P_KEY_UP:
            move_selection(&picker, 1, 0);
            picker.needs_render = 1;
            break;
        case P_KEY_DOWN:
            move_selection(&picker, 1, 1);
            picker.needs_render = 1;
            break;
        case P_KEY_LEFT:
            if (!picker.input_mode) {
                go_parent(&picker);
            }
            picker.needs_render = 1;
            break;
        case P_KEY_RIGHT:
            if (!picker.input_mode) {
                enter_selected(&picker);
            }
            picker.needs_render = 1;
            break;
        case P_KEY_HOME:
            picker.selected = 0;
            picker.needs_render = 1;
            break;
        case P_KEY_END:
            if (picker.entries.count > 0) {
                picker.selected = picker.entries.count - 1;
            }
            picker.needs_render = 1;
            break;
        case P_KEY_PAGE_UP:
            move_selection(&picker, picker.list_height > 0 ? (size_t)picker.list_height : 1, 0);
            picker.needs_render = 1;
            break;
        case P_KEY_PAGE_DOWN:
            move_selection(&picker, picker.list_height > 0 ? (size_t)picker.list_height : 1, 1);
            picker.needs_render = 1;
            break;
        case P_KEY_ENTER:
            select_browse_selection(&picker);
            picker.needs_render = 1;
            break;
        case P_KEY_BACKSPACE:
            if (picker.input_mode) {
                size_t length = strlen(picker.input);

                if (length > 0) {
                    picker.input[length - 1] = '\0';
                }
            } else {
                go_parent(&picker);
            }
            picker.needs_render = 1;
            break;
        case P_KEY_TAB:
            complete_input(&picker);
            picker.needs_render = 1;
            break;
        case P_KEY_ESCAPE:
            if (picker.input_mode) {
                picker.input[0] = '\0';
                picker.input_mode = 0;
                picker.message[0] = '\0';
            } else {
                picker.result = 1;
                picker.finished = 1;
            }
            picker.needs_render = 1;
            break;
        case P_KEY_CLEAR_INPUT:
            if (picker.input_mode) {
                picker.input[0] = '\0';
                picker.message[0] = '\0';
                picker.needs_render = 1;
            }
            break;
        case P_KEY_CHAR:
            if (picker.input_mode) {
                if (input.ch >= 32 && input.ch != 127) {
                    append_input(&picker, input.ch);
                    picker.needs_render = 1;
                }
            } else {
                switch (input.ch) {
                case ':':
                    picker.input_mode = 1;
                    picker.message[0] = '\0';
                    picker.needs_render = 1;
                    break;
                case '/':
                    picker.input_mode = 1;
                    append_input(&picker, input.ch);
                    picker.needs_render = 1;
                    break;
                case 'q':
                case 'Q':
                    picker.result = 1;
                    picker.finished = 1;
                    break;
                case 's':
                case 'S':
                    select_current(&picker);
                    break;
                case 'h':
                case 'H':
                    go_parent(&picker);
                    picker.needs_render = 1;
                    break;
                case 'l':
                case 'L':
                    enter_selected(&picker);
                    picker.needs_render = 1;
                    break;
                case 'j':
                    move_selection(&picker, 1, 1);
                    picker.needs_render = 1;
                    break;
                case 'k':
                    move_selection(&picker, 1, 0);
                    picker.needs_render = 1;
                    break;
                case 'g':
                    picker.selected = 0;
                    picker.needs_render = 1;
                    break;
                case 'G':
                    if (picker.entries.count > 0) {
                        picker.selected = picker.entries.count - 1;
                    }
                    picker.needs_render = 1;
                    break;
                case 'b':
                    move_selection(&picker, picker.list_height > 0 ?
                                   (size_t)picker.list_height : 1, 0);
                    picker.needs_render = 1;
                    break;
                case 'f':
                    move_selection(&picker, picker.list_height > 0 ?
                                   (size_t)picker.list_height : 1, 1);
                    picker.needs_render = 1;
                    break;
                default:
                    break;
                }
            }
            break;
        case P_KEY_MOUSE_PRESS:
        case P_KEY_MOUSE_RELEASE:
        case P_KEY_WHEEL_UP:
        case P_KEY_WHEEL_DOWN:
            handle_mouse(&picker, &input);
            picker.needs_render = 1;
            break;
        case P_KEY_NONE:
            break;
        }
    }

    fputs("\033[0m\033[?1006l\033[?1000l\033[?25h\033[?1049l", stdout);
    fflush(stdout);
    entry_list_free(&picker.entries);
    if (terminal_raw) {
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &original);
    }
    restore_signal_handlers(&signals);
    if (picker_stop && !picker.finished) {
        picker.result = 1;
    }
    return picker.result;
}
