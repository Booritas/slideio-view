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
    ``AmbiguousViewer``, ``ProtocolVersion`` and ``LaunchFailed``.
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
    except (OSError, ValueError, KeyError, TypeError):
        return None  # gone since the listing, or not an instance file
    return instance if instance.server_name else None


def list_instances(directory: Path | None = None) -> list[Instance]:
    """The running viewers that accept clients, sorted by process id.

    Files that cannot be read and files of processes that have ended are skipped.
    """
    found = (_read_instance(path) for path in (directory or instance_directory()).glob("*.json"))
    return sorted((i for i in found if i is not None and process_is_alive(i.pid)), key=lambda i: i.pid)


class ViewerClient:
    """A connection to one viewer, for one caller at a time.

    ``timeout`` is how many seconds a call waits for its reply unless it is
    given its own.
    """

    def __init__(self, transport: Transport, timeout: float = 30.0) -> None:
        self._transport = transport
        self._timeout = timeout
        self._ids = itertools.count(1)
        self._parked: dict[int, dict[str, Any]] = {}
        self._catalog: list[dict[str, Any]] | None = None

    def call(self, method: str, *, timeout: float | None = None, **params: Any) -> Any:
        """Run one viewer command and return its result.

        Raises ``ViewerError`` when the viewer answers with an error,
        ``TimeoutError`` when it does not answer in time and ``ConnectionError``
        when the connection is lost. After either of the last two the command
        may still have run.
        """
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
        self._transport.close()

    def __enter__(self) -> ViewerClient:
        return self

    def __exit__(self, *exc_info: object) -> None:
        self.close()

    def _await_reply(self, request_id: int, deadline: float) -> dict[str, Any]:
        while request_id not in self._parked:
            reply = json.loads(self._transport.read_line(deadline - time.monotonic()))
            reply_id = reply.get("id")
            if reply_id is None:
                return reply  # the viewer could not read the request's id, and only this call is waiting
            if reply_id >= request_id:  # a lower id answers a call that has given up
                self._parked[reply_id] = reply
        return self._parked.pop(request_id)


def _viewer_error(error: dict[str, Any]) -> ViewerError:
    code = error.get("code", 0)
    data = error.get("data") or {}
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

    Without arguments the only running viewer is used; with several,
    ``instance`` is the process id of the one to use. ``launch`` always starts
    a new viewer from ``executable`` (``slideio-viewer`` on the PATH by default)
    and waits up to ``timeout`` seconds for it.

    Raises ``ViewerError`` named ``NoViewer``, ``AmbiguousViewer``,
    ``LaunchFailed`` or ``ProtocolVersion``, and ``ConnectionError`` when the
    chosen viewer does not accept the connection.
    """
    if launch:
        if instance is not None:
            raise ValueError("give either instance or launch, not both")
        chosen = _launch(executable or "slideio-viewer", timeout, directory)
    else:
        chosen = _choose(instance, list_instances(directory))
    if chosen.protocol_version != PROTOCOL_VERSION:
        raise ViewerError(
            code=0,
            name="ProtocolVersion",
            message=f"viewer {chosen.pid} speaks protocol {chosen.protocol_version}, "
            f"this client speaks {PROTOCOL_VERSION}",
        )
    return ViewerClient(open_transport(chosen.server_name))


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


def _launch(executable: str, timeout: float, directory: Path | None) -> Instance:
    known = {i.pid for i in list_instances(directory)}
    # Windows does not start a relative path written with forward slashes.
    command = os.path.abspath(executable) if os.path.isfile(executable) else executable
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
    deadline = time.monotonic() + timeout
    while True:
        started = [i for i in list_instances(directory) if i.pid not in known]
        if started:
            # Another viewer may have started meanwhile. Ours is absent only behind a launcher script.
            return next((i for i in started if i.pid == process.pid), started[0])
        if process.poll():
            raise ViewerError(
                code=0, name="LaunchFailed", message=f"{executable} exited with code {process.returncode}"
            )
        if time.monotonic() >= deadline:
            raise ViewerError(
                code=0,
                name="LaunchFailed",
                message=f"{executable} accepted no clients within {timeout:g} s; "
                "local automation clients may be disabled in its preferences",
            )
        time.sleep(_LAUNCH_POLL_SECONDS)
