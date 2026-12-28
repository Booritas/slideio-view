"""The real transports against a small server in this process."""

from __future__ import annotations

import os
import socket
import threading
import time
import uuid

import pytest

from slideio_viewer._transport import open_transport

LARGE_REPLY = b"x" * 4_000_000 + b"\n"


class PipeServer:
    """One byte-mode named-pipe connection, like the one QLocalServer makes."""

    def __init__(self) -> None:
        import _winapi

        self._winapi = _winapi
        self.name = rf"\\.\pipe\slideio-viewer-test-{uuid.uuid4().hex}"
        self._handle = _winapi.CreateNamedPipe(
            self.name, _winapi.PIPE_ACCESS_DUPLEX, _winapi.PIPE_WAIT, 1, 65536, 65536, 0, _winapi.NULL
        )

    def accept(self) -> None:
        try:
            self._winapi.ConnectNamedPipe(self._handle)
        except OSError as error:
            if error.winerror != 535:  # ERROR_PIPE_CONNECTED: the client was first
                raise

    def receive(self) -> bytes:
        return self._winapi.ReadFile(self._handle, 65536)[0]

    def send(self, data: bytes) -> None:
        self._winapi.WriteFile(self._handle, data)

    def close(self) -> None:
        self._winapi.CloseHandle(self._handle)


class SocketServer:
    def __init__(self, directory) -> None:
        self.name = str(directory / "s")
        self._listener = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self._listener.bind(self.name)
        self._listener.listen(1)

    def accept(self) -> None:
        self._connection = self._listener.accept()[0]

    def receive(self) -> bytes:
        return self._connection.recv(65536)

    def send(self, data: bytes) -> None:
        self._connection.sendall(data)

    def close(self) -> None:
        self._connection.close()
        self._listener.close()


@pytest.fixture
def server(tmp_path):
    return PipeServer() if os.name == "nt" else SocketServer(tmp_path)


def run(target) -> threading.Thread:
    thread = threading.Thread(target=target, daemon=True)
    thread.start()
    return thread


def test_a_read_that_times_out_does_not_block_the_next_write(server):
    received = []

    def serve() -> None:
        server.accept()
        received.append(server.receive())
        server.send(b"one\ntw")
        server.send(b"o\n")
        server.send(LARGE_REPLY)

    serving = run(serve)
    transport = open_transport(server.name)
    with pytest.raises(TimeoutError):
        transport.read_line(0.2)

    writing = run(lambda: transport.write_line(b"hello\n"))
    writing.join(5)
    assert not writing.is_alive(), "the write is blocked behind the pending read"
    assert transport.read_line(5) == b"one\n"
    assert transport.read_line(5) == b"two\n"
    assert transport.read_line(10) == LARGE_REPLY
    assert received == [b"hello\n"]
    serving.join(5)
    transport.close()
    server.close()


def test_a_closed_server_ends_the_read_at_once(server):
    def serve() -> None:
        server.accept()
        server.receive()
        server.close()

    run(serve)
    transport = open_transport(server.name)
    transport.write_line(b"hello\n")
    started = time.monotonic()
    for _ in range(2):  # the second read must not wait either
        with pytest.raises(ConnectionError):
            transport.read_line(30)
    assert time.monotonic() - started < 5
    with pytest.raises(ConnectionError):
        transport.write_line(b"again\n")
    transport.close()
    transport.close()


def test_an_absent_server_is_a_connection_error(tmp_path):
    name = r"\\.\pipe\slideio-viewer-test-absent" if os.name == "nt" else str(tmp_path / "absent")
    with pytest.raises(ConnectionError):
        open_transport(name)
