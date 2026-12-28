from __future__ import annotations

import base64
import json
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


def test_launch_waits_for_the_new_instance(tmp_path, monkeypatch, fake):
    opened = []

    class FakeProcess:
        pid = 222

        def __init__(self, *args, **kwargs):
            write_instance(tmp_path, 222)

        def poll(self):
            return None

    monkeypatch.setattr("slideio_viewer.client.process_is_alive", lambda pid: True)
    monkeypatch.setattr("slideio_viewer.client.open_transport", lambda name: opened.append(name) or fake)
    monkeypatch.setattr("slideio_viewer.client.subprocess.Popen", FakeProcess)
    write_instance(tmp_path, 111)
    connect(launch=True, directory=tmp_path)
    assert opened == ["test-server-222"]


def test_launch_of_a_missing_executable_is_reported(tmp_path):
    with pytest.raises(ViewerError) as e:
        connect(launch=True, executable=str(tmp_path / "missing.exe"), directory=tmp_path)
    assert e.value.name == "LaunchFailed"
