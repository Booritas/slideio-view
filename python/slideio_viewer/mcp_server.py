"""``slideio-viewer-mcp``: a running SlideIO Viewer as MCP tools, over stdio.

A snapshot is a picture of the slide and may contain protected health
information (PHI). Every tool result, pictures included, goes to the MCP client
and from there to the model endpoint it uses. Use this server only where that
endpoint is approved for such data under the HIPAA Security Rule and the GDPR.

There is one tool per viewer command, built from the viewer's own catalogue when
the server starts. A viewer that gains commands later needs an MCP server
restart. Standard output carries the protocol, so everything else is logged to
standard error.
"""

from __future__ import annotations

import argparse
import copy
import functools
import json
import logging
from collections.abc import Callable, Sequence
from typing import Any

import anyio
import anyio.to_thread
from mcp.server import Server
from mcp.server.stdio import stdio_server
from mcp.types import ImageContent, TextContent, Tool

from .client import ViewerClient, ViewerError, connect

_LOG = logging.getLogger(__name__)

_TOOL_PREFIX = "viewer_"
_ONLY_IF_UNMOVED = "only_if_unmoved"
_GUARDED_COMMANDS = frozenset({"view.navigate", "view.snapshot"})
# These may raise the viewer's revision without reporting the new one.
_REVISION_RAISING_COMMANDS = frozenset(
    {
        "slide.open",
        "slide.set_scene",
        "channels.set",
        "layers.set",
        "layers.set_active",
        "results.open",
        "results.close",
        "results.reload",
    }
)
# After these the view is a new one, whatever the user did to the last.
_NEW_VIEW_COMMANDS = frozenset({"slide.open", "slide.set_scene"})
_SLOW_COMMANDS = frozenset({"slide.open", "results.open"})
_SLOW_TIMEOUT_SECONDS = 120.0
_TIMEOUT_SECONDS = 30.0
_MAX_EXTRA_WAIT_SECONDS = 120.0

_RETRIED_NOTE = "The command was retried after a lost connection and may already have run once."
_NO_REPLY_NOTE = "The command was not repeated: it may still be running or may have run. Check viewer_viewer_state."

_PHI_NOTICE = (
    "Snapshots may contain protected health information (PHI). They are sent to the MCP client and from there to "
    "its model endpoint."
)


class ToolCallError(Exception):
    """A failed tool call. Its text is what the agent reads."""


def tool_name(command: str) -> str:
    """The MCP tool name of a viewer command: ``view.get`` is ``viewer_view_get``."""
    return _TOOL_PREFIX + command.replace(".", "_")


def command_name(tool: str) -> str:
    """The viewer command of an MCP tool name.

    A command is ``<group>.<action>`` and only the action may contain
    underscores, so the first one stands for the dot.
    """
    if not tool.startswith(_TOOL_PREFIX):
        raise ValueError(f"not a viewer tool: {tool}")
    return tool[len(_TOOL_PREFIX) :].replace("_", ".", 1)


def build_tools(catalog: list[dict[str, Any]]) -> list[Tool]:
    """One tool per command of ``ViewerClient.catalog``, with the command's own schema."""
    return [_build_tool(command) for command in catalog]


def _build_tool(command: dict[str, Any]) -> Tool:
    description = command["description"]
    schema = copy.deepcopy(command["params"])
    if command["name"] in _GUARDED_COMMANDS:
        schema.setdefault("properties", {})[_ONLY_IF_UNMOVED] = {
            "type": "boolean",
            "default": False,
            "description": "Do nothing and return StaleContext when the viewer's state has changed since the last "
            "result you received.",
        }
        description += (
            f" Set {_ONLY_IF_UNMOVED} when you come back after other work, so that a view the user has moved since is "
            "left alone; on StaleContext, ask the user before moving it."
        )
    if command["name"] == "view.snapshot":
        description += (
            " Here a Timeout error's text has only the frame's metadata, not its picture; retry with a longer waitMs."
        )
    return Tool(name=tool_name(command["name"]), description=description, inputSchema=schema)


class ViewerSession:
    """Runs tool calls on one viewer, one at a time.

    ``reconnect`` makes a new client after the connection was lost. It must reach
    the same viewer: another one may show another patient's slide.
    ``last_revision`` is the viewer state the agent last heard of, or made by a
    command of its own. A change by the user leaves it behind.
    """

    def __init__(self, client: ViewerClient, reconnect: Callable[[], ViewerClient]) -> None:
        self._client = client
        self._reconnect = reconnect
        self._lock = anyio.Lock()
        self.last_revision: int | None = None

    async def call_tool(self, name: str, arguments: dict[str, Any]) -> list[TextContent | ImageContent]:
        """Run one tool and return its content, a snapshot's picture first.

        Raises ``ToolCallError`` when the viewer refuses the command or cannot be
        reached. The MCP SDK turns that into a result with ``isError`` set.
        """
        async with self._lock:
            # In a thread, so that a slow command does not hold up the protocol.
            result = await anyio.to_thread.run_sync(self._run, command_name(name), dict(arguments))
        content: list[TextContent | ImageContent] = []
        if isinstance(result, dict) and "png" in result:
            result = dict(result)
            png = result.pop("png")
            if png is not None:
                content.append(ImageContent(type="image", data=png, mimeType="image/png"))
        content.append(TextContent(type="text", text=_to_json(result)))
        return content

    def _run(self, command: str, params: dict[str, Any]) -> Any:
        if command in _GUARDED_COMMANDS and params.pop(_ONLY_IF_UNMOVED, False) and "expectedRevision" not in params:
            params["expectedRevision"] = self._known_revision()
        if command in _REVISION_RAISING_COMMANDS:
            result = self._run_tracked(command, params)
        else:
            result = self._call(command, params)
        self._remember_revision(result)
        return result

    def _known_revision(self) -> int:
        """The last revision, or the current one when the agent has not heard of any yet."""
        if self.last_revision is None:
            self._remember_revision(self._call("viewer.state", {}))
        if self.last_revision is None:
            raise ToolCallError("The viewer did not report its revision, so nothing was done.")
        return self.last_revision

    def _run_tracked(self, command: str, params: dict[str, Any]) -> Any:
        """Run a command and take over the revision it leads to, unless the user changed something before it.

        A change the user makes while the command runs cannot be told from the
        command's own.
        """
        before = self._read_revision()
        expected = self.last_revision is None or before == self.last_revision
        try:
            result = self._call(command, params)
            expected = expected or command in _NEW_VIEW_COMMANDS
        finally:  # a command that fails can have changed something too
            after = self._read_revision()
            if expected and after is not None:
                self.last_revision = after
        return result

    def _read_revision(self) -> int | None:
        """The viewer's current revision, or ``None`` when it cannot be read."""
        try:
            return _revision_of(self._client.call("viewer.state", timeout=_TIMEOUT_SECONDS))
        except (ViewerError, OSError) as error:
            _LOG.warning("viewer.state: %s", error)
            return None

    def _call(self, command: str, params: dict[str, Any]) -> Any:
        """Call the viewer, once more on a new connection when the first was lost.

        A missing reply is not a lost connection: the command may still be
        running, and sending it again would run it twice.
        """
        timeout = _timeout_for(command, params)
        retried = False
        try:
            try:
                return self._client.call(command, timeout=timeout, **params)
            except ConnectionError as error:
                _LOG.warning("%s: %s; reconnecting to retry it once", command, error)
                self._client.close()
                self._client = self._reconnect()
                retried = True
                return self._client.call(command, timeout=timeout, **params)
        except (ViewerError, OSError) as error:
            if isinstance(error, ViewerError):
                self._remember_revision(error.data)
            text = _describe(error)
            if isinstance(error, TimeoutError):
                text = f"{text}\n{_NO_REPLY_NOTE}"
            raise ToolCallError(f"{text}\n{_RETRIED_NOTE}" if retried else text) from error

    def _remember_revision(self, value: Any) -> None:
        revision = _revision_of(value)
        if revision is not None:
            self.last_revision = revision


def _revision_of(value: Any) -> int | None:
    revision = value.get("revision") if isinstance(value, dict) else None
    return revision if isinstance(revision, int) and not isinstance(revision, bool) else None


def _timeout_for(command: str, params: dict[str, Any]) -> float:
    if command in _SLOW_COMMANDS:
        return _SLOW_TIMEOUT_SECONDS
    wait_ms = params.get("waitMs") if command == "view.snapshot" else None
    if isinstance(wait_ms, (int, float)) and wait_ms > 0:
        # The viewer may take that long before it answers.
        return _TIMEOUT_SECONDS + min(wait_ms / 1000, _MAX_EXTRA_WAIT_SECONDS)
    return _TIMEOUT_SECONDS


def _describe(error: ViewerError | OSError) -> str:
    if isinstance(error, OSError):
        return f"{type(error).__name__}: {error}"
    # A snapshot that timed out carries its unfinished picture, megabytes of base64.
    data = {key: value for key, value in error.data.items() if key != "png"}
    text = f"{error.name}: {error.message}"
    return f"{text}\n{_to_json(data)}" if data else text


def _to_json(value: Any) -> str:
    return json.dumps(value, ensure_ascii=False)


async def serve(session: ViewerSession, tools: list[Tool]) -> None:
    """Answer MCP requests on standard input and output until the client leaves."""
    server: Server = Server("slideio-viewer")

    @server.list_tools()
    async def list_tools() -> list[Tool]:
        return tools

    @server.call_tool()
    async def call_tool(name: str, arguments: dict[str, Any]) -> list[TextContent | ImageContent]:
        return await session.call_tool(name, arguments)

    async with stdio_server() as (read_stream, write_stream):
        await server.run(read_stream, write_stream, server.create_initialization_options())


def main(argv: Sequence[str] | None = None) -> int:
    """Connect to a viewer and serve it as MCP tools over stdio.

    Snapshots may contain PHI and are sent to the MCP client and from there to
    its model endpoint.
    """
    parser = argparse.ArgumentParser(
        prog="slideio-viewer-mcp", description="Offers a running SlideIO Viewer to an MCP client.", epilog=_PHI_NOTICE
    )
    parser.add_argument("--instance", type=int, metavar="PID", help="process id of the viewer, when several run")
    parser.add_argument("--launch", action="store_true", help="start a viewer when none is running")
    parser.add_argument("--executable", metavar="PATH", help="the viewer --launch starts (default: from the PATH)")
    arguments = parser.parse_args(argv)
    if arguments.executable and not arguments.launch:
        parser.error("--executable needs --launch")

    logging.basicConfig(level=logging.INFO, format="%(levelname)s %(name)s: %(message)s")  # to standard error
    _LOG.warning(_PHI_NOTICE)

    try:
        client = connect(instance=arguments.instance, launch=arguments.launch, executable=arguments.executable)
        tools = build_tools(client.catalog)
    except (ViewerError, OSError) as error:
        _LOG.error("cannot use the viewer: %s", error)
        return 1
    # Only ever back to this viewer, whichever way it was found.
    reconnect = functools.partial(connect, instance=client.instance.pid)
    _LOG.info("serving %d tools of viewer %d", len(tools), client.instance.pid)
    anyio.run(serve, ViewerSession(client, reconnect), tools)
    return 0
