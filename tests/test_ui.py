#!/usr/bin/env python3
"""Linux pseudo-terminal regression tests for the interactive interface."""

import fcntl
import os
import pty
import select
import struct
import subprocess
import sys
import tempfile
import termios
import time

BINARY = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else "./tuidirstat")
CLICK_FIRST_ROW = b"\x1b[<0;1;13M\x1b[<0;1;13m"


class Session:
    def __init__(self, root, rows=24, columns=80):
        self.master, slave = pty.openpty()
        fcntl.ioctl(slave, termios.TIOCSWINSZ,
                    struct.pack("HHHH", rows, columns, 0, 0))
        self.process = subprocess.Popen(
            [BINARY, root], stdin=slave, stdout=slave, stderr=slave, close_fds=True)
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
            self.send(b"q")
            self.process.wait(timeout=3)
        self.drain(0.1)
        os.close(self.master)
        assert self.process.returncode == 0, self.process.returncode


def write_file(path, size):
    with open(path, "wb") as stream:
        stream.truncate(size)


def test_navigation_and_mouse():
    with tempfile.TemporaryDirectory(prefix="tuidirstat-ui-") as root:
        os.mkdir(os.path.join(root, "sub"))
        write_file(os.path.join(root, "sub", "large"), 100)
        write_file(os.path.join(root, "small"), 1)
        session = Session(root)
        try:
            session.wait_for(b"Scanning: ")
            session.wait_for(b"tuidirstat")
            assert os.fsencode(root) in session.output
            assert b" entries | " in session.output
            assert b" directories" in session.output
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


def main():
    test_navigation_and_mouse()
    test_home_end_sequences()
    test_unreadable_directory()
    test_stale_mouse_after_resize()
    test_filename_sanitization()
    print("UI pseudo-terminal tests passed")


if __name__ == "__main__":
    main()
