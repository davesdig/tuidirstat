# tuidirstat

![TUIDirStat logo](tuidirstat-logo-readme.png)

`tuidirstat` is a Linux terminal UI for exploring the apparent sizes of files
and directories. It scans one directory tree and shows the entries at the
current level in both a WinDirStat-style treemap and a synchronized list.
Directory rectangles have cyan continuous Unicode box-drawing borders, file
rectangles have green continuous Unicode box-drawing borders, and the selected
rectangle has a white border. The list header includes
a color legend: blue directories, a green/yellow/cyan/magenta regular-file color
cycle, magenta links, yellow incomplete/other entries, red errors, and white
selection. The file colors are for visual distinction, not separate file
categories. Hover over a legend item for a descriptive tooltip. List rows include
the last-modified date (`YYYY-MM-DD`) between size and name when there is enough
horizontal space.

The implementation is dependency-free C11 code using Linux/POSIX APIs with
ANSI terminal rendering. It does not require OpenTUI or any third-party
library.

## Build

```sh
make
```

This produces the native Linux executable `./tuidirstat`. The build uses strict
warnings as errors. To run the scanner, layout, and output tests:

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

## Versioning

Releases use Semantic Versioning (`MAJOR.MINOR.PATCH`) and Git tags prefixed
with `v`, such as `v0.1.0`. The current version is `0.1.0`, defined in
`src/version.h`. Increment the major version for incompatible changes, the
minor version for backward-compatible features, and the patch version for
backward-compatible fixes. Use `./tuidirstat --version` or `-V` to print the
current version.

## Run

```sh
./tuidirstat [-a] [-q] [-H] [-v] [-p] [-V] [-o [file]] [-j [file]] [--depth N] [--] [directory]
```

With a directory argument, that directory is scanned directly. A directory
beginning with `-` can be passed after `--`, for example `./tuidirstat -- -data`.
Use `-q` (or `--quiet`) to skip the splash screen when a directory is supplied
on the command line. Quiet mode requires that argument; without one, it reports
an error instead of opening the picker.

Use `-o` or `--output` to write text results instead of opening the interface.
This option implies quiet mode and requires a directory argument. It writes only
the immediate children of the scan root, not their descendants, in descending
size order. Each row contains a left-aligned size field sized to the widest
value in that output, two spaces, a left-aligned 9-column type field, two
spaces, and the escaped name. The size
is raw bytes by default. Use `-H` or `--human-readable` with `-o` to use the
same human-readable units as the interface, such as `1.0 KiB`. Tabs, newlines,
backslashes, and control characters in names are escaped so each name remains
on its row. For example:

```sh
./tuidirstat -o /path | head
./tuidirstat -o --human-readable /path
./tuidirstat -o results.txt /path
./tuidirstat --output=results.txt /path
```

The first command writes to stdout. The other commands write to `results.txt`;
`-o file directory` and `--output=file directory` are equivalent. An attached
short form such as `-oresults.txt` is also accepted. Use `-` as the filename for
stdout explicitly. The human-readable flag may appear before or after the
output option and directory. Text and JSON output modes perform one scan and
write diagnostics to stderr, leaving stdout reserved for the result rows.

Use `-j` or `--json` to write JSON to stdout or a file. It accepts the same
filename forms as `-o`, including `-j results.json /path`,
`--json=results.json /path`, and `-` for stdout. JSON output implies quiet mode
and requires a directory argument. The root is a JSON object with `name`, `path`,
`type`, and numeric `size` fields; `size` is always a raw byte count. When depth
remains, directory objects contain a `children` array.

The default JSON depth is 1, which includes the root and its immediate children.
Use `-d N`, `--depth N`, or `--depth=N` to select another depth: `0` emits only
the root, `1` includes immediate children, `2` includes grandchildren, and so on.
Depth limits the JSON output, not the scan needed to calculate complete sizes.
For example:

```sh
./tuidirstat --json /path
./tuidirstat --json --depth 2 /path
./tuidirstat --json results.json --depth 2 /path
```

JSON is compact by default. Use `-p` or `--pretty` for indented, multi-line
JSON. Pretty mode implies `--json` when used alone, works with `--depth` and
`--verbose`, and cannot be combined with text output `-o`:

```sh
./tuidirstat --json --pretty /path
./tuidirstat --pretty --depth 2 /path
```

Use `-v` or `--verbose` to include the information shown by the interactive
details dialog. With `-o`, verbose mode prints one details block per root-level
entry. With `--json`, it adds `size_human`, `modified`, `device`, `inode`,
`entries` for directories, and `status` to each JSON object. Without either
output option, verbose mode implies text output to stdout. The shared metadata
formatting keeps these fields consistent with the details dialog.

By default, virtual filesystem mount points such as `/proc` and `/sys` are not
traversed. Use `-a` to include these
filesystems. An explicitly selected tmpfs
root is still scanned so ordinary `/tmp` trees remain usable; virtual mounts
below it are skipped. Skipped directories and their contents are omitted from
the tree and counts, and the splash screen displays a skipping notice unless
`-a` is used. Interface refreshes use the same setting. The interactive
interface requires terminal input and output and at least 20 columns by 8 rows;
output mode can instead write to a pipe. While scanning, a splash screen shows the TUIDirStat logo, the current
directory being visited, and live entry/directory counts. The full-size logo is
loaded from `logo-ascii-color.txt`; if the terminal does not have room for it,
the 2/3 logo from `logo-ascii-color-two-thirds.txt` is used when it fits. If
neither larger logo fits, the half-size logo from `logo-ascii-color-half.txt`
is used. All three files are loaded from the working directory or next to the
executable. The selected logo is centered in the splash area below the title
and current-directory header, with cropping when necessary. Vertical cropping
retains the bottom border when possible. When the border is visible, the
progress bar is centered on its blank interior row just above that border with
a three-column right offset; counts remain outside below the logo. On very
narrow terminals, the bar falls back below the logo. The bar is brown at 0%,
transitions through orange, yellow, and light green, and is green at 100%. The
splash is redrawn when the terminal is resized during scanning, and the logo
size is selected again. Periodic directory and count refreshes are throttled
to one update every 100 ms; initial and final notifications are still emitted.
A first pass counts the entries; a second pass
then shows a determinate 0–100% progress bar. The bar remains below 100% until
the second scan finishes successfully. Filesystem changes between passes can
make the percentage approximate. Final counts are shown before the interactive
interface opens. Ctrl+C terminates an in-progress scan.

If no directory is supplied (including a bare `--`), the program opens a folder
picker instead of scanning the current directory immediately. The `-a` option
also applies when using the picker. The picker starts in the current working
directory and lists subdirectories. Use the arrow keys or
`j`/`k` to browse, Right/`l` or a mouse double-click to enter a folder, and
Backspace/Left/`h` to go to its parent. Enter or the **Select root** button chooses
the highlighted subdirectory (or the current directory when the parent row is
selected); `s` always chooses the current directory. **Cancel**, `q`, or Escape
cancels.

Press `:` to enter a relative path or `/` to enter an absolute path. In path-input
mode, Tab completes directory names (including a common prefix when several
match), and Enter selects the typed directory. Escape leaves path-input mode;
Ctrl-C always cancels the picker. Mouse clicks select list rows, double-clicks
open folders, and the wheel moves the selection.

## Controls

| Input | Action |
| --- | --- |
| Up/Down or `k`/`j` | Move the selection |
| Home/End or `g`/`G` | Jump to the first/last entry |
| Page Up/Page Down or `b`/`f` | Move by one visible list page |
| Enter, Right, or `l` | Open the selected directory or view the selected file |
| `d` or Delete | Request deletion of the selected file or directory |
| Backspace, Left, or `h` | Go to the parent directory |
| Mouse click | Select an entry in the list or treemap |
| Mouse double-click | Select and open a directory or view a file |
| Mouse right-click | Open the entry context menu (Delete or Details) |
| Mouse hover over legend | Show a description of that legend item |
| Mouse wheel | Move the selection through the list |
| `?`, F1 | Show the help dialog |
| `q`, Ctrl-C, or a standalone Escape | Quit |
| Ctrl-L | Redraw |

The list and treemap always use the same selected entry. Returning to a parent
directory selects the directory that was just left. Terminal resizing redraws
the interface.

Press `?` or F1 to open the help dialog. It includes the current version, key
bindings, and notes about sizes, virtual filesystems, deletion, and file viewing.
Use the arrow keys, Page Up/Page Down, Home/End, or the mouse wheel to scroll.
Enter, Escape, `?`, F1, or a mouse click closes the dialog.

Double-clicking a regular file in a graphical session opens it with the standard
system viewer through `xdg-open`. In a non-graphical session, the status line
reports that the file cannot be viewed for two seconds.

Right-click a treemap block or list row to select that entry and open a context
menu. Choose **Delete** or **Details** with the mouse, or use the arrow keys and
Enter (`d` also chooses Delete). The details popup shows the path, type, size,
modification time, and
other metadata; Enter or Escape closes it. Escape also closes the context menu.

Deletion is limited to the selected entry in the current directory; the root
directory itself cannot be deleted. Press `d`, Delete, or choose **Delete** from
the context menu to show a confirmation prompt. Only `y` confirms; any other key
cancels. Directories are removed
recursively without following symbolic links, and a symbolic link is removed
without deleting its target. If deletion fails partway through, the error is
shown and the current directory is refreshed when possible.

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
boundaries. Scanner tests also verify progress callback counts, default
virtual-filesystem skipping, and the `-a` override. The PTY tests verify scan
feedback and cover keyboard and mouse navigation, Home/End variants, unreadable
directories, resizing, filename sanitization, deletion confirmation, context
menus and details popups, recursive deletion, symlink safety, refresh after
external removal, and no-argument folder
picking with keyboard, mouse, and path completion. PTY tests also cover the scan
splash, progress-bar placement and colors, virtual-filesystem notices,
current-directory progress, centered logo, and quiet-mode splash suppression and
missing-root errors.
