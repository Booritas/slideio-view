from __future__ import annotations

import base64
import json
import os
import sys
import time
from pathlib import Path

import pytest

from slideio_viewer import ViewerClient, ViewerError, connect, list_instances


def write_instance(directory: Path, pid: int, protocol: int = 1) -> None:
    (directory / f"{pid}.json").write_text(
        json.dumps(
            {
                "pid": pid,
                "serverName": f"test-server-{pid}",
                "applicationVersion": "0.3.0",
                "protocolVersion": protocol,
                "startedAt": "2026-12-28T20:59:44Z",
            }
        ),
        encoding="utf-8",
    )


def reply(request_id: int, result: object) -> bytes:
    return json.dumps({"jsonrpc": "2.0", "id": request_id, "result": result}).encode() + b"\n"


def test_call_sends_jsonrpc_and_returns_result(fake):
    fake.replies.append(b'{"jsonrpc":"2.0","id":1,"result":{"a":1}}\n')
    assert ViewerClient(fake).call("view.get") == {"a": 1}
    sent = json.loads(fake.written[0])
    assert sent == {"jsonrpc": "2.0", "id": 1, "method": "view.get", "params": {}}
    assert fake.written[0].endswith(b"\n") and fake.written[0].count(b"\n") == 1


def test_error_becomes_viewer_error_with_name(fake):
    fake.replies.append(
        b'{"jsonrpc":"2.0","id":1,"error":{"code":1001,"message":"dialog","data":{"name":"Busy","reason":"modal"}}}\n'
    )
    with pytest.raises(ViewerError) as e:
        ViewerClient(fake).call("view.get")
    assert e.value.name == "Busy" and e.value.code == 1001 and e.value.data["reason"] == "modal"
    assert str(e.value) == "Busy: dialog"


def test_error_without_a_name_takes_it_from_the_code(fake):
    fake.replies.append(b'{"jsonrpc":"2.0","id":1,"error":{"code":-32601,"message":"no such method"}}\n')
    with pytest.raises(ViewerError) as e:
        ViewerClient(fake).call("nope")
    assert e.value.name == "MethodNotFound" and e.value.data == {}


def test_out_of_order_replies_are_matched_by_id(fake):
    fake.replies.extend([reply(2, "second"), reply(1, "first")])
    client = ViewerClient(fake)
    assert client.call("view.get") == "first"
    assert client.call("view.get") == "second"
    assert not fake.replies


def test_late_reply_to_a_timed_out_call_is_not_mistaken_for_the_next(fake):
    client = ViewerClient(fake)
    with pytest.raises(TimeoutError):
        client.call("slide.open")
    fake.replies.extend([reply(1, "late"), reply(2, "mine")])
    assert client.call("view.get") == "mine"


def test_message_without_an_id_is_the_reply_only_when_it_is_an_error(fake):
    client = ViewerClient(fake)
    fake.replies.extend([b'{"jsonrpc":"2.0","method":"slide.opened"}\n', reply(1, "mine")])
    assert client.call("view.get") == "mine"
    fake.replies.append(b'{"jsonrpc":"2.0","id":null,"error":{"code":-32700,"message":"bad line"}}\n')
    with pytest.raises(ViewerError) as e:
        client.call("view.get")
    assert e.value.name == "ParseError"


@pytest.mark.parametrize("line", [b"garbage\n", b"[1]\n", b"\xff\n", b'{"id":1,"error":"text"}\n'])
def test_malformed_reply_is_one_viewer_error(fake, line):
    fake.replies.append(line)
    with pytest.raises(ViewerError) as e:
        ViewerClient(fake).call("view.get")
    assert e.value.name == "MalformedReply" and e.value.code == 0


def test_error_data_that_is_not_an_object_is_ignored(fake):
    fake.replies.append(b'{"id":1,"error":{"code":1001,"message":"dialog","data":["x"]}}\n')
    with pytest.raises(ViewerError) as e:
        ViewerClient(fake).call("view.get")
    assert e.value.name == "Busy" and e.value.data == {}


def test_snapshot_decodes_png(fake):
    encoded = base64.b64encode(b"\x89PNG").decode()
    fake.replies.append(reply(1, {"png": encoded, "width": 8}))
    fake.replies.append(reply(2, {"png": None, "savedTo": "a.png"}))
    client = ViewerClient(fake)
    png, meta = client.snapshot(maxEdge=8)
    assert png is not None and png.startswith(b"\x89PNG")
    assert meta == {"width": 8}
    assert client.snapshot(savePath="a.png") == (None, {"savedTo": "a.png"})


def test_catalog_is_fetched_once(fake):
    fake.replies.append(reply(1, {"protocolVersion": 1, "commands": [{"name": "view.get"}]}))
    client = ViewerClient(fake)
    assert client.catalog == [{"name": "view.get"}]
    assert client.catalog == [{"name": "view.get"}]
    assert len(fake.written) == 1


def test_context_manager_closes_the_transport(fake):
    with ViewerClient(fake):
        assert not fake.closed
    assert fake.closed


def test_list_instances_skips_dead_and_malformed(tmp_path, monkeypatch):
    for pid in (30, 4, 200):
        write_instance(tmp_path, pid)
    (tmp_path / "broken.json").write_text("{", encoding="utf-8")
    (tmp_path / "array.json").write_text("[]", encoding="utf-8")
    (tmp_path / "partial.json").write_text('{"pid": 5}', encoding="utf-8")
    (tmp_path / "overflow.json").write_text('{"pid": 1e999, "serverName": "s", "protocolVersion": 1}', encoding="utf-8")
    (tmp_path / "binary.json").write_bytes(b"\xff\xfe\x00")
    monkeypatch.setattr("slideio_viewer.client.process_is_alive", lambda pid: pid != 30)

    instances = list_instances(tmp_path)
    assert [i.pid for i in instances] == [4, 200]
    assert instances[0].server_name == "test-server-4"
    assert instances[0].path == tmp_path / "4.json"
    assert list_instances(tmp_path / "missing") == []


def test_connect_refuses_ambiguity_and_absence(tmp_path, monkeypatch):
    monkeypatch.setattr("slideio_viewer.client.process_is_alive", lambda pid: True)
    with pytest.raises(ViewerError) as absent:
        connect(directory=tmp_path)
    assert absent.value.name == "NoViewer" and absent.value.code == 0

    write_instance(tmp_path, 111)
    write_instance(tmp_path, 222)
    with pytest.raises(ViewerError) as ambiguous:
        connect(directory=tmp_path)
    assert ambiguous.value.name == "AmbiguousViewer"
    assert "111" in str(ambiguous.value) and "222" in str(ambiguous.value)

    with pytest.raises(ViewerError) as unknown:
        connect(333, directory=tmp_path)
    assert unknown.value.name == "NoViewer"


def test_connect_refuses_other_protocol(tmp_path, monkeypatch):
    monkeypatch.setattr("slideio_viewer.client.process_is_alive", lambda pid: True)
    write_instance(tmp_path, 111, protocol=2)
    with pytest.raises(ViewerError) as e:
        connect(directory=tmp_path)
    assert e.value.name == "ProtocolVersion"


def test_connect_opens_the_chosen_instance(tmp_path, monkeypatch, fake):
    opened = []
    monkeypatch.setattr("slideio_viewer.client.process_is_alive", lambda pid: True)
    monkeypatch.setattr("slideio_viewer.client.open_transport", lambda name: opened.append(name) or fake)
    write_instance(tmp_path, 111)
    write_instance(tmp_path, 222)
    connect(222, directory=tmp_path)
    assert opened == ["test-server-222"]


class FakeProcess:
    """Stands in for ``subprocess.Popen``; ``script`` runs at each poll and returns the exit code."""

    pid = 222
    commands: list[str] = []
    script = staticmethod(lambda polls: None)

    def __init__(self, command, **kwargs):
        self.commands.append(command[0])
        self.polls = 0

    def poll(self):
        self.polls += 1
        return self.script(self.polls)


@pytest.fixture
def launcher(tmp_path, monkeypatch, fake):
    """Patches launching; yields the fake process class, whose ``opened`` lists the servers connected to."""

    class Process(FakeProcess):
        commands: list[str] = []
        opened: list[str] = []

    monkeypatch.setattr("slideio_viewer.client._launched", [])
    monkeypatch.setattr("slideio_viewer.client._LAUNCH_POLL_SECONDS", 0.001)
    monkeypatch.setattr("slideio_viewer.client.process_is_alive", lambda pid: True)
    monkeypatch.setattr("slideio_viewer.client.open_transport", lambda name: Process.opened.append(name) or fake)
    monkeypatch.setattr("slideio_viewer.client.subprocess.Popen", Process)
    return Process


def launch(tmp_path, **kwargs):
    return connect(launch=True, executable=str(tmp_path / "viewer"), directory=tmp_path, **kwargs)


def test_launch_starts_a_viewer_when_none_is_live(tmp_path, launcher):
    launcher.script = staticmethod(lambda polls: write_instance(tmp_path, 222) if polls == 3 else None)
    launch(tmp_path)
    assert launcher.commands == [str(tmp_path / "viewer")]
    assert launcher.opened == ["test-server-222"]


def test_launch_connects_to_live_viewers_without_starting_one(tmp_path, launcher):
    write_instance(tmp_path, 111)
    launch(tmp_path)
    write_instance(tmp_path, 333)
    with pytest.raises(ViewerError) as ambiguous:
        launch(tmp_path)
    assert ambiguous.value.name == "AmbiguousViewer"
    launch(tmp_path, instance=333)
    with pytest.raises(ViewerError) as unknown:
        launch(tmp_path, instance=444)
    assert unknown.value.name == "NoViewer"
    assert launcher.opened == ["test-server-111", "test-server-333"]
    assert launcher.commands == []


def test_launch_returns_its_own_viewer_when_another_publishes_first(tmp_path, launcher):
    def script(polls):
        if polls == 2:
            write_instance(tmp_path, 111)
        if polls == 6:
            write_instance(tmp_path, 222)

    launcher.script = staticmethod(script)
    launch(tmp_path)
    assert launcher.opened == ["test-server-222"]


def test_launch_accepts_the_child_of_a_launcher_that_exited(tmp_path, launcher):
    def script(polls):
        if polls == 4:
            write_instance(tmp_path, 111)
        return 0

    launcher.script = staticmethod(script)
    launch(tmp_path)
    assert launcher.opened == ["test-server-111"]


def test_launch_accepts_another_new_viewer_at_the_deadline(tmp_path, launcher):
    launcher.script = staticmethod(lambda polls: write_instance(tmp_path, 111))
    launch(tmp_path, timeout=0.05)
    assert launcher.opened == ["test-server-111"]


def test_launch_reports_a_process_that_exited(tmp_path, launcher):
    launcher.script = staticmethod(lambda polls: 3)
    started = time.monotonic()
    with pytest.raises(ViewerError) as failed:
        launch(tmp_path, timeout=30)
    assert failed.value.name == "LaunchFailed" and "code 3" in str(failed.value)
    assert time.monotonic() - started < 5

    launcher.script = staticmethod(lambda polls: 0)
    with pytest.raises(ViewerError) as silent:
        launch(tmp_path, timeout=0.05)
    assert silent.value.name == "LaunchFailed" and "code 0" in str(silent.value)


def test_default_executable_is_not_taken_from_the_current_directory(tmp_path, monkeypatch, launcher):
    name = "slideio-viewer.exe" if os.name == "nt" else "slideio-viewer"
    planted, installed = tmp_path / "planted", tmp_path / "installed"
    for folder in (planted, installed):
        folder.mkdir()
        (folder / "slideio-viewer").write_bytes(b"")
        (folder / name).write_bytes(b"")
    monkeypatch.chdir(planted)
    monkeypatch.setenv("PATH", str(installed))
    launcher.script = staticmethod(lambda polls: 1)
    with pytest.raises(ViewerError):
        connect(launch=True, directory=tmp_path)
    # Windows itself would look in the current directory first, so there the path must be complete.
    assert launcher.commands == [str(installed / name) if os.name == "nt" else "slideio-viewer"]


@pytest.mark.skipif(os.name != "nt", reason="POSIX leaves the search to the system")
def test_executable_missing_from_the_path_is_not_started(tmp_path, monkeypatch, launcher):
    (tmp_path / "slideio-viewer.exe").write_bytes(b"")
    monkeypatch.chdir(tmp_path)
    monkeypatch.setenv("PATH", ".")
    with pytest.raises(ViewerError) as e:
        connect(launch=True, directory=tmp_path)
    assert e.value.name == "LaunchFailed"
    assert launcher.commands == []


def test_launch_of_a_missing_executable_is_reported(tmp_path):
    with pytest.raises(ViewerError) as e:
        connect(launch=True, executable=str(tmp_path / "missing.exe"), directory=tmp_path)
    assert e.value.name == "LaunchFailed"


@pytest.mark.skipif(os.name == "nt", reason="Windows has no zombie processes")
def test_a_launched_viewer_that_crashed_is_not_listed(tmp_path, monkeypatch):
    monkeypatch.setattr("slideio_viewer.client.open_transport", lambda name: None)
    viewer = tmp_path / "viewer"
    viewer.write_text(
        f"#!{sys.executable}\n"
        "import json, os, time\n"
        f"path = {str(tmp_path)!r} + f'/{{os.getpid()}}'\n"
        "record = {'pid': os.getpid(), 'serverName': 's', 'protocolVersion': 1}\n"
        "open(path, 'w').write(json.dumps(record))\n"
        "os.rename(path, path + '.json')\n"
        "time.sleep(60)\n",
        encoding="utf-8",
    )
    viewer.chmod(0o755)
    connect(launch=True, executable=str(viewer), directory=tmp_path)
    (launched,) = list_instances(tmp_path)
    os.kill(launched.pid, 9)
    deadline = time.monotonic() + 5
    while list_instances(tmp_path) and time.monotonic() < deadline:
        time.sleep(0.01)
    assert list_instances(tmp_path) == []


def test_a_closed_client_raises_connection_error_whatever_its_transport_would_raise():
    class ClosedFile:
        def write_line(self, data: bytes) -> None:
            raise ValueError("I/O operation on closed file")

        def close(self) -> None:
            pass

    client = ViewerClient(ClosedFile())
    client.close()
    with pytest.raises(ConnectionError):
        client.call("view.get")
