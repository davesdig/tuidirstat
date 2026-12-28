#include "output.h"

#include <errno.h>
#include <inttypes.h>
#include <string.h>

#define OUTPUT_TYPE_WIDTH 9

static void set_error(char *error, size_t error_size, const char *message)
{
    if (error != NULL && error_size > 0) {
        snprintf(error, error_size, "%s", message);
    }
}

static const char *node_type_name(NodeType type)
{
    switch (type) {
    case NODE_FILE:
        return "file";
    case NODE_DIRECTORY:
        return "directory";
    case NODE_SYMLINK:
        return "symlink";
    case NODE_ERROR:
        return "error";
    case NODE_OTHER:
    default:
        return "other";
    }
}

static void format_output_size(const Node *node, int human_readable,
                               char *buffer, size_t buffer_size)
{
    if (human_readable) {
        human_size(node->total_size, buffer, buffer_size);
    } else {
        snprintf(buffer, buffer_size, "%" PRIu64, node->total_size);
    }
}

static int write_escaped_name(FILE *stream, const char *name)
{
    const unsigned char *cursor = (const unsigned char *)name;

    while (*cursor != '\0') {
        unsigned char byte = *cursor++;
        int result;

        switch (byte) {
        case '\\':
            result = fputs("\\\\", stream);
            break;
        case '\t':
            result = fputs("\\t", stream);
            break;
        case '\n':
            result = fputs("\\n", stream);
            break;
        case '\r':
            result = fputs("\\r", stream);
            break;
        default:
            if (byte < 32 || byte == 127) {
                result = fprintf(stream, "\\x%02x", (unsigned int)byte);
            } else {
                result = fputc(byte, stream);
            }
            break;
        }
        if (result == EOF) {
            return -1;
        }
    }
    return 0;
}

int write_root_level_results_with_options(const Node *root, FILE *stream,
                                          int human_readable,
                                          char *error, size_t error_size)
{
    size_t index;
    int size_width = 0;

    if (root == NULL || stream == NULL) {
        set_error(error, error_size, "invalid output arguments");
        return -1;
    }

    /* Size the column from the values actually being written. */
    for (index = 0; index < root->child_count; ++index) {
        char size[32];
        int width;

        format_output_size(root->children[index], human_readable,
                           size, sizeof(size));
        width = (int)strlen(size);
        if (width > size_width) {
            size_width = width;
        }
    }

    for (index = 0; index < root->child_count; ++index) {
        const Node *node = root->children[index];
        const char *type = node_type_name(node->type);
        char size[32];
        int prefix_result;

        format_output_size(node, human_readable, size, sizeof(size));
        prefix_result = fprintf(stream, "%-*s  %-*s  ", size_width,
                                size, OUTPUT_TYPE_WIDTH, type);
        if (prefix_result < 0 ||
            write_escaped_name(stream, node->name) != 0 ||
            fputc('\n', stream) == EOF) {
            set_error(error, error_size,
                      errno != 0 ? strerror(errno) : "could not write output");
            return -1;
        }
    }
    if (fflush(stream) == EOF) {
        set_error(error, error_size,
                  errno != 0 ? strerror(errno) : "could not flush output");
        return -1;
    }
    return 0;
}

int write_root_level_results(const Node *root, FILE *stream,
                             char *error, size_t error_size)
{
    return write_root_level_results_with_options(root, stream, 0,
                                                 error, error_size);
}
