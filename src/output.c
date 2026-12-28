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

static int write_text_field(FILE *stream, const char *label, const char *value)
{
    if (fputs(label, stream) == EOF ||
        write_escaped_name(stream, value != NULL ? value : "") != 0 ||
        fputc('\n', stream) == EOF) {
        return -1;
    }
    return 0;
}

static int write_verbose_node(FILE *stream, const Node *node)
{
    char size[32];
    char timestamp[32];
    char status[256];

    human_size(node->total_size, size, sizeof(size));
    node_modification_timestamp(node, timestamp, sizeof(timestamp));
    node_status_string(node, status, sizeof(status));

    if (write_text_field(stream, "Name: ", node->name) != 0 ||
        write_text_field(stream, "Path: ", node->path) != 0 ||
        fprintf(stream, "Type: %s\n", node_type_label(node)) < 0 ||
        fprintf(stream, "Size: %s (%" PRIu64 " bytes)\n",
                size, node->total_size) < 0 ||
        fprintf(stream, "Modified: %s\n", timestamp) < 0 ||
        fprintf(stream, "Device: %llu  Inode: %llu\n",
                (unsigned long long)node->dev,
                (unsigned long long)node->ino) < 0) {
        return -1;
    }
    if (node->type == NODE_DIRECTORY &&
        fprintf(stream, "Entries: %zu\n", node->child_count) < 0) {
        return -1;
    }
    if (fprintf(stream, "Status: %s\n", status) < 0) {
        return -1;
    }
    return 0;
}

int write_verbose_results(const Node *root, FILE *stream,
                          char *error, size_t error_size)
{
    size_t index;

    if (root == NULL || stream == NULL) {
        set_error(error, error_size, "invalid output arguments");
        return -1;
    }
    for (index = 0; index < root->child_count; ++index) {
        if ((index > 0 && fputc('\n', stream) == EOF) ||
            write_verbose_node(stream, root->children[index]) != 0) {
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

typedef struct {
    FILE *stream;
    int failed;
    int pretty;
    int indent;
} JsonWriter;

static void json_write_literal(JsonWriter *writer, const char *text)
{
    if (!writer->failed && fputs(text, writer->stream) == EOF) {
        writer->failed = 1;
    }
}

static void json_write_bytes(JsonWriter *writer, const unsigned char *bytes,
                             size_t length)
{
    if (!writer->failed && fwrite(bytes, 1, length, writer->stream) != length) {
        writer->failed = 1;
    }
}

static void json_write_uint64(JsonWriter *writer, uint64_t value)
{
    if (!writer->failed &&
        fprintf(writer->stream, "%" PRIu64, value) < 0) {
        writer->failed = 1;
    }
}

static void json_write_size(JsonWriter *writer, size_t value)
{
    if (!writer->failed && fprintf(writer->stream, "%zu", value) < 0) {
        writer->failed = 1;
    }
}

static void json_write_ull(JsonWriter *writer, unsigned long long value)
{
    if (!writer->failed && fprintf(writer->stream, "%llu", value) < 0) {
        writer->failed = 1;
    }
}

static void json_write_unicode_escape(JsonWriter *writer, unsigned char byte)
{
    char escape[7];

    snprintf(escape, sizeof(escape), "\\u%04x", (unsigned int)byte);
    json_write_literal(writer, escape);
}

/* Return the length of a valid UTF-8 sequence, or zero for an invalid byte. */
static size_t valid_utf8_sequence(const unsigned char *text, size_t remaining)
{
    unsigned char first;
    size_t length;
    size_t index;

    if (remaining == 0) {
        return 0;
    }
    first = text[0];
    if (first < 0x80) {
        return 1;
    }
    if (first >= 0xc2 && first <= 0xdf) {
        length = 2;
    } else if (first >= 0xe0 && first <= 0xef) {
        length = 3;
    } else if (first >= 0xf0 && first <= 0xf4) {
        length = 4;
    } else {
        return 0;
    }
    if (remaining < length) {
        return 0;
    }
    for (index = 1; index < length; ++index) {
        if ((text[index] & 0xc0) != 0x80) {
            return 0;
        }
    }
    if ((first == 0xe0 && text[1] < 0xa0) ||
        (first == 0xed && text[1] >= 0xa0) ||
        (first == 0xf0 && text[1] < 0x90) ||
        (first == 0xf4 && text[1] >= 0x90)) {
        return 0;
    }
    return length;
}

static void json_write_string(JsonWriter *writer, const char *text)
{
    const unsigned char *bytes = (const unsigned char *)text;
    size_t length;
    size_t offset = 0;

    if (text == NULL) {
        bytes = (const unsigned char *)"";
    }
    length = strlen((const char *)bytes);
    json_write_literal(writer, "\"");
    while (offset < length && !writer->failed) {
        unsigned char byte = bytes[offset];

        if (byte < 0x80) {
            switch (byte) {
            case '"':
                json_write_literal(writer, "\\\"");
                break;
            case '\\':
                json_write_literal(writer, "\\\\");
                break;
            case '\b':
                json_write_literal(writer, "\\b");
                break;
            case '\f':
                json_write_literal(writer, "\\f");
                break;
            case '\n':
                json_write_literal(writer, "\\n");
                break;
            case '\r':
                json_write_literal(writer, "\\r");
                break;
            case '\t':
                json_write_literal(writer, "\\t");
                break;
            default:
                if (byte < 0x20 || byte == 0x7f) {
                    json_write_unicode_escape(writer, byte);
                } else {
                    json_write_bytes(writer, bytes + offset, 1);
                }
                break;
            }
            ++offset;
        } else {
            size_t sequence = valid_utf8_sequence(bytes + offset, length - offset);

            if (sequence > 0) {
                json_write_bytes(writer, bytes + offset, sequence);
                offset += sequence;
            } else {
                json_write_unicode_escape(writer, byte);
                ++offset;
            }
        }
    }
    json_write_literal(writer, "\"");
}

static void json_write_newline_indent(JsonWriter *writer)
{
    int column;

    if (!writer->pretty) {
        return;
    }
    json_write_literal(writer, "\n");
    for (column = 0; column < writer->indent; ++column) {
        json_write_literal(writer, " ");
    }
}

static void json_write_field_separator(JsonWriter *writer)
{
    json_write_literal(writer, ",");
    json_write_newline_indent(writer);
}

static void json_write_key(JsonWriter *writer, const char *key)
{
    json_write_string(writer, key);
    json_write_literal(writer, writer->pretty ? ": " : ":");
}

static void write_json_node(JsonWriter *writer, const Node *node,
                            size_t depth, int verbose)
{
    if (writer->failed) {
        return;
    }

    json_write_literal(writer, "{");
    if (writer->pretty) {
        writer->indent += 2;
        json_write_newline_indent(writer);
    }
    json_write_key(writer, "name");
    json_write_string(writer, node->name);
    json_write_field_separator(writer);
    json_write_key(writer, "path");
    json_write_string(writer, node->path);
    json_write_field_separator(writer);
    json_write_key(writer, "type");
    json_write_string(writer, node_type_name(node->type));
    json_write_field_separator(writer);
    json_write_key(writer, "size");
    json_write_uint64(writer, node->total_size);

    if (verbose) {
        char size[32];
        char timestamp[32];
        char status[256];

        human_size(node->total_size, size, sizeof(size));
        node_modification_timestamp(node, timestamp, sizeof(timestamp));
        node_status_string(node, status, sizeof(status));
        json_write_field_separator(writer);
        json_write_key(writer, "size_human");
        json_write_string(writer, size);
        json_write_field_separator(writer);
        json_write_key(writer, "modified");
        json_write_string(writer, timestamp);
        json_write_field_separator(writer);
        json_write_key(writer, "device");
        json_write_ull(writer, (unsigned long long)node->dev);
        json_write_field_separator(writer);
        json_write_key(writer, "inode");
        json_write_ull(writer, (unsigned long long)node->ino);
        if (node->type == NODE_DIRECTORY) {
            json_write_field_separator(writer);
            json_write_key(writer, "entries");
            json_write_size(writer, node->child_count);
        }
        json_write_field_separator(writer);
        json_write_key(writer, "status");
        json_write_string(writer, status);
    }

    if (node->type == NODE_DIRECTORY && depth > 0) {
        size_t index;

        json_write_field_separator(writer);
        json_write_key(writer, "children");
        json_write_literal(writer, "[");
        if (node->child_count > 0) {
            writer->indent += 2;
            for (index = 0; index < node->child_count; ++index) {
                if (index > 0) {
                    json_write_literal(writer, ",");
                }
                json_write_newline_indent(writer);
                write_json_node(writer, node->children[index], depth - 1, verbose);
            }
            writer->indent -= 2;
            json_write_newline_indent(writer);
        }
        json_write_literal(writer, "]");
    }
    if (writer->pretty) {
        writer->indent -= 2;
        json_write_newline_indent(writer);
    }
    json_write_literal(writer, "}");
}

int write_json_results_with_options(const Node *root, FILE *stream, size_t depth,
                                    int verbose, int pretty,
                                    char *error, size_t error_size)
{
    JsonWriter writer;

    if (root == NULL || stream == NULL) {
        set_error(error, error_size, "invalid output arguments");
        return -1;
    }
    writer.stream = stream;
    writer.failed = 0;
    writer.pretty = pretty;
    writer.indent = 0;
    write_json_node(&writer, root, depth, verbose);
    if (fputc('\n', stream) == EOF || fflush(stream) == EOF) {
        writer.failed = 1;
    }
    if (writer.failed) {
        set_error(error, error_size,
                  errno != 0 ? strerror(errno) : "could not write JSON output");
        return -1;
    }
    return 0;
}

int write_json_results(const Node *root, FILE *stream, size_t depth,
                       int verbose, char *error, size_t error_size)
{
    return write_json_results_with_options(root, stream, depth, verbose, 0,
                                           error, error_size);
}
