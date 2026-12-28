"""Finding running viewers and calling their commands."""

from __future__ import annotations

import base64
import itertools
import json
import os
import subprocess
import sys
import time
from dataclasses import dataclass
from pathlib import Path
from typing import Any

from ._transport import Transport, open_transport

PROTOCOL_VERSION = 1

_LAUNCH_POLL_SECONDS = 0.1

# Viewers this process started. On POSIX one that has ended stays a zombie, which
# looks alive, until its Popen object is polled.
_launched: list[subprocess.Popen[bytes]] = []

_ERROR_NAMES = {
    -32700: "ParseError",
    -32600: "InvalidRequest",
    -32601: "MethodNotFound",
    -32602: "InvalidParams",
    1000: "NoSlide",
    1001: "Busy",
    1002: "Refused",
    1003: "NotFound",
    1004: "Failed",
    1005: "Timeout",
    1006: "Superseded",
    1007: "StaleContext",
}


class ViewerError(Exception):
    """An error the viewer answered with, or a viewer that could not be chosen.

    ``code`` is 0 for the errors this package raises itself: ``NoViewer``,
    ``AmbiguousViewer``, ``ProtocolVersion``, ``LaunchFailed`` and
    ``MalformedReply``.
    """

    def __init__(self, code: int, name: str, message: str, data: dict[str, Any] | None = None) -> None:
        super().__init__(f"{name}: {message}")
        self.code = code
        self.name = name
        self.message = message
        self.data = data if data is not None else {}


@dataclass(frozen=True)
class Instance:
    """One running viewer, as its instance file describes it."""

    pid: int
    server_name: str
    application_version: str
    protocol_version: int
    started_at: str
    path: Path


def instance_directory() -> Path:
    """The per-user folder where running viewers write their instance files."""
    if os.name == "nt":
        local = os.environ.get("LOCALAPPDATA")
        base = Path(local) if local else Path.home() / "AppData" / "Local"
    elif sys.platform == "darwin":
        base = Path.home() / "Library" / "Application Support"
    else:
        data_home = os.environ.get("XDG_DATA_HOME")
        base = Path(data_home) if data_home else Path.home() / ".local" / "share"
    return base / "SlideIO" / "SlideIO Viewer" / "automation"


def process_is_alive(pid: int) -> bool:
    """Whether a process with this id is running."""
    if pid <= 0:
        return False
    if os.name == "nt":
        return _windows_process_is_alive(pid)
    try:
        os.kill(pid, 0)
    except PermissionError:
        return True
    except (OSError, OverflowError):
        return False
    return True


def _windows_process_is_alive(pid: int) -> bool:
    import ctypes
    from ctypes import wintypes

    query_limited_information = 0x1000
    still_active = 259
    if pid > 0xFFFFFFFF:  # ctypes would truncate it into another process's id
        return False
    kernel32 = ctypes.WinDLL("kernel32")
    kernel32.OpenProcess.restype = wintypes.HANDLE
    kernel32.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
    kernel32.GetExitCodeProcess.argtypes = [wintypes.HANDLE, wintypes.LPDWORD]
    kernel32.CloseHandle.argtypes = [wintypes.HANDLE]
    process = kernel32.OpenProcess(query_limited_information, False, pid)
    if not process:
        return False
    try:
        exit_code = wintypes.DWORD()
        return bool(kernel32.GetExitCodeProcess(process, ctypes.byref(exit_code))) and exit_code.value == still_active
    finally:
        kernel32.CloseHandle(process)


def _read_instance(path: Path) -> Instance | None:
    try:
        record = json.loads(path.read_text(encoding="utf-8"))
        instance = Instance(
            pid=int(record["pid"]),
            server_name=str(record["serverName"]),
            application_version=str(record.get("applicationVersion", "")),
            protocol_version=int(record["protocolVersion"]),
            started_at=str(record.get("startedAt", "")),
            path=path,
        )
    except (OSError, ValueError, OverflowError, KeyError, TypeError):
        return None  # gone since the listing, or not an instance file
    return instance if instance.server_name else None


def list_instances(directory: Path | None = None) -> list[Instance]:
    """The running viewers that accept clients, sorted by process id.

    Files that cannot be read and files of processes that have ended are skipped.
    """
    _launched[:] = [process for process in _launched if process.poll() is None]
    found = (_read_instance(path) for path in (directory or instance_directory()).glob("*.json"))
    return sorted((i for i in found if i is not None and process_is_alive(i.pid)), key=lambda i: i.pid)


class ViewerClient:
    """A connection to one viewer, for one caller at a time.

    ``timeout`` is how many seconds a call waits for its reply unless it is
    given its own. ``instance`` is the viewer at the other end, when known.
    """

    def __init__(self, transport: Transport, timeout: float = 30.0, instance: Instance | None = None) -> None:
        self._transport = transport
        self._timeout = timeout
        self._instance = instance
        self._closed = False
        self._ids = itertools.count(1)
        self._parked: dict[int, dict[str, Any]] = {}
        self._catalog: list[dict[str, Any]] | None = None

    @property
    def instance(self) -> Instance | None:
        """The viewer ``connect`` chose; ``None`` for a client made on a bare transport."""
        return self._instance

    def call(self, method: str, *, timeout: float | None = None, **params: Any) -> Any:
        """Run one viewer command and return its result.

        Raises ``ViewerError`` when the viewer answers with an error, or named
        ``MalformedReply`` when it answers with something that is not a JSON-RPC
        message; ``TimeoutError`` when it does not answer in time; and
        ``ConnectionError`` when the connection is lost or was closed. After a malformed reply,
        a timeout or a lost connection the command may still have run.
        """
        if self._closed:
            raise ConnectionError("the connection is closed")
        request_id = next(self._ids)
        request = {"jsonrpc": "2.0", "id": request_id, "method": method, "params": params}
        line = json.dumps(request, separators=(",", ":"), allow_nan=False).encode("utf-8") + b"\n"
        deadline = time.monotonic() + (self._timeout if timeout is None else timeout)
        self._transport.write_line(line)
        reply = self._await_reply(request_id, deadline)
        if "error" in reply:
            raise _viewer_error(reply["error"])
        return reply.get("result")

    @property
    def catalog(self) -> list[dict[str, Any]]:
        """The viewer's commands with their descriptions and schemas, fetched once."""
        if self._catalog is None:
            self._catalog = self.describe()["commands"]
        return self._catalog

    def describe(self) -> dict[str, Any]:
        """The viewer's version, protocol version and command catalogue."""
        return self.call("viewer.describe")

    def snapshot(self, **params: Any) -> tuple[bytes | None, dict[str, Any]]:
        """Run ``view.snapshot`` and return the PNG bytes and the rest of the result.

        The bytes are ``None`` when ``savePath`` made the viewer write the file
        itself. The image shows the slide and may contain patient data.
        """
        result = dict(self.call("view.snapshot", **params))
        png = result.pop("png", None)
        return (None if png is None else base64.b64decode(png)), result

    def close(self) -> None:
        """Close the connection. The viewer keeps running."""
        self._closed = True
        self._transport.close()

    def __enter__(self) -> ViewerClient:
        return self

    def __exit__(self, *exc_info: object) -> None:
        self.close()

    def _await_reply(self, request_id: int, deadline: float) -> dict[str, Any]:
        while request_id not in self._parked:
            reply = _parse_reply(self._transport.read_line(deadline - time.monotonic()))
            reply_id = reply.get("id")
            if reply_id is None and "error" in reply:
                return reply  # the viewer could not read the request's id, and only this call is waiting
            if isinstance(reply_id, int) and reply_id >= request_id:  # a lower id answers a call that has given up
                self._parked[reply_id] = reply
        return self._parked.pop(request_id)


def _parse_reply(line: bytes) -> dict[str, Any]:
    try:
        reply = json.loads(line)
    except ValueError:
        reply = None
    if not isinstance(reply, dict) or not isinstance(reply.get("error", {}), dict):
        raise ViewerError(code=0, name="MalformedReply", message=f"not a JSON-RPC message: {line[:80]!r}")
    return reply


def _viewer_error(error: dict[str, Any]) -> ViewerError:
    code = error.get("code", 0)
    data = error.get("data")
    if not isinstance(data, dict):
        data = {}
    name = data.get("name") or _ERROR_NAMES.get(code, "Error")
    return ViewerError(code=code, name=name, message=error.get("message", ""), data=data)


def connect(
    instance: int | None = None,
    *,
    launch: bool = False,
    executable: str | None = None,
    timeout: float = 10.0,
    directory: Path | None = None,
) -> ViewerClient:
    """Connect to a running viewer, or start one.

    The only running viewer is used; with several, ``instance`` is the process
    id of the one to use. When none is running and no ``instance`` is named,
    ``launch`` starts one from ``executable`` (``slideio-viewer`` on the PATH by
    default) and waits up to ``timeout`` seconds for it.

    Raises ``ViewerError`` named ``NoViewer``, ``AmbiguousViewer``,
    ``LaunchFailed`` or ``ProtocolVersion``, and ``ConnectionError`` when the
    chosen viewer does not accept the connection.
    """
    instances = list_instances(directory)
    if launch and instance is None and not instances:
        chosen = _launch(executable or "slideio-viewer", timeout, directory)
    else:
        chosen = _choose(instance, instances)
    if chosen.protocol_version != PROTOCOL_VERSION:
        raise ViewerError(
            code=0,
            name="ProtocolVersion",
            message=f"viewer {chosen.pid} speaks protocol {chosen.protocol_version}, "
            f"this client speaks {PROTOCOL_VERSION}",
        )
    return ViewerClient(open_transport(chosen.server_name), instance=chosen)


def _choose(pid: int | None, instances: list[Instance]) -> Instance:
    pids = ", ".join(str(i.pid) for i in instances)
    if pid is not None:
        for candidate in instances:
            if candidate.pid == pid:
                return candidate
        raise ViewerError(code=0, name="NoViewer", message=f"no viewer with pid {pid}; running: {pids or 'none'}")
    if not instances:
        raise ViewerError(
            code=0,
            name="NoViewer",
            message="no running viewer accepts automation clients; start one or pass launch=True",
        )
    if len(instances) > 1:
        raise ViewerError(
            code=0, name="AmbiguousViewer", message=f"several viewers are running, pass instance=<pid>: {pids}"
        )
    return instances[0]


def _resolve_executable(executable: str) -> str | None:
    """What to start for ``executable``, or ``None`` when the PATH does not hold it.

    A bare name is only ever looked up on the PATH. Windows would search the
    current directory first, so a file planted there could run instead.
    """
    if os.path.dirname(executable):
        return os.path.abspath(executable)  # Windows does not start a relative path with forward slashes
    if os.name != "nt":
        return executable
    name = executable if executable.lower().endswith(".exe") else executable + ".exe"
    for folder in os.environ.get("PATH", "").split(os.pathsep):
        candidate = os.path.join(folder, name)
        if os.path.isabs(folder) and os.path.isfile(candidate):
            return candidate
    return None


def _launch(executable: str, timeout: float, directory: Path | None) -> Instance:
    known = {i.pid for i in list_instances(directory)}
    command = _resolve_executable(executable)
    if command is None:
        raise ViewerError(code=0, name="LaunchFailed", message=f"{executable} is not on the PATH")
    try:
        # Detached from our streams: an MCP server's stdout is its protocol channel.
        process = subprocess.Popen(
            [command],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            start_new_session=True,
        )
    except OSError as error:
        raise ViewerError(code=0, name="LaunchFailed", message=f"cannot start {executable}: {error}") from error
    _launched.append(process)
    deadline = time.monotonic() + timeout
    while True:
        exit_code = process.poll()
        expired = time.monotonic() >= deadline
        started = [i for i in list_instances(directory) if i.pid not in known]
        for candidate in started:
            if candidate.pid == process.pid:
                return candidate
        # Another new viewer is ours only when we started a launcher script, which has then ended.
        if started and (exit_code == 0 or expired):
            return started[0]
        if exit_code:
            raise ViewerError(code=0, name="LaunchFailed", message=f"{executable} exited with code {exit_code}")
        if expired:
            reason = (
                "local automation clients may be disabled in its preferences"
                if exit_code is None
                else f"it exited with code {exit_code}"
            )
            raise ViewerError(
                code=0, name="LaunchFailed", message=f"{executable} accepted no clients within {timeout:g} s; {reason}"
            )
        time.sleep(_LAUNCH_POLL_SECONDS)
