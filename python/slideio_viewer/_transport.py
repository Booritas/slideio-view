"""Line transports to the viewer's local endpoint.

Every transport raises ``ConnectionError`` once the viewer has gone and
``TimeoutError`` when no whole line arrives in time. A timed-out read loses
nothing: the next one continues where it stopped.
"""

from __future__ import annotations

import os
import queue
import socket
import threading
import time
from typing import Protocol

_READ_CHUNK_BYTES = 1 << 20


class Transport(Protocol):
    """A bidirectional stream of ``\\n``-terminated lines, for one caller at a time."""

    def write_line(self, data: bytes) -> None:
        """Send one line, its ``\\n`` included."""

    def read_line(self, timeout: float) -> bytes:
        """Return the next line, its ``\\n`` included, waiting at most ``timeout`` seconds."""

    def close(self) -> None:
        """Close the connection. Closing twice is harmless."""


class _LineBuffer:
    """Splits a byte stream into lines without rescanning a long partial one."""

    def __init__(self) -> None:
        self._data = bytearray()
        self._scanned = 0

    def feed(self, chunk: bytes) -> None:
        self._data += chunk

    def next_line(self) -> bytes | None:
        end = self._data.find(b"\n", self._scanned)
        if end < 0:
            self._scanned = len(self._data)
            return None
        line = bytes(self._data[: end + 1])
        del self._data[: end + 1]
        self._scanned = 0
        return line


class NamedPipeTransport:
    """A Windows named pipe, read by a thread so that a read can time out.

    Windows serialises I/O on a synchronous handle: while one thread blocks in a
    read, a write from another waits for that read to end, and the reply it
    waits for is never requested. The reader therefore asks how much has arrived
    and reads only that, so it never blocks inside the handle.
    """

    _MIN_POLL_SECONDS = 0.001
    _MAX_POLL_SECONDS = 0.05

    def __init__(self, name: str) -> None:
        try:
            self._file = open(name, "r+b", buffering=0)
        except OSError as error:
            raise ConnectionError(f"cannot open {name}: {error}") from error
        self._lines: queue.Queue[bytes | None] = queue.Queue()  # None marks the end of the stream
        self._closed = False
        self._wake = threading.Event()
        self._reader = threading.Thread(target=self._read_lines, name="slideio-viewer-pipe", daemon=True)
        self._reader.start()

    def write_line(self, data: bytes) -> None:
        if self._closed:
            raise ConnectionError("the connection is closed")
        remaining = memoryview(data)
        try:
            while remaining:
                remaining = remaining[self._file.write(remaining) :]
        except OSError as error:
            raise ConnectionError(f"the viewer closed the connection: {error}") from error
        self._wake.set()

    def read_line(self, timeout: float) -> bytes:
        try:
            line = self._lines.get(timeout=max(timeout, 0))
        except queue.Empty:
            raise TimeoutError(f"no reply within {timeout:g} s") from None
        if line is None:
            self._lines.put(None)  # for the next read
            raise ConnectionError("the viewer closed the connection")
        return line

    def close(self) -> None:
        self._closed = True
        self._wake.set()
        self._reader.join()
        self._file.close()

    def _read_lines(self) -> None:
        descriptor = self._file.fileno()
        buffer = _LineBuffer()
        delay = self._MIN_POLL_SECONDS
        try:
            while not self._closed:
                available = _bytes_available(descriptor)
                if available:
                    buffer.feed(os.read(descriptor, min(available, _READ_CHUNK_BYTES)))
                    while (line := buffer.next_line()) is not None:
                        self._lines.put(line)
                    delay = self._MIN_POLL_SECONDS
                elif self._wake.wait(delay):
                    self._wake.clear()
                    delay = self._MIN_POLL_SECONDS
                else:
                    delay = min(delay * 2, self._MAX_POLL_SECONDS)
        except OSError:
            pass  # the other end has gone; the end marker says so
        finally:
            self._lines.put(None)


class UnixSocketTransport:
    """A Unix domain socket."""

    def __init__(self, name: str) -> None:
        self._socket = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        try:
            self._socket.connect(name)
        except OSError as error:
            self._socket.close()
            raise ConnectionError(f"cannot open {name}: {error}") from error
        self._buffer = _LineBuffer()

    def write_line(self, data: bytes) -> None:
        try:
            # A write cut short by a timeout would leave half a line on the wire.
            self._socket.settimeout(None)
            self._socket.sendall(data)
        except OSError as error:
            raise ConnectionError(f"the viewer closed the connection: {error}") from error

    def read_line(self, timeout: float) -> bytes:
        deadline = time.monotonic() + timeout
        while (line := self._buffer.next_line()) is None:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise TimeoutError(f"no reply within {timeout:g} s")
            try:
                self._socket.settimeout(remaining)
                chunk = self._socket.recv(_READ_CHUNK_BYTES)
            except TimeoutError:
                continue
            except OSError as error:
                raise ConnectionError(f"the viewer closed the connection: {error}") from error
            if not chunk:
                raise ConnectionError("the viewer closed the connection")
            self._buffer.feed(chunk)
        return line

    def close(self) -> None:
        self._socket.close()


def open_transport(server_name: str) -> Transport:
    """Connect to the endpoint an instance file names, or raise ``ConnectionError``."""
    if os.name == "nt":
        return NamedPipeTransport(server_name)
    return UnixSocketTransport(server_name)


if os.name == "nt":
    import ctypes
    import msvcrt
    from ctypes import wintypes

    _peek_named_pipe = ctypes.WinDLL("kernel32", use_last_error=True).PeekNamedPipe
    _peek_named_pipe.restype = wintypes.BOOL
    _peek_named_pipe.argtypes = [
        wintypes.HANDLE,
        wintypes.LPVOID,
        wintypes.DWORD,
        wintypes.LPDWORD,
        wintypes.LPDWORD,
        wintypes.LPDWORD,
    ]

    def _bytes_available(descriptor: int) -> int:
        """How many bytes a read would return now; ``OSError`` once the pipe is broken."""
        available = wintypes.DWORD()
        handle = msvcrt.get_osfhandle(descriptor)
        if not _peek_named_pipe(handle, None, 0, None, ctypes.byref(available), None):
            raise ctypes.WinError(ctypes.get_last_error())
        return available.value
