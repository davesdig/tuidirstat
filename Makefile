CC ?= cc
CPPFLAGS ?=
CFLAGS ?= -O2 -g
LDFLAGS ?=
LDLIBS ?= -lm
PYTHON ?= python3

WARNFLAGS := -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Wshadow -Wformat=2 -Werror
SOURCES := src/main.c src/ui.c src/scan.c src/layout.c src/delete.c src/picker.c src/splash.c src/output.c
OBJECTS := $(SOURCES:.c=.o)

.PHONY: all test test-ui test-sanitize clean

all: tuidirstat

tuidirstat: $(OBJECTS)
	$(CC) $(LDFLAGS) -o $@ $(OBJECTS) $(LDLIBS)

src/main.o: src/main.c src/ui.h src/scan.h src/picker.h src/splash.h src/output.h src/version.h
src/picker.o: src/picker.c src/picker.h
src/splash.o: src/splash.c src/splash.h
src/output.o: src/output.c src/output.h src/scan.h
src/ui.o: src/ui.c src/ui.h src/scan.h src/layout.h src/delete.h src/version.h
src/scan.o: src/scan.c src/scan.h
src/layout.o: src/layout.c src/layout.h
src/delete.o: src/delete.c src/delete.h

src/%.o: src/%.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNFLAGS) -Isrc -c -o $@ $<

tests/test_scan: tests/test_scan.c src/scan.c src/scan.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNFLAGS) -Isrc -o $@ tests/test_scan.c src/scan.c

tests/test_layout: tests/test_layout.c src/layout.c src/layout.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNFLAGS) -Isrc -o $@ tests/test_layout.c src/layout.c -lm

tests/test_output: tests/test_output.c src/output.c src/output.h src/scan.c src/scan.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNFLAGS) -Isrc -o $@ tests/test_output.c src/output.c src/scan.c

test: tests/test_scan tests/test_layout tests/test_output
	./tests/test_scan
	./tests/test_layout
	./tests/test_output

test-ui: tuidirstat
	$(PYTHON) tests/test_ui.py ./tuidirstat

tests/test_scan_sanitize: tests/test_scan.c src/scan.c src/scan.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNFLAGS) -fsanitize=address,undefined -fno-omit-frame-pointer -Isrc -o $@ tests/test_scan.c src/scan.c

tests/test_layout_sanitize: tests/test_layout.c src/layout.c src/layout.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNFLAGS) -fsanitize=address,undefined -fno-omit-frame-pointer -Isrc -o $@ tests/test_layout.c src/layout.c -lm

tests/test_output_sanitize: tests/test_output.c src/output.c src/output.h src/scan.c src/scan.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $(WARNFLAGS) -fsanitize=address,undefined -fno-omit-frame-pointer -Isrc -o $@ tests/test_output.c src/output.c src/scan.c

test-sanitize: tests/test_scan_sanitize tests/test_layout_sanitize tests/test_output_sanitize
	ASAN_OPTIONS=detect_leaks=1 ./tests/test_scan_sanitize
	ASAN_OPTIONS=detect_leaks=1 ./tests/test_layout_sanitize
	ASAN_OPTIONS=detect_leaks=1 ./tests/test_output_sanitize

clean:
	rm -f tuidirstat $(OBJECTS) tests/test_scan tests/test_layout tests/test_output tests/test_scan_sanitize tests/test_layout_sanitize tests/test_output_sanitize
