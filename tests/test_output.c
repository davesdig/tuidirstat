#define _GNU_SOURCE

#include "output.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(condition)                                                        \
    do {                                                                        \
        if (!(condition)) {                                                     \
            fprintf(stderr, "CHECK failed at %s:%d: %s\n",                   \
                    __FILE__, __LINE__, #condition);                            \
            return 1;                                                           \
        }                                                                       \
    } while (0)

static int make_file(const char *path, off_t size)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);

    if (fd < 0) {
        return -1;
    }
    if (ftruncate(fd, size) != 0) {
        close(fd);
        return -1;
    }
    return close(fd);
}

static int read_output(FILE *stream, char *buffer, size_t size)
{
    size_t amount;

    if (fseek(stream, 0, SEEK_SET) != 0) {
        return -1;
    }
    amount = fread(buffer, 1, size - 1, stream);
    if (ferror(stream)) {
        return -1;
    }
    buffer[amount] = '\0';
    return (int)amount;
}

int main(void)
{
    char base[] = "/tmp/tuidirstat-output-XXXXXX";
    char root[512];
    char empty[512];
    char path[512];
    char error[256];
    char output[8192];
    const char expected[] = "1024  file       kib\n"
                            "7     directory  sub\n"
                            "3     file       a\n"
                            "1     file       tab\\tname\n";
    const char human_expected[] = "1.0 KiB  file       kib\n"
                                  "7 B      directory  sub\n"
                                  "3 B      file       a\n"
                                  "1 B      file       tab\\tname\n";
    Node *tree;
    FILE *stream;

    CHECK(mkdtemp(base) != NULL);
    CHECK(snprintf(root, sizeof(root), "%s/tree", base) > 0);
    CHECK(mkdir(root, 0700) == 0);
    CHECK(snprintf(path, sizeof(path), "%s/a", root) > 0);
    CHECK(make_file(path, 3) == 0);
    CHECK(snprintf(path, sizeof(path), "%s/sub", root) > 0);
    CHECK(mkdir(path, 0700) == 0);
    CHECK(snprintf(path, sizeof(path), "%s/sub/nested", root) > 0);
    CHECK(make_file(path, 7) == 0);
    CHECK(snprintf(path, sizeof(path), "%s/tab\tname", root) > 0);
    CHECK(make_file(path, 1) == 0);
    CHECK(snprintf(path, sizeof(path), "%s/kib", root) > 0);
    CHECK(make_file(path, 1024) == 0);

    tree = scan_directory(root, error, sizeof(error));
    CHECK(tree != NULL);
    stream = tmpfile();
    CHECK(stream != NULL);
    CHECK(write_root_level_results(tree, stream, error, sizeof(error)) == 0);
    CHECK(read_output(stream, output, sizeof(output)) == (int)strlen(expected));
    CHECK(strcmp(output, expected) == 0);
    CHECK(strstr(output, "nested") == NULL);
    CHECK(strstr(output, "\t") == NULL);
    CHECK(fclose(stream) == 0);

    stream = tmpfile();
    CHECK(stream != NULL);
    CHECK(write_root_level_results_with_options(tree, stream, 1,
                                                error, sizeof(error)) == 0);
    CHECK(read_output(stream, output, sizeof(output)) ==
          (int)strlen(human_expected));
    CHECK(strcmp(output, human_expected) == 0);
    CHECK(strstr(output, "\t") == NULL);
    CHECK(fclose(stream) == 0);

    stream = tmpfile();
    CHECK(stream != NULL);
    CHECK(write_json_results(tree, stream, 1, 0, error, sizeof(error)) == 0);
    CHECK(read_output(stream, output, sizeof(output)) > 0);
    CHECK(strstr(output, "\"name\":\"sub\"") != NULL);
    CHECK(strstr(output, "\"name\":\"nested\"") == NULL);
    CHECK(strstr(output, "tab\\tname") != NULL);
    CHECK(fclose(stream) == 0);

    stream = tmpfile();
    CHECK(stream != NULL);
    CHECK(write_json_results(tree, stream, 2, 0, error, sizeof(error)) == 0);
    CHECK(read_output(stream, output, sizeof(output)) > 0);
    CHECK(strstr(output, "\"name\":\"nested\"") != NULL);
    CHECK(fclose(stream) == 0);

    stream = tmpfile();
    CHECK(stream != NULL);
    CHECK(write_json_results(tree, stream, 0, 0, error, sizeof(error)) == 0);
    CHECK(read_output(stream, output, sizeof(output)) > 0);
    CHECK(strstr(output, "\"children\"") == NULL);
    CHECK(fclose(stream) == 0);

    stream = tmpfile();
    CHECK(stream != NULL);
    CHECK(write_json_results_with_options(tree, stream, 1, 0, 1,
                                          error, sizeof(error)) == 0);
    CHECK(read_output(stream, output, sizeof(output)) > 0);
    CHECK(strstr(output, "{\n  \"name\":") != NULL);
    CHECK(strstr(output, "\n    {\n      \"name\": \"sub\"") != NULL);
    CHECK(fclose(stream) == 0);

    stream = tmpfile();
    CHECK(stream != NULL);
    CHECK(write_json_results(tree, stream, 1, 1, error, sizeof(error)) == 0);
    CHECK(read_output(stream, output, sizeof(output)) > 0);
    CHECK(strstr(output, "\"size_human\"") != NULL);
    CHECK(strstr(output, "\"modified\"") != NULL);
    CHECK(strstr(output, "\"device\"") != NULL);
    CHECK(strstr(output, "\"inode\"") != NULL);
    CHECK(strstr(output, "\"entries\"") != NULL);
    CHECK(strstr(output, "\"status\":\"OK\"") != NULL);
    CHECK(fclose(stream) == 0);

    stream = tmpfile();
    CHECK(stream != NULL);
    CHECK(write_verbose_results(tree, stream, error, sizeof(error)) == 0);
    CHECK(read_output(stream, output, sizeof(output)) > 0);
    CHECK(strstr(output, "Name: ") != NULL);
    CHECK(strstr(output, "Path: ") != NULL);
    CHECK(strstr(output, "Type: Regular file") != NULL);
    CHECK(strstr(output, "Size: ") != NULL);
    CHECK(strstr(output, "Modified: ") != NULL);
    CHECK(strstr(output, "Device: ") != NULL);
    CHECK(strstr(output, "Inode: ") != NULL);
    CHECK(strstr(output, "Entries: ") != NULL);
    CHECK(strstr(output, "Status: OK") != NULL);
    CHECK(fclose(stream) == 0);
    node_free(tree);

    CHECK(snprintf(empty, sizeof(empty), "%s/empty", base) > 0);
    CHECK(mkdir(empty, 0700) == 0);
    tree = scan_directory(empty, error, sizeof(error));
    CHECK(tree != NULL);
    stream = tmpfile();
    CHECK(stream != NULL);
    CHECK(write_root_level_results(tree, stream, error, sizeof(error)) == 0);
    CHECK(read_output(stream, output, sizeof(output)) == 0);
    CHECK(fclose(stream) == 0);
    node_free(tree);

    CHECK(write_root_level_results(NULL, stdout, error, sizeof(error)) == -1);
    CHECK(error[0] != '\0');
    CHECK(write_json_results(NULL, stdout, 1, 0, error, sizeof(error)) == -1);
    CHECK(write_verbose_results(NULL, stdout, error, sizeof(error)) == -1);
    return 0;
}
