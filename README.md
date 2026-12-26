# tuidirstat

`tuidirstat` is a Linux terminal UI for exploring the apparent sizes of files
and directories. It scans one directory tree and shows the entries at the
current level in both a WinDirStat-style treemap and a synchronized list.
Directory rectangles have cyan `=` borders, file rectangles have green `-`
borders, and the selected rectangle has a white border.

The implementation is dependency-free C11 code using Linux/POSIX APIs with
ANSI terminal rendering. It does not require OpenTUI or any third-party
library.

## Build

```sh
make
```

This produces the native Linux executable `./tuidirstat`. The build uses strict
warnings as errors. To run the scanner and layout tests:

```sh
make test
```

The optional pseudo-terminal UI regression tests require Python 3 and Linux
PTY support:

```sh
make test-ui
```

On systems with AddressSanitizer and UndefinedBehaviorSanitizer runtime
libraries installed, `make test-sanitize` runs the same tests with those
sanitizers enabled.

## Run

```sh
./tuidirstat [directory]
```

The default directory is the current working directory. A directory beginning
with `-` can be passed after `--`, for example `./tuidirstat -- -data`.
The input and output must be attached to a terminal. The interface needs at
least 20 columns by 8 rows. While scanning, a progress line shows the selected
directory and live counts of entries and directories scanned; final counts are
shown before the interactive interface opens.

## Controls

| Input | Action |
| --- | --- |
| Up/Down or `k`/`j` | Move the selection |
| Home/End or `g`/`G` | Jump to the first/last entry |
| Page Up/Page Down or `b`/`f` | Move by one visible list page |
| Enter, Right, or `l` | Open the selected directory |
| Backspace, Left, or `h` | Go to the parent directory |
| Mouse click | Select an entry in the list or treemap |
| Mouse double-click | Select and open a directory |
| Mouse wheel | Move the selection through the list |
| `q`, Ctrl-C, or a standalone Escape | Quit |
| Ctrl-L | Redraw |

The list and treemap always use the same selected entry. Returning to a parent
directory selects the directory that was just left. Terminal resizing redraws
the interface.

## Size accounting and errors

Sizes are **apparent bytes**, not allocated disk blocks:

- Regular files contribute their logical `st_size` (including sparse-file
  logical length).
- Directory totals are the sum of their children's totals; the directory
  inode's own size is not added.
- Hidden entries are included.
- Symbolic links encountered during traversal are not followed. A link
  contributes its own `st_size`, usually the length of its target path, and is
  displayed as a link rather than traversed. A final symlink in the supplied
  root path is also rejected; intermediate symlinks in that path are resolved
  by the operating system.
- Hard-linked files are counted once per directory entry, consistent with
  summing the logical sizes of the entries in a directory.

A scan is a snapshot taken at startup. Directory replacement detected while
opening a directory is reported as an error rather than silently scanning a
different directory. Trees nested more than 1024 directories deep are marked
incomplete instead of allowing recursive scanning to exhaust the process stack.

If a descendant cannot be inspected, or
a total exceeds `UINT64_MAX`, the affected totals are marked incomplete. The
status line shows `[incomplete sizes]`; list entries use `!` for an entry error
and `~` for incomplete size information. Directories with their own scan errors
are marked `!` and cannot be opened. A failure to scan the root itself is
reported before the UI starts.

## Tests

The tests cover logical and sparse file sizes, hidden entries, sorting,
symlinks (including a symlink passed with a trailing slash), unreadable
children when running unprivileged, treemap ordering, zero-sized entries,
rectangle coverage, overlap prevention, randomized geometry, and coordinate
boundaries. Scanner tests also verify progress callback counts. The PTY tests
verify scan feedback and cover keyboard and mouse navigation, Home/End variants,
unreadable directories, resizing, and filename sanitization.
