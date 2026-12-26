#include "scan.h"
#include "ui.h"

#include <stdio.h>
#include <string.h>

static void print_usage(FILE *stream, const char *program)
{
    fprintf(stream, "Usage: %s [--] [directory]\n", program);
    fprintf(stream, "Scan directory and display a WinDirStat-style terminal treemap.\n");
}

int main(int argc, char **argv)
{
    const char *path = ".";
    char error[256];
    Node *root;
    int result;

    if (argc == 2 && (strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0)) {
        print_usage(stdout, argv[0]);
        return 0;
    }
    if (argc == 2 && strcmp(argv[1], "--") != 0) {
        path = argv[1];
    } else if (argc == 3 && strcmp(argv[1], "--") == 0) {
        path = argv[2];
    } else if (argc != 1 && argc != 2) {
        print_usage(stderr, argv[0]);
        return 2;
    }

    root = scan_directory(path, error, sizeof(error));
    if (root == NULL) {
        fprintf(stderr, "%s: %s\n", path, error);
        return 1;
    }
    result = ui_run(root);
    node_free(root);
    return result == 0 ? 0 : 1;
}
