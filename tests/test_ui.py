#!/usr/bin/env python3
"""Linux pseudo-terminal regression tests for the interactive interface."""

import fcntl
import json
import os
import pty
import re
import select
import signal
import struct
import subprocess
import sys
import tempfile
import termios
import time

BINARY = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else "./tuidirstat")
CLICK_FIRST_ROW = b"\x1b[<0;1;13M\x1b[<0;1;13m"
# With the default 80x24 terminal and one treemap entry, these coordinates
# select the block and then the Delete/Details rows of its context menu.
RIGHT_CLICK_FIRST_BLOCK = b"\x1b[<2;2;4M"
CLICK_CONTEXT_DELETE = b"\x1b[<0;4;5M\x1b[<0;4;5m"
CLICK_CONTEXT_DETAILS = b"\x1b[<0;4;6M\x1b[<0;4;6m"


class Session:
    def __init__(self, root, rows=24, columns=80, no_directory=False,
                 include_virtual=False, quiet=False, env=None):
        self.master, slave = pty.openpty()
        fcntl.ioctl(slave, termios.TIOCSWINSZ,
                    struct.pack("HHHH", rows, columns, 0, 0))
        command = [BINARY]
        if include_virtual:
            command.append("-a")
        if quiet:
            command.append("-q")
        cwd = None
        if no_directory:
            cwd = root
        else:
            command.append(root)
        self.process = subprocess.Popen(
            command, stdin=slave, stdout=slave, stderr=slave, close_fds=True,
            cwd=cwd, env=env)
        os.close(slave)
        self.output = bytearray()

    def mark(self):
        return len(self.output)

    def drain(self, duration=0.15):
        deadline = time.time() + duration
        while time.time() < deadline:
            ready, _, _ = select.select([self.master], [], [], 0.03)
            if ready:
                try:
                    self.output.extend(os.read(self.master, 65536))
                except OSError:
                    return

    def wait_for(self, needle, since=0, timeout=3):
        deadline = time.time() + timeout
        while time.time() < deadline:
            if needle in self.output[since:]:
                return
            self.drain(0.05)
        raise AssertionError("missing %r in terminal output: %r" %
                             (needle, bytes(self.output[since:])[-2000:]))

    def send(self, data):
        os.write(self.master, data)

    def resize(self, rows, columns):
        fcntl.ioctl(self.master, termios.TIOCSWINSZ,
                    struct.pack("HHHH", rows, columns, 0, 0))
        self.process.send_signal(28)  # SIGWINCH on Linux

    def close(self):
        if self.process.poll() is None:
            # Ctrl-C works in both the picker and the main interface.
            self.send(b"\x03")
            self.process.wait(timeout=3)
        self.drain(0.1)
        os.close(self.master)
        assert self.process.returncode == 0, self.process.returncode


def write_file(path, size):
    with open(path, "wb") as stream:
        stream.truncate(size)


def test_picker_keyboard():
    with tempfile.TemporaryDirectory(prefix="tuidirstat-picker-keyboard-") as root:
        alpha = os.path.join(root, "alpha")
        os.mkdir(alpha)
        os.mkdir(os.path.join(root, "beta"))
        write_file(os.path.join(alpha, "nested"), 1)
        session = Session(root, no_directory=True)
        try:
            session.wait_for(b"choose root directory")
            session.drain(0.2)
            assert b"alpha" in session.output
            assert b"beta" in session.output
            marked = session.mark()
            session.send(b"\x1b[B\x1b[C")
            session.wait_for(os.fsencode(alpha), marked)
            marked = session.mark()
            session.send(b"\r")
            session.wait_for(b"Total:", marked)
            assert os.fsencode(alpha) in session.output[marked:]
        finally:
            session.close()


def test_picker_completion():
    with tempfile.TemporaryDirectory(prefix="tuidirstat-picker-completion-") as root:
        for name in ("alpha", "alpine", "beta"):
            os.mkdir(os.path.join(root, name))
        beta = os.path.join(root, "beta")
        session = Session(root, no_directory=True)
        try:
            session.wait_for(b"choose root directory")
            session.drain(0.2)
            marked = session.mark()
            session.send(b":bet\t")
            session.wait_for(b"beta/", marked)
            marked = session.mark()
            session.send(b"\r")
            session.wait_for(b"Total:", marked)
            assert os.fsencode(beta) in session.output[marked:]
        finally:
            session.close()


def test_picker_mouse():
    with tempfile.TemporaryDirectory(prefix="tuidirstat-picker-mouse-") as root:
        alpha = os.path.join(root, "alpha")
        os.mkdir(alpha)
        os.mkdir(os.path.join(root, "beta"))
        session = Session(root, no_directory=True)
        try:
            session.wait_for(b"choose root directory")
            session.drain(0.2)
            click_alpha = b"\x1b[<0;3;6M\x1b[<0;3;6m"
            marked = session.mark()
            session.send(click_alpha + click_alpha)
            session.wait_for(os.fsencode(alpha), marked)
            marked = session.mark()
            session.send(b"\x1b[<0;2;23M\x1b[<0;2;23m")
            session.wait_for(b"Total:", marked)
            assert os.fsencode(alpha) in session.output[marked:]
        finally:
            session.close()


def test_scan_ctrl_c_after_picker():
    with tempfile.TemporaryDirectory(prefix="tuidirstat-scan-interrupt-") as root:
        # Use a large tree so the initial scan notification arrives during scanning.
        source = os.path.join(root, "source")
        write_file(source, 0)
        for index in range(12000):
            os.link(source, os.path.join(root, "f%05d" % index))
        pid, master = pty.fork()
        if pid == 0:
            os.chdir(root)
            os.execv(BINARY, [BINARY])
        output = bytearray()
        reaped = False

        def read_until(needle):
            deadline = time.time() + 5
            while needle not in output:
                if time.time() >= deadline:
                    raise AssertionError("missing %r in terminal output" % needle)
                ready, _, _ = select.select([master], [], [], 0.05)
                if ready:
                    try:
                        chunk = os.read(master, 4096)
                    except OSError:
                        break
                    if not chunk:
                        break
                    output.extend(chunk)
            assert needle in output, bytes(output[-2000:])

        try:
            read_until(b"choose root directory")
            output.clear()
            os.write(master, b"s")
            read_until(b"Scanning:")
            os.write(master, b"\x03")
            deadline = time.time() + 2
            status = None
            while time.time() < deadline:
                done, candidate = os.waitpid(pid, os.WNOHANG)
                if done:
                    status = candidate
                    reaped = True
                    break
                time.sleep(0.02)
            assert status is not None, "Ctrl+C did not terminate the scan"
            assert os.WIFSIGNALED(status) and os.WTERMSIG(status) == signal.SIGINT
        finally:
            if not reaped:
                try:
                    done, _ = os.waitpid(pid, os.WNOHANG)
                    if done:
                        reaped = True
                    else:
                        os.kill(pid, signal.SIGKILL)
                        os.waitpid(pid, 0)
                except ChildProcessError:
                    pass
            os.close(master)


def test_splash_centered():
    cases = (
        (40, 100, "logo-ascii-color.txt"),
        (25, 80, "logo-ascii-color-two-thirds.txt"),
        (24, 80, "logo-ascii-color-half.txt"),
        (40, 60, "logo-ascii-color-two-thirds.txt"),
        (40, 40, "logo-ascii-color-half.txt"),
    )
    for rows, columns, logo_name in cases:
        logo_path = os.path.join(os.path.dirname(BINARY), logo_name)
        with open(logo_path, "rb") as stream:
            logo = stream.read().decode("ascii")
        lines = [re.sub(r"\x1b\[[0-9;]*m", "", line)
                 for line in logo.splitlines()]
        width = max(len(line) for line in lines)
        bar_source = max(index for index, line in enumerate(lines)
                         if line.count("|") == 2 and not line.strip(" |"))
        pipes = [index for index, character in enumerate(lines[bar_source])
                 if character == "|"]
        interior_start = pipes[0] + 1
        interior_end = pipes[1]

        with tempfile.TemporaryDirectory(prefix="tuidirstat-splash-center-") as root:
            session = Session(root, rows=rows, columns=columns)
            try:
                session.wait_for(b"TUIDirStat")
                session.drain(0.2)
                plain_output = re.sub(rb"\x1b\[[0-9;]*m", b"",
                                      bytes(session.output))
                # The selected asset retains its bottom border when cropped.
                assert lines[-1].strip().encode() in plain_output
                available_rows = rows - 2
                logo_rows = available_rows - 2
                if len(lines) > logo_rows:
                    # The bottom border is retained when vertical cropping is needed.
                    first_line = len(lines) - logo_rows
                    visible_lines = logo_rows
                    logo_top = 2
                else:
                    first_line = 0
                    visible_lines = len(lines)
                    logo_top = 2 + (available_rows - (len(lines) + 2)) // 2
                logo_left = (columns - width) // 2
                row = logo_top + 1
                column = logo_left + 1
                expected = ("\x1b[%d;%dH" % (row, column)).encode()
                assert expected in session.output

                # The bar overlays the blank interior row, three columns right of center.
                bar_text = "[----------]   0%"
                bar_row = logo_top + bar_source - first_line + 1
                bar_left = logo_left + interior_start
                bar_width = interior_end - interior_start
                bar_column = bar_left + (bar_width - len(bar_text)) // 2 + 3 + 1
                expected_bar = ("\x1b[%d;%dH" % (bar_row, bar_column)).encode()
                assert expected_bar in session.output
                counts_row = logo_top + visible_lines + 1
                assert counts_row > bar_row
                expected_counts = ("\x1b[%d;1H\x1b[K" % counts_row).encode()
                assert expected_counts in session.output
                assert b"\x1b[38;2;138;90;54m" in session.output
                assert b"\x1b[38;2;76;175;80m" in session.output
            finally:
                session.close()


def test_virtual_filesystem_notice():
    with tempfile.TemporaryDirectory(prefix="tuidirstat-virtual-notice-") as root:
        session = Session(root)
        try:
            session.wait_for(b"Scanning: ")
            session.drain(0.1)
            assert b"skipping virtual FS" in session.output
        finally:
            session.close()

        session = Session(root, include_virtual=True)
        try:
            session.wait_for(b"Scanning: ")
            session.drain(0.1)
            assert b"skipping virtual FS" not in session.output
            assert b"skip virtual FS" not in session.output
        finally:
            session.close()


def test_quiet_option():
    with tempfile.TemporaryDirectory(prefix="tuidirstat-quiet-") as root:
        session = Session(root, quiet=True)
        try:
            session.wait_for(b"Legend:")
            session.drain(0.1)
            assert b"TUIDirStat | scanning" not in session.output
            assert b"choose root directory" not in session.output
        finally:
            session.close()

        for arguments in (["-q"], ["--quiet"], ["-q", "--"]):
            result = subprocess.run(
                [BINARY] + arguments,
                cwd=root,
                stdin=subprocess.DEVNULL,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                timeout=3,
                check=False)
            assert result.returncode != 0
            assert b"quiet mode requires a root directory" in result.stderr
            assert b"choose root directory" not in result.stdout + result.stderr


def test_navigation_and_mouse():
    with tempfile.TemporaryDirectory(prefix="tuidirstat-ui-") as root:
        os.mkdir(os.path.join(root, "sub"))
        write_file(os.path.join(root, "sub", "large"), 100)
        write_file(os.path.join(root, "small"), 1)
        session = Session(root)
        try:
            session.wait_for(b"Scanning: ")
            session.wait_for(b"TUIDirStat")
            assert b"\x1b[38;2;" in session.output
            assert b"Scanning: " + os.fsencode(root) in session.output
            session.wait_for(b"tuidirstat")
            assert os.fsencode(root) in session.output
            assert b" entries | " in session.output
            assert b" directories" in session.output
            assert b"Counting entries" in session.output
            assert b"Legend:" in session.output
            assert b"D=Dir" in session.output
            assert b"=File colors" in session.output
            assert b"L=Link" in session.output
            assert b"~=Incomplete/other" in session.output
            assert b"!=Error" in session.output
            assert b"S=Selected" in session.output
            assert b"0%" in session.output
            assert b"99%" in session.output
            assert b"100%" in session.output
            marked = session.mark()
            session.send(b"\r")
            session.wait_for(os.fsencode(os.path.join(root, "sub")), marked)
            marked = session.mark()
            session.send(b"\x7f")
            session.wait_for(b"tuidirstat", marked)

            # A navigation key between clicks must invalidate double-click state.
            marked = session.mark()
            session.send(CLICK_FIRST_ROW)
            session.send(b"\x1b[B")
            session.send(CLICK_FIRST_ROW)
            session.drain(0.2)
            assert os.fsencode(os.path.join(root, "sub")) not in session.output[marked:]
            time.sleep(0.6)

            marked = session.mark()
            session.send(CLICK_FIRST_ROW + CLICK_FIRST_ROW)
            session.wait_for(os.fsencode(os.path.join(root, "sub")), marked)
        finally:
            session.close()


def test_file_double_click_headless():
    with tempfile.TemporaryDirectory(prefix="tuidirstat-ui-view-headless-") as root:
        entry = os.path.join(root, "file")
        write_file(entry, 10)
        env = os.environ.copy()
        env.pop("DISPLAY", None)
        env.pop("WAYLAND_DISPLAY", None)
        session = Session(root, env=env)
        try:
            session.wait_for(b"Legend:")
            marked = session.mark()
            session.send(CLICK_FIRST_ROW + CLICK_FIRST_ROW)
            session.wait_for(b"can't be viewed", marked)
            assert b"non-graphical session" in session.output[marked:]
            assert os.path.exists(entry)

            marked = session.mark()
            time.sleep(2.2)
            session.drain(0.2)
            assert b"can't be viewed" not in session.output[marked:]
        finally:
            session.close()


def test_file_double_click_graphical():
    with tempfile.TemporaryDirectory(prefix="tuidirstat-ui-view-graphical-") as root, \
            tempfile.TemporaryDirectory(prefix="tuidirstat-ui-view-bin-") as tools:
        entry = os.path.join(root, "file")
        write_file(entry, 10)
        marker = os.path.join(tools, "opened")
        opener = os.path.join(tools, "xdg-open")
        with open(opener, "w") as stream:
            stream.write("#!/bin/sh\nprintf '%s' \"$1\" > \"$TUIDIRSTAT_TEST_MARKER\"\n")
        os.chmod(opener, 0o755)
        env = os.environ.copy()
        env["DISPLAY"] = ":99"
        env.pop("WAYLAND_DISPLAY", None)
        env["TUIDIRSTAT_TEST_MARKER"] = marker
        env["PATH"] = tools + os.pathsep + env.get("PATH", "")
        session = Session(root, env=env)
        try:
            session.wait_for(b"Legend:")
            marked = session.mark()
            session.send(CLICK_FIRST_ROW + CLICK_FIRST_ROW)
            deadline = time.time() + 3
            while not os.path.exists(marker) and time.time() < deadline:
                session.drain(0.05)
            assert os.path.exists(marker)
            with open(marker) as stream:
                assert stream.read() == entry
            assert b"can't be viewed" not in session.output[marked:]
        finally:
            session.close()


def test_treemap_unicode_borders():
    with tempfile.TemporaryDirectory(prefix="tuidirstat-ui-borders-") as root:
        directory = os.path.join(root, "dir")
        os.mkdir(directory)
        write_file(os.path.join(directory, "nested"), 100)
        write_file(os.path.join(root, "file"), 100)
        session = Session(root)
        try:
            session.wait_for(b"Legend:")
            session.drain(0.1)
            output = bytes(session.output)
            for character in "┌─┐│└┘":
                assert character.encode() in output
        finally:
            session.close()


def test_home_end_sequences():
    with tempfile.TemporaryDirectory(prefix="tuidirstat-ui-home-") as root:
        for name, size in (("a", 100), ("z", 1)):
            os.mkdir(os.path.join(root, name))
            write_file(os.path.join(root, name, "payload"), size)
        session = Session(root)
        try:
            session.wait_for(b"tuidirstat")
            for sequence, name in ((b"\x1b[4~", "z"), (b"\x1b[1~", "a"),
                                   (b"\x1b[8~", "z"), (b"\x1b[7~", "a")):
                marked = session.mark()
                session.send(sequence + b"\r")
                session.wait_for(os.fsencode(os.path.join(root, name)), marked)
                marked = session.mark()
                session.send(b"\x7f")
                session.wait_for(b"tuidirstat", marked)
        finally:
            session.close()


def test_unreadable_directory():
    if os.geteuid() == 0:
        return
    with tempfile.TemporaryDirectory(prefix="tuidirstat-ui-locked-") as root:
        locked = os.path.join(root, "locked")
        os.mkdir(locked)
        write_file(os.path.join(locked, "secret"), 10)
        write_file(os.path.join(root, "visible"), 1)
        os.chmod(locked, 0)
        session = Session(root)
        try:
            session.wait_for(b"tuidirstat")
            marked = session.mark()
            session.send(b"G\r")
            session.drain(0.2)
            assert os.fsencode(locked) not in session.output[marked:]
            assert b"locked" in session.output[marked:]
            assert b"!" in session.output[marked:]
        finally:
            session.close()
            os.chmod(locked, 0o700)


def test_delete_confirmation():
    with tempfile.TemporaryDirectory(prefix="tuidirstat-ui-delete-file-") as root:
        entry = os.path.join(root, "file")
        write_file(entry, 10)
        session = Session(root)
        try:
            session.wait_for(b"tuidirstat")
            marked = session.mark()
            session.send(b"d")
            session.wait_for(b"Delete 'file'?", marked)
            assert os.path.exists(entry)
            session.send(b"n")
            session.wait_for(b"delete cancelled", marked)
            assert os.path.exists(entry)

            marked = session.mark()
            session.send(b"\x1b[3~")
            session.wait_for(b"Delete 'file'?", marked)
            session.send(b"y")
            session.wait_for(b"deleted 'file'", marked)
            assert not os.path.exists(entry)
        finally:
            session.close()

    with tempfile.TemporaryDirectory(prefix="tuidirstat-ui-delete-dir-") as root:
        directory = os.path.join(root, "dir")
        os.mkdir(directory)
        write_file(os.path.join(directory, "nested"), 20)
        session = Session(root)
        try:
            session.wait_for(b"tuidirstat")
            marked = session.mark()
            session.send(b"d")
            session.wait_for(b"Delete directory 'dir' recursively?", marked)
            session.send(b"y")
            session.wait_for(b"deleted 'dir'", marked)
            assert not os.path.exists(directory)
        finally:
            session.close()

    with tempfile.TemporaryDirectory(prefix="tuidirstat-ui-delete-link-") as root:
        with tempfile.TemporaryDirectory(prefix="tuidirstat-ui-target-") as target_dir:
            target = os.path.join(target_dir, "target")
            write_file(target, 30)
            link = os.path.join(root, "link")
            os.symlink(target, link)
            session = Session(root)
            try:
                session.wait_for(b"tuidirstat")
                marked = session.mark()
                session.send(b"d")
                session.wait_for(b"Delete 'link'?", marked)
                session.send(b"y")
                session.wait_for(b"deleted 'link'", marked)
                assert not os.path.lexists(link)
                assert os.path.exists(target)
            finally:
                session.close()


def test_context_menu():
    with tempfile.TemporaryDirectory(prefix="tuidirstat-ui-context-file-") as root:
        entry = os.path.join(root, "file")
        write_file(entry, 10)
        session = Session(root)
        try:
            session.wait_for(b"tuidirstat")
            session.drain(0.2)
            marked = session.mark()
            session.send(RIGHT_CLICK_FIRST_BLOCK)
            session.wait_for(b"Delete", marked)
            session.wait_for(b"Details", marked)
            assert "┌".encode() in session.output[marked:]
            assert "─".encode() in session.output[marked:]
            assert "┘".encode() in session.output[marked:]
            menu_output = bytes(session.output[marked:])
            menu_render = menu_output[menu_output.rfind(b"\x1b[H\x1b[2J"):]
            assert re.search(
                rb"\x1b\[37;40m\x1b\[\d+;\d+HDelete", menu_render)
            assert re.search(
                rb"\x1b\[30;47m\x1b\[\d+;\d+HDetails", menu_render)
            assert os.path.exists(entry)

            marked = session.mark()
            session.send(CLICK_CONTEXT_DETAILS)
            session.wait_for(b"Path:", marked)
            session.wait_for(b"Type: Regular file", marked)
            assert os.fsencode(entry) in session.output[marked:]
            details_output = bytes(session.output[marked:])
            details_render = details_output[details_output.rfind(b"\x1b[H\x1b[2J"):]
            title = re.search(rb"\x1b\[(\d+);\d+HDetails", details_render)
            name = re.search(rb"\x1b\[(\d+);\d+HName:", details_render)
            assert title is not None and name is not None
            assert int(name.group(1)) - int(title.group(1)) == 2
            assert b"\x1b[47;30m" in details_render
            details_text = details_render[title.end():]
            assert b"\x1b[30;47m" in details_text
            assert b"\x1b[40m" not in details_text
            assert re.search(
                rb"\x1b\[1;30;47m\x1b\[\d+;\d+HDetails", details_render)
            marked = session.mark()
            session.send(b"\r")
            session.wait_for(b"q quit", marked)

            marked = session.mark()
            session.send(RIGHT_CLICK_FIRST_BLOCK)
            session.wait_for(b"Delete", marked)
            marked = session.mark()
            session.send(CLICK_CONTEXT_DELETE)
            session.wait_for(b"Delete 'file'?", marked)
            assert os.path.exists(entry)
            session.send(b"n")
            session.wait_for(b"delete cancelled", marked)
            assert os.path.exists(entry)

            marked = session.mark()
            session.send(RIGHT_CLICK_FIRST_BLOCK + b"\r")
            session.wait_for(b"Delete 'file'?", marked)
            session.send(b"y")
            session.wait_for(b"deleted 'file'", marked)
            assert not os.path.exists(entry)
        finally:
            session.close()


def test_context_menu_directory():
    with tempfile.TemporaryDirectory(prefix="tuidirstat-ui-context-dir-") as root:
        directory = os.path.join(root, "dir")
        os.mkdir(directory)
        write_file(os.path.join(directory, "nested"), 20)
        session = Session(root)
        try:
            session.wait_for(b"tuidirstat")
            marked = session.mark()
            session.send(RIGHT_CLICK_FIRST_BLOCK + b"\x1b[B\r")
            session.wait_for(b"Type: Directory", marked)
            session.wait_for(b"Entries: 1", marked)
            marked = session.mark()
            session.send(b"\r")
            session.wait_for(b"q quit", marked)

            marked = session.mark()
            session.send(RIGHT_CLICK_FIRST_BLOCK + b"\r")
            session.wait_for(b"Delete directory 'dir' recursively?", marked)
            assert os.path.exists(directory)
            session.send(b"y")
            session.wait_for(b"deleted 'dir'", marked)
            assert not os.path.exists(directory)
        finally:
            session.close()


def test_delete_refresh_after_external_removal():
    with tempfile.TemporaryDirectory(prefix="tuidirstat-ui-delete-refresh-") as root:
        entry = os.path.join(root, "file")
        write_file(entry, 10)
        session = Session(root)
        try:
            session.wait_for(b"tuidirstat")
            os.unlink(entry)
            marked = session.mark()
            session.send(b"d")
            session.wait_for(b"Delete 'file'?", marked)
            session.send(b"y")
            session.wait_for(b"delete failed", marked)
            session.drain(0.2)
            assert b"(empty directory)" in session.output[marked:]
        finally:
            session.close()


def test_stale_mouse_after_resize():
    with tempfile.TemporaryDirectory(prefix="tuidirstat-ui-resize-") as root:
        os.mkdir(os.path.join(root, "sub"))
        write_file(os.path.join(root, "sub", "large"), 100)
        session = Session(root)
        try:
            session.wait_for(b"tuidirstat")
            session.resize(5, 10)
            session.wait_for(b"Terminal")
            marked = session.mark()
            session.send(CLICK_FIRST_ROW)
            session.drain(0.2)
            assert os.fsencode(os.path.join(root, "sub")) not in session.output[marked:]
        finally:
            session.close()


def test_filename_sanitization():
    with tempfile.TemporaryDirectory(prefix="tuidirstat-ui-text-") as root:
        write_file(os.path.join(root, "control-\u009b"), 1)
        write_file(os.path.join(root, "escape\x1bname"), 1)
        write_file(os.path.join(root, "line\nbreak"), 1)
        session = Session(root)
        try:
            session.wait_for(b"tuidirstat")
            session.drain(0.2)
            assert b"control-?" in session.output
            assert "\u009b".encode("utf-8") not in session.output
            assert b"escape^[name" in session.output
            assert b"line^Jbreak" in session.output
        finally:
            session.close()


def test_list_type_color_blocks():
    with tempfile.TemporaryDirectory(prefix="tuidirstat-ui-type-colors-") as root:
        os.mkdir(os.path.join(root, "sub"))
        write_file(os.path.join(root, "sub", "large"), 100)
        write_file(os.path.join(root, "small"), 1)
        session = Session(root)
        try:
            session.wait_for(b"tuidirstat")
            session.drain(0.2)
            # The selected directory keeps the blue directory legend color.
            assert b"\x1b[0m\x1b[37;44mD\x1b[0m" in session.output
            # The second entry uses the yellow file color from the legend.
            assert b"\x1b[0m\x1b[30;43mF\x1b[0m" in session.output
        finally:
            session.close()


def test_legend_tooltips():
    with tempfile.TemporaryDirectory(prefix="tuidirstat-ui-legend-") as root:
        write_file(os.path.join(root, "file"), 1)
        session = Session(root)
        try:
            session.wait_for(b"tuidirstat")
            session.drain(0.2)
            assert b"=File colors" in session.output
            # SGR motion event 35 means hover with no button pressed.
            for column, description in (
                (17, b"Yellow file color (cycle position 2)"),
                (18, b"Cyan file color (cycle position 3)"),
                (19, b"Magenta file color (cycle position 4)"),
            ):
                marked = session.mark()
                session.send(("\x1b[<35;%d;12M" % column).encode())
                session.wait_for(description, marked)

            # Moving onto the list clears the tooltip and restores the footer.
            marked = session.mark()
            session.send(b"\x1b[<35;1;13M")
            session.wait_for(b"q quit", marked)
            session.drain(0.1)
            assert b"Tooltip:" not in session.output[marked:]
        finally:
            session.close()


def test_modification_dates():
    with tempfile.TemporaryDirectory(prefix="tuidirstat-ui-dates-") as root:
        file_entry = os.path.join(root, "file")
        directory_entry = os.path.join(root, "sub")
        write_file(file_entry, 10)
        os.mkdir(directory_entry)
        write_file(os.path.join(directory_entry, "nested"), 20)
        timestamps = (
            time.mktime((2001, 2, 3, 12, 0, 0, 0, 0, -1)),
            time.mktime((2002, 3, 4, 12, 0, 0, 0, 0, -1)),
        )
        os.utime(file_entry, (timestamps[0], timestamps[0]))
        os.utime(directory_entry, (timestamps[1], timestamps[1]))
        session = Session(root)
        try:
            session.wait_for(b"tuidirstat")
            session.drain(0.2)
            for timestamp, name in zip(timestamps, ("file", "sub")):
                date = time.strftime("%Y-%m-%d", time.localtime(timestamp))
                assert (date + "  " + name).encode() in session.output
        finally:
            session.close()


def test_help_dialog():
    with tempfile.TemporaryDirectory(prefix="tuidirstat-ui-help-") as root:
        write_file(os.path.join(root, "file"), 10)
        session = Session(root)
        try:
            session.wait_for(b"Legend:")
            marked = session.mark()
            session.send(b"?")
            session.wait_for(b"Key bindings", marked)
            output = bytes(session.output[marked:])
            assert b"Help" in output
            assert re.search(rb"tuidirstat \d+\.\d+\.\d+", output)
            assert b"Up/Down" in output
            assert b"  Up/Down, k/j        Move selection" in output
            assert b"Navigation" in output
            assert b"Actions" in output
            assert b"Mouse" in output
            assert re.search(rb"\x1b\[1;30;47m\x1b\[2;2HHelp", output)
            assert b"\x1b[0m\x1b[47;30m" in output

            marked = session.mark()
            session.send(b"\x1b[F")
            session.wait_for(b"Graphical file viewing", marked)
            end_output = bytes(session.output[marked:])
            assert b"Help and display" in end_output
            assert b"About" in end_output
            marked = session.mark()
            session.send(b"?")
            session.wait_for(b"Legend:", marked)

            marked = session.mark()
            session.send(b"\x1bOP")
            session.wait_for(b"Key bindings", marked)
            marked = session.mark()
            session.send(b"\x1b")
            session.wait_for(b"Legend:", marked)
        finally:
            session.close()


def test_output_option():
    with tempfile.TemporaryDirectory(prefix="tuidirstat-output-") as base:
        root = os.path.join(base, "scan")
        os.mkdir(root)
        write_file(os.path.join(root, "a"), 3)
        os.mkdir(os.path.join(root, "sub"))
        write_file(os.path.join(root, "sub", "nested"), 7)
        expected = (b"7  directory  sub\n"
                    b"3  file       a\n")
        human_expected = (b"7 B  directory  sub\n"
                          b"3 B  file       a\n")

        def run_output(arguments):
            return subprocess.run([BINARY] + arguments,
                                  stdin=subprocess.DEVNULL,
                                  stdout=subprocess.PIPE,
                                  stderr=subprocess.PIPE,
                                  timeout=5, check=False)

        # Omitting the filename selects stdout and implies quiet mode.
        result = run_output(["-o", root])
        assert result.returncode == 0
        assert result.stdout == expected
        assert result.stderr == b""
        assert b"Scanning:" not in result.stdout
        assert b"\x1b[" not in result.stdout
        stdout_output = result.stdout

        # A separate filename is accepted when a directory follows it.
        output = os.path.join(base, "results.txt")
        result = run_output(["-o", output, root])
        assert result.returncode == 0
        assert result.stdout == b"" and result.stderr == b""
        with open(output, "rb") as stream:
            assert stream.read() == expected

        # Attached long and short filenames are unambiguous as well.
        for option in ("--output=", "-o"):
            attached = os.path.join(base, "attached-" + str(len(option)) + ".txt")
            result = run_output([option + attached, root])
            assert result.returncode == 0
            assert result.stdout == b"" and result.stderr == b""
            with open(attached, "rb") as stream:
                assert stream.read() == expected

        # The stdout stream can be consumed by another process.
        head = subprocess.run(["head", "-n", "1"], input=stdout_output,
                              stdout=subprocess.PIPE, check=True)
        assert head.stdout == b"7  directory  sub\n"

        # Human-readable sizes use the same aligned columns in either option order.
        for arguments in (["--human-readable", "-o", root],
                          ["-o", root, "--human-readable"],
                          ["-H", "-o", root],
                          ["-o", "-H", root]):
            result = run_output(arguments)
            assert result.returncode == 0
            assert result.stdout == human_expected
            assert result.stderr == b""
            assert b"\t" not in result.stdout

        # Output mode never falls back to the interactive picker.
        result = run_output(["-o"])
        assert result.returncode != 0
        assert b"choose root directory" not in result.stdout + result.stderr


def test_json_and_verbose_options():
    with tempfile.TemporaryDirectory(prefix="tuidirstat-json-") as base:
        root = os.path.join(base, "scan")
        os.mkdir(root)
        write_file(os.path.join(root, "a"), 3)
        os.mkdir(os.path.join(root, "sub"))
        write_file(os.path.join(root, "sub", "nested"), 7)
        os.mkdir(os.path.join(root, "sub", "deep"))
        write_file(os.path.join(root, "sub", "deep", "leaf"), 2)
        special_name = "quote\"\\\n"
        write_file(os.path.join(root, special_name), 1)

        def run_output(arguments):
            return subprocess.run([BINARY] + arguments,
                                  stdin=subprocess.DEVNULL,
                                  stdout=subprocess.PIPE,
                                  stderr=subprocess.PIPE,
                                  timeout=5, check=False)

        def read_json(result):
            assert result.returncode == 0
            assert result.stderr == b""
            return json.loads(result.stdout.decode("utf-8"))

        # The default JSON depth includes the root and its immediate children.
        payload = read_json(run_output(["--json", root]))
        assert payload["path"] == root
        assert payload["type"] == "directory"
        children = {child["name"]: child for child in payload["children"]}
        assert set(children) == {"a", "sub", special_name}
        assert children["sub"]["size"] == 9
        assert "children" not in children["sub"]
        assert children[special_name]["size"] == 1

        # Pretty mode is indented, valid JSON and implies JSON when used alone.
        pretty_result = run_output(["--json", "--pretty", root])
        assert pretty_result.returncode == 0
        assert pretty_result.stderr == b""
        assert pretty_result.stdout.startswith(b"{\n  \"name\":")
        assert b"\n    {\n      \"name\":" in pretty_result.stdout
        assert json.loads(pretty_result.stdout) == payload
        pretty_alone = run_output(["--pretty", root])
        assert pretty_alone.returncode == 0
        assert json.loads(pretty_alone.stdout) == payload

        # Depth zero emits only the root; deeper values include descendants.
        payload = read_json(run_output(["-j", "--depth", "0", root]))
        assert "children" not in payload
        payload = read_json(run_output(["-j", "-d2", root]))
        sub = next(child for child in payload["children"]
                   if child["name"] == "sub")
        assert {child["name"] for child in sub["children"]} == {"nested", "deep"}
        deep = next(child for child in sub["children"]
                    if child["name"] == "deep")
        assert "children" not in deep
        payload = read_json(run_output(["--json", "--depth=3", root]))
        sub = next(child for child in payload["children"]
                   if child["name"] == "sub")
        deep = next(child for child in sub["children"]
                    if child["name"] == "deep")
        assert [child["name"] for child in deep["children"]] == ["leaf"]

        # JSON accepts the same separate and attached output filenames as text.
        output = os.path.join(base, "results.json")
        result = run_output(["-j", output, root])
        assert result.returncode == 0
        assert result.stdout == b"" and result.stderr == b""
        with open(output, "rb") as stream:
            assert json.loads(stream.read())["path"] == root
        for option in ("--json=", "-j"):
            attached = os.path.join(base, "attached-" + str(len(option)) + ".json")
            result = run_output([option + attached, root])
            assert result.returncode == 0
            assert result.stdout == b"" and result.stderr == b""
            with open(attached, "rb") as stream:
                assert json.loads(stream.read())["path"] == root

        # Verbose JSON includes the details-dialog metadata.
        payload = read_json(run_output(["--json", "--verbose", root]))
        for key in ("size_human", "modified", "device", "inode", "status"):
            assert key in payload
        assert payload["entries"] == 3
        sub = next(child for child in payload["children"]
                   if child["name"] == "sub")
        assert sub["entries"] == 2
        regular = next(child for child in payload["children"]
                       if child["name"] == "a")
        assert "entries" not in regular
        assert regular["status"] == "OK"

        # Verbose text prints the same fields as details blocks.
        result = run_output(["--verbose", root])
        assert result.returncode == 0 and result.stderr == b""
        text = result.stdout.decode("utf-8")
        for needle in ("Name: ", "Path: ", "Type: Regular file",
                       "Size: 3 B (3 bytes)", "Modified: ", "Device: ",
                       "Inode: ", "Entries: 2", "Status: OK"):
            assert needle in text
        result = run_output(["-o", "--verbose", root])
        assert result.returncode == 0
        assert b"Name: " in result.stdout and b"Status: OK" in result.stdout

        # Depth is JSON-only and must be a non-negative integer.
        for arguments in (["--depth", "2", root],
                          ["--json", "--depth", "-1", root],
                          ["--json", "--depth", "invalid", root]):
            result = run_output(arguments)
            assert result.returncode != 0
            assert b"choose root directory" not in result.stdout + result.stderr
        result = run_output(["-o", "--pretty", root])
        assert result.returncode != 0
        assert b"--pretty requires --json" in result.stderr


def test_command_line_help():
    for option in ("-h", "--help"):
        result = subprocess.run([BINARY, option], check=True,
                                capture_output=True, text=True)
        assert result.stderr == ""
        assert result.stdout.startswith("Usage: ")
        assert "\nOptions:\n" in result.stdout
        assert "\nOutput files:\n" in result.stdout
        assert "\nExamples:\n" in result.stdout
        assert "-h, --help" in result.stdout
        assert "-o, --output[=file]" in result.stdout
        assert "-j, --json[=file]" in result.stdout


def test_version_option():
    for option in ("-V", "--version"):
        result = subprocess.run([BINARY, option], check=True,
                                capture_output=True, text=True)
        assert re.fullmatch(r"tuidirstat \d+\.\d+\.\d+\n", result.stdout)
        assert result.stderr == ""


def main():
    test_command_line_help()
    test_version_option()
    test_help_dialog()
    test_picker_keyboard()
    test_picker_completion()
    test_picker_mouse()
    test_scan_ctrl_c_after_picker()
    test_splash_centered()
    test_virtual_filesystem_notice()
    test_quiet_option()
    test_output_option()
    test_json_and_verbose_options()
    test_navigation_and_mouse()
    test_file_double_click_headless()
    test_file_double_click_graphical()
    test_treemap_unicode_borders()
    test_home_end_sequences()
    test_unreadable_directory()
    test_delete_confirmation()
    test_context_menu()
    test_context_menu_directory()
    test_delete_refresh_after_external_removal()
    test_stale_mouse_after_resize()
    test_filename_sanitization()
    test_modification_dates()
    test_list_type_color_blocks()
    test_legend_tooltips()
    print("UI pseudo-terminal tests passed")


if __name__ == "__main__":
    main()
