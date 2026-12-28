from __future__ import annotations

import asyncio
import copy
import json
import time
from contextlib import asynccontextmanager
from pathlib import Path

import anyio
import pytest
from mcp import ClientSession
from mcp.shared.memory import create_client_server_memory_streams
from mcp.types import ImageContent, TextContent

from slideio_viewer import ViewerClient, ViewerError, client, mcp_server
from slideio_viewer.mcp_server import ToolCallError, ViewerSession, build_tools, command_name, tool_name

CATALOG = [
    {
        "name": "view.get",
        "description": "Reports the view.",
        "params": {"type": "object", "properties": {}, "additionalProperties": False},
        "result": {"type": "object"},
    },
    {
        "name": "view.snapshot",
        "description": "Takes a picture.",
        "params": {
            "type": "object",
            "properties": {"maxEdge": {"type": "integer"}, "expectedRevision": {"type": "integer"}},
            "additionalProperties": False,
        },
        "result": {"type": "object"},
    },
]


class LostTransport:
    """A connection that fails every read, and once closed refuses writes as a closed file does."""

    def __init__(self, error: Exception) -> None:
        self.error = error
        self.written: list[bytes] = []
        self.closed = False

    def write_line(self, data: bytes) -> None:
        if self.closed:
            raise ValueError("I/O operation on closed file")
        self.written.append(data)

    def read_line(self, timeout: float) -> bytes:
        raise self.error

    def close(self) -> None:
        self.closed = True


def result(value: object, request_id: int = 1) -> bytes:
    return json.dumps({"jsonrpc": "2.0", "id": request_id, "result": value}).encode() + b"\n"


def error(code: int, message: str, data: dict, request_id: int = 1) -> bytes:
    body = {"code": code, "message": message, "data": data}
    return json.dumps({"jsonrpc": "2.0", "id": request_id, "error": body}).encode() + b"\n"


def no_reconnect() -> ViewerClient:
    raise AssertionError("must not reconnect")


def write_instance(directory: Path, pid: int) -> None:
    record = {"pid": pid, "serverName": f"viewer-{pid}", "protocolVersion": 1}
    (directory / f"{pid}.json").write_text(json.dumps(record), encoding="utf-8")


def session_over(transport, reconnect=no_reconnect) -> ViewerSession:
    return ViewerSession(ViewerClient(transport), reconnect)


def call(session: ViewerSession, name: str, arguments: dict | None = None):
    return asyncio.run(session.call_tool(name, arguments or {}))


def sent_methods(transport) -> list[str]:
    return [json.loads(line)["method"] for line in transport.written]


def sent_params(transport, index: int = -1) -> dict:
    return json.loads(transport.written[index])["params"]


@pytest.mark.parametrize(
    ("command", "tool"),
    [
        ("view.get", "viewer_view_get"),
        ("slide.set_scene", "viewer_slide_set_scene"),
        ("results.set_class_color", "viewer_results_set_class_color"),
        ("viewer.describe", "viewer_viewer_describe"),
    ],
)
def test_tool_and_command_names_round_trip(command, tool):
    assert tool_name(command) == tool
    assert command_name(tool) == command


def test_command_name_refuses_a_foreign_tool():
    with pytest.raises(ValueError):
        command_name("other_view_get")


def test_build_tools_makes_one_tool_per_command_without_touching_the_catalog():
    before = copy.deepcopy(CATALOG)
    get, snapshot = build_tools(CATALOG)
    assert (get.name, snapshot.name) == ("viewer_view_get", "viewer_view_snapshot")
    assert get.description == "Reports the view."
    assert get.inputSchema == CATALOG[0]["params"]
    added = snapshot.inputSchema["properties"]["only_if_unmoved"]
    assert (added["type"], added["default"]) == ("boolean", False)
    assert snapshot.inputSchema["additionalProperties"] is False
    assert snapshot.description.startswith("Takes a picture.") and "only_if_unmoved" in snapshot.description
    assert "longer waitMs" in snapshot.description
    assert CATALOG == before


def test_snapshot_returns_the_image_first_and_the_rest_as_text(fake):
    fake.replies.append(result({"png": "iVBORw0=", "width": 4, "revision": 7}))
    session = session_over(fake)
    image, text = call(session, "viewer_view_snapshot")
    assert isinstance(image, ImageContent)
    assert (image.mimeType, image.data) == ("image/png", "iVBORw0=")
    assert isinstance(text, TextContent)
    assert json.loads(text.text) == {"width": 4, "revision": 7}
    assert session.last_revision == 7


def test_snapshot_saved_by_the_viewer_returns_text_only(fake):
    fake.replies.append(result({"png": None, "savedTo": "C:/a.png"}))
    (text,) = call(session_over(fake), "viewer_view_snapshot", {"savePath": "C:/a.png"})
    assert json.loads(text.text) == {"savedTo": "C:/a.png"}


@pytest.mark.parametrize("tool", ["viewer_view_navigate", "viewer_view_snapshot"])
def test_only_if_unmoved_sends_the_last_revision(fake, tool):
    fake.replies.append(result({}))
    session = session_over(fake)
    session.last_revision = 5
    arguments = {"only_if_unmoved": True, "z": 0}
    call(session, tool, arguments)
    assert sent_params(fake) == {"z": 0, "expectedRevision": 5}
    assert arguments == {"only_if_unmoved": True, "z": 0}


def test_an_explicit_expected_revision_is_kept(fake):
    fake.replies.append(result({}))
    session = session_over(fake)
    session.last_revision = 5
    call(session, "viewer_view_navigate", {"only_if_unmoved": True, "expectedRevision": 3})
    assert sent_params(fake) == {"expectedRevision": 3}


def test_only_if_unmoved_false_is_stripped(fake):
    fake.replies.append(result({}))
    session = session_over(fake)
    session.last_revision = 5
    call(session, "viewer_view_navigate", {"only_if_unmoved": False})
    assert sent_params(fake) == {}


def test_only_if_unmoved_reads_the_state_when_no_revision_is_known(fake):
    fake.replies.append(result({"revision": 4}))
    fake.replies.append(result({"revision": 5}, request_id=2))
    session = session_over(fake)
    call(session, "viewer_view_navigate", {"only_if_unmoved": True, "z": 0})
    assert sent_methods(fake) == ["viewer.state", "view.navigate"]
    assert sent_params(fake) == {"expectedRevision": 4, "z": 0}
    assert session.last_revision == 5


def test_only_if_unmoved_does_nothing_when_no_revision_can_be_read(fake):
    fake.replies.append(result({}))
    with pytest.raises(ToolCallError, match="nothing was done"):
        call(session_over(fake), "viewer_view_navigate", {"only_if_unmoved": True, "z": 0})
    assert sent_methods(fake) == ["viewer.state"]


class Viewer:
    """A client of a viewer that raises its revision as the real one does."""

    def __init__(self, revision: int = 10) -> None:
        self.revision = revision
        self.refusal: ViewerError | None = None
        self.raise_by = 2  # one command may raise the revision more than once

    def call(self, method, *, timeout, **params):
        if method in ("viewer.state", "view.get"):
            return {"revision": self.revision}
        if method == "view.navigate":
            if params.get("expectedRevision", self.revision) != self.revision:
                raise ViewerError(1007, "StaleContext", "changed", {"revision": self.revision})
            self.revision += 1
            return {"revision": self.revision}
        self.revision += self.raise_by
        if self.refusal is not None:
            raise self.refusal
        return {}


RAISING_TOOLS = [
    "viewer_slide_open",
    "viewer_slide_set_scene",
    "viewer_channels_set",
    "viewer_layers_set",
    "viewer_layers_set_active",
    "viewer_results_open",
    "viewer_results_close",
    "viewer_results_reload",
]


@pytest.mark.parametrize("tool", RAISING_TOOLS)
@pytest.mark.parametrize("look_first", [True, False])
def test_a_guarded_navigate_passes_after_the_agents_own_command(tool, look_first):
    session = ViewerSession(Viewer(), no_reconnect)
    if look_first:
        call(session, "viewer_view_get")
    call(session, tool)
    call(session, "viewer_view_navigate", {"only_if_unmoved": True, "z": 0})


@pytest.mark.parametrize("tool", RAISING_TOOLS)
def test_a_move_by_the_user_after_the_command_is_stale(tool):
    viewer = Viewer()
    session = ViewerSession(viewer, no_reconnect)
    call(session, tool)
    viewer.revision += 1
    with pytest.raises(ToolCallError, match="^StaleContext"):
        call(session, "viewer_view_navigate", {"only_if_unmoved": True, "z": 0})


@pytest.mark.parametrize("tool", RAISING_TOOLS)
def test_a_move_by_the_user_before_the_command_is_stale_unless_the_view_is_new(tool):
    viewer = Viewer()
    session = ViewerSession(viewer, no_reconnect)
    call(session, "viewer_view_get")
    viewer.revision += 1
    call(session, tool)
    if tool in ("viewer_slide_open", "viewer_slide_set_scene"):
        call(session, "viewer_view_navigate", {"only_if_unmoved": True, "z": 0})
    else:
        with pytest.raises(ToolCallError, match="^StaleContext"):
            call(session, "viewer_view_navigate", {"only_if_unmoved": True, "z": 0})


def test_a_failed_command_of_the_agent_is_not_a_move_by_the_user():
    viewer = Viewer()
    viewer.refusal = ViewerError(1004, "Failed", "cannot be read")
    session = ViewerSession(viewer, no_reconnect)
    call(session, "viewer_view_get")
    with pytest.raises(ToolCallError, match="^Failed"):
        call(session, "viewer_results_open")
    call(session, "viewer_view_navigate", {"only_if_unmoved": True, "z": 0})


def test_a_refused_open_does_not_hide_a_move_by_the_user():
    viewer = Viewer()
    viewer.refusal = ViewerError(1001, "Busy", "opening a slide")
    viewer.raise_by = 0
    session = ViewerSession(viewer, no_reconnect)
    call(session, "viewer_view_get")
    viewer.revision += 1
    with pytest.raises(ToolCallError, match="^Busy"):
        call(session, "viewer_slide_open")
    with pytest.raises(ToolCallError, match="^StaleContext"):
        call(session, "viewer_view_navigate", {"only_if_unmoved": True, "z": 0})


def test_only_if_unmoved_is_passed_on_to_commands_that_do_not_have_it(fake):
    """The viewer then refuses it by name, rather than it being ignored in silence."""
    fake.replies.append(result({}))
    call(session_over(fake), "viewer_view_fit", {"only_if_unmoved": True})
    assert sent_params(fake) == {"only_if_unmoved": True}


def test_viewer_error_names_itself_and_updates_the_revision(fake):
    fake.replies.append(error(1007, "The state has changed", {"name": "StaleContext", "revision": 9}))
    session = session_over(fake)
    with pytest.raises(ToolCallError) as caught:
        call(session, "viewer_view_navigate")
    first, data = str(caught.value).split("\n", 1)
    assert first == "StaleContext: The state has changed"
    assert json.loads(data) == {"name": "StaleContext", "revision": 9}
    assert session.last_revision == 9


def test_error_text_leaves_out_the_picture(fake):
    fake.replies.append(error(1005, "not finished", {"name": "Timeout", "png": "iVBORw0=", "revision": 3}))
    with pytest.raises(ToolCallError) as caught:
        call(session_over(fake), "viewer_view_snapshot")
    assert "Timeout: not finished" in str(caught.value)
    assert "iVBORw0=" not in str(caught.value)


@pytest.mark.parametrize("revision", [True, "8", None, 8.5])
def test_only_an_integer_revision_is_remembered(fake, revision):
    fake.replies.append(result({"revision": revision}))
    session = session_over(fake)
    session.last_revision = 5
    call(session, "viewer_view_get")
    assert session.last_revision == 5


@pytest.mark.parametrize(
    ("tool", "arguments", "timeout"),
    [
        ("viewer_slide_open", {}, 120),
        ("viewer_results_open", {}, 120),
        ("viewer_view_get", {}, 30),
        ("viewer_view_snapshot", {}, 30),
        ("viewer_view_snapshot", {"waitMs": 60000}, 90),
        ("viewer_view_snapshot", {"waitMs": 10**9}, 150),
    ],
)
def test_slow_commands_get_a_longer_timeout(tool, arguments, timeout):
    seen = []

    class Client:
        def call(self, method, *, timeout, **params):
            if method == command_name(tool):  # and not the state reads around it
                seen.append(timeout)
            return {}

    asyncio.run(ViewerSession(Client(), no_reconnect).call_tool(tool, arguments))
    assert seen == [timeout]


def test_a_lost_connection_reconnects_and_retries_once(fake):
    lost = LostTransport(ConnectionError("gone"))
    fake.replies.append(result({"revision": 2}))
    session = session_over(lost, lambda: ViewerClient(fake))
    (text,) = call(session, "viewer_view_navigate", {"z": 1})
    assert json.loads(text.text) == {"revision": 2}
    assert lost.closed
    assert (len(lost.written), len(fake.written)) == (1, 1)
    assert sent_params(lost) == sent_params(fake) == {"z": 1}


def test_a_missing_reply_is_reported_and_not_retried():
    """The viewer may still be running the command, so a second one would run twice."""
    silent = LostTransport(TimeoutError("no reply within 30 s"))
    with pytest.raises(ToolCallError, match="^TimeoutError: no reply within 30 s") as caught:
        call(session_over(silent), "viewer_view_navigate", {"z": 1})
    assert "not repeated" in str(caught.value)
    assert len(silent.written) == 1
    assert not silent.closed


def test_an_error_of_the_retried_call_says_it_may_have_run_before(fake):
    fake.replies.append(error(1007, "changed", {"name": "StaleContext", "revision": 9}))
    session = session_over(LostTransport(ConnectionError("gone")), lambda: ViewerClient(fake))
    with pytest.raises(ToolCallError, match="^StaleContext: changed") as caught:
        call(session, "viewer_view_navigate", {"expectedRevision": 8})
    assert "retried after a lost connection" in str(caught.value)
    assert "may already have run once" in str(caught.value)


def test_a_first_time_error_does_not_mention_a_retry(fake):
    fake.replies.append(error(1001, "A dialog is open", {"name": "Busy"}))
    with pytest.raises(ToolCallError) as caught:
        call(session_over(fake), "viewer_view_get")
    assert "retried" not in str(caught.value)


def test_a_second_transport_failure_is_reported_not_retried():
    connections = []

    def reconnect() -> ViewerClient:
        connections.append(LostTransport(ConnectionError("gone again")))
        return ViewerClient(connections[-1])

    with pytest.raises(ToolCallError, match="ConnectionError: gone again"):
        call(session_over(LostTransport(ConnectionError("gone")), reconnect), "viewer_view_get")
    assert len(connections) == 1
    assert len(connections[0].written) == 1


def test_a_failed_reconnect_is_reported_and_the_next_call_tries_again(fake):
    outcomes = [ViewerError(0, "NoViewer", "none running"), ViewerClient(fake)]

    def reconnect() -> ViewerClient:
        outcome = outcomes.pop(0)
        if isinstance(outcome, Exception):
            raise outcome
        return outcome

    session = session_over(LostTransport(ConnectionError("gone")), reconnect)
    with pytest.raises(ToolCallError, match="NoViewer: none running"):
        call(session, "viewer_view_get")
    fake.replies.append(result({"ok": True}))
    (text,) = call(session, "viewer_view_get")
    assert json.loads(text.text) == {"ok": True}


def test_concurrent_calls_do_not_share_the_client():
    class Client:
        active = 0
        most = 0

        def call(self, method, *, timeout, **params):
            self.active += 1
            self.most = max(self.most, self.active)
            time.sleep(0.02)
            self.active -= 1
            return {}

    client = Client()
    session = ViewerSession(client, no_reconnect)

    async def both() -> None:
        await asyncio.gather(*(session.call_tool("viewer_view_get", {}) for _ in range(3)))

    asyncio.run(both())
    assert client.most == 1


def test_serve_marks_a_viewer_error_as_an_error_result(fake, monkeypatch):
    """Through the SDK's own client, joined to the server in memory."""
    fake.replies.append(error(1001, "A dialog is open", {"name": "Busy", "detail": "Preferences"}))
    fake.replies.append(result({"revision": 1}, request_id=2))  # viewer.state, for only_if_unmoved
    fake.replies.append(result({"png": "iVBORw0=", "revision": 1}, request_id=3))
    session = session_over(fake)

    async def talk():
        async with create_client_server_memory_streams() as (client_streams, server_streams):

            @asynccontextmanager
            async def in_memory():
                yield server_streams

            monkeypatch.setattr(mcp_server, "stdio_server", in_memory)
            async with anyio.create_task_group() as tasks:
                tasks.start_soon(mcp_server.serve, session, build_tools(CATALOG))
                async with ClientSession(*client_streams) as client:
                    await client.initialize()
                    listed = await client.list_tools()
                    busy = await client.call_tool("viewer_view_get", {})
                    picture = await client.call_tool("viewer_view_snapshot", {"only_if_unmoved": True})
                tasks.cancel_scope.cancel()
            return listed, busy, picture

    listed, busy, picture = asyncio.run(talk())
    assert [tool.name for tool in listed.tools] == ["viewer_view_get", "viewer_view_snapshot"]
    assert busy.isError
    assert len(busy.content) == 1 and busy.content[0].text.startswith("Busy: A dialog is open")
    assert not picture.isError
    assert [content.type for content in picture.content] == ["image", "text"]


@pytest.mark.parametrize("arguments", [[], ["--instance", "101"], ["--launch", "--executable", "viewer.exe"]])
@pytest.mark.parametrize("other_running", [True, False])
def test_reconnect_never_leaves_the_first_viewer(tmp_path, monkeypatch, fake, arguments, other_running):
    """The first viewer closes; the call must not reach another one or start one."""
    opened = []

    def open_transport(server_name):
        opened.append(server_name)
        return fake

    def refuse_launch(*_):
        raise AssertionError("must not launch a viewer")

    def lose_the_connection(timeout):
        raise ConnectionError("the viewer closed the connection")

    async def serve(session, tools):
        (tmp_path / "101.json").unlink()
        fake.read_line = lose_the_connection
        if other_running:
            write_instance(tmp_path, 202)
        with pytest.raises(ToolCallError, match="^NoViewer: no viewer with pid 101"):
            await session.call_tool("viewer_view_fit", {})

    monkeypatch.setattr(client, "instance_directory", lambda: tmp_path)
    monkeypatch.setattr(client, "process_is_alive", lambda pid: True)
    monkeypatch.setattr(client, "open_transport", open_transport)
    monkeypatch.setattr(client, "_launch", refuse_launch)
    monkeypatch.setattr(mcp_server, "serve", serve)
    write_instance(tmp_path, 101)
    fake.replies.append(result({"commands": CATALOG}))

    assert mcp_server.main(arguments) == 0
    assert opened == ["viewer-101"]


def test_executable_without_launch_is_refused(capsys):
    with pytest.raises(SystemExit):
        mcp_server.main(["--executable", "viewer.exe"])
    assert "--launch" in capsys.readouterr().err


def test_main_passes_its_arguments_to_connect_and_reports_failure_on_stderr(monkeypatch, capsys):
    seen = []

    def refuse(**arguments):
        seen.append(arguments)
        raise ViewerError(0, "NoViewer", "none running")

    monkeypatch.setattr(mcp_server, "connect", refuse)
    assert mcp_server.main(["--instance", "42", "--launch", "--executable", "viewer.exe"]) == 1
    assert seen == [{"instance": 42, "launch": True, "executable": "viewer.exe"}]
    assert capsys.readouterr().out == ""
