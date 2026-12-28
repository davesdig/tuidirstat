#ifndef TUIDIRSTAT_UI_H
#define TUIDIRSTAT_UI_H

#include "scan.h"

/* Run the interactive interface. The caller retains ownership of root. */
int ui_run(Node *root);
int ui_run_with_options(Node *root, const ScanOptions *options);

#endif
