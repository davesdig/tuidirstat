#ifndef TUIDIRSTAT_SPLASH_H
#define TUIDIRSTAT_SPLASH_H

#include <stddef.h>

typedef struct {
    char *logo;
    size_t logo_length;
    char *logo_two_thirds;
    size_t logo_two_thirds_length;
    char *logo_half;
    size_t logo_half_length;
    const char *root;
    int rows;
    int columns;
    int active;
    int logo_owned;
    int logo_two_thirds_owned;
    int logo_half_owned;
    int skip_virtual;
} Splash;

/* Start the terminal splash screen. The full-size, 2/3, and half-size logos
 * are read from their respective files in the working directory or next to the
 * executable, with a text fallback. */
void splash_start(Splash *splash, const char *root);
void splash_start_with_options(Splash *splash, const char *root, int skip_virtual);
void splash_update(Splash *splash, const char *current_directory,
                   size_t entries, size_t directories, int counting,
                   size_t total_entries, size_t animation_step);
void splash_complete(Splash *splash, const char *current_directory,
                     size_t entries, size_t directories);
void splash_abort(Splash *splash);

#endif
