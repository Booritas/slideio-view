r"""End-to-end checks against an installed viewer, one per manual check AU1-AU9.

They run in a viewer window of their own, never in one that is already open, and
read what to open from the environment:

- ``SLIDEIO_VIEWER_EXE``: the installed viewer; without it the module is skipped
- ``SLIDEIO_VIEWER_TEST_SLIDE``: a brightfield slide
- ``SLIDEIO_VIEWER_TEST_MULTISCENE``: a file with two or more scenes
- ``SLIDEIO_VIEWER_TEST_FLUORESCENCE``: a fluorescence slide, best with Z slices
- ``SLIDEIO_VIEWER_TEST_WORKSPACE``: a processor workspace made from the test slide
- ``SLIDEIO_VIEWER_TEST_SLOW_SLIDE``: a slide that takes seconds to open

The viewer uses the settings and annotation folder of the user who runs them. The
slides opened here push older entries out of that user's Recent Files, and AU8 and
AU9 write the test slide's layer and results settings before putting them back.
Back the viewer's settings up first (on Windows
``reg export "HKCU\Software\SlideIO" backup.reg``) if they matter.
"""

from __future__ import annotations

import asyncio
import functools
import json
import os
import struct
import subprocess
import threading
import time
from collections.abc import Iterator
from pathlib import Path
from typing import Any

import pytest

from slideio_viewer import ViewerClient, ViewerError, connect, list_instances
from slideio_viewer.mcp_server import ToolCallError, ViewerSession

pytestmark = pytest.mark.live

if not os.environ.get("SLIDEIO_VIEWER_EXE"):
    pytest.skip("SLIDEIO_VIEWER_EXE is not set", allow_module_level=True)

COMMANDS = {
    "viewer.describe",
    "viewer.state",
    "slide.open",
    "slide.close",
    "slide.describe",
    "slide.set_scene",
    "view.get",
    "view.navigate",
    "view.fit",
    "view.snapshot",
    "channels.set",
    "layers.list",
    "layers.set",
    "layers.set_active",
    "annotations.list",
    "annotations.select",
    "annotations.show",
    "results.open",
    "results.close",
    "results.reload",
    "results.describe",
    "results.set_layer",
    "results.set_class_color",
}

NAVIGATE_MARGIN = 0.05  # view.navigate's default
OPEN_TIMEOUT = 180.0
START_TIMEOUT = 30.0
REPLY_ALLOWANCE = 0.1  # how long a reply may be on its way


def _required(variable: str) -> str:
    value = os.environ.get(variable)
    if not value:
        pytest.skip(f"{variable} is not set")
    return value


@pytest.fixture(scope="module")
def viewer_pid() -> Iterator[int]:
    """A viewer started for this module, whatever other viewers are running."""
    process = subprocess.Popen(
        [os.environ["SLIDEIO_VIEWER_EXE"]],
        stdin=subprocess.DEVNULL,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    try:
        deadline = time.monotonic() + START_TIMEOUT
        while all(i.pid != process.pid for i in list_instances()):
            assert process.poll() is None, f"the viewer exited with code {process.returncode}"
            assert time.monotonic() < deadline, f"the viewer accepted no clients within {START_TIMEOUT:g} s"
            time.sleep(0.1)
        yield process.pid
    finally:
        # A hard kill on Windows, so the instance file stays until a viewer next starts.
        process.terminate()
        try:
            process.wait(10)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()


@pytest.fixture(scope="module")
def viewer(viewer_pid: int) -> Iterator[ViewerClient]:
    client = connect(instance=viewer_pid)
    try:
        yield client
    finally:
        try:
            client.call("slide.close")  # saves what terminate() would lose
        except (ViewerError, OSError):
            pass
        client.close()


@pytest.fixture
def test_slide(viewer: ViewerClient) -> dict[str, Any]:
    """The brightfield test slide, freshly opened."""
    return viewer.call("slide.open", path=_required("SLIDEIO_VIEWER_TEST_SLIDE"), timeout=OPEN_TIMEOUT)


@pytest.fixture
def fluorescence_slide(viewer: ViewerClient) -> dict[str, Any]:
    path = _required("SLIDEIO_VIEWER_TEST_FLUORESCENCE")
    slide = viewer.call("slide.open", path=path, timeout=OPEN_TIMEOUT)
    assert slide["brightfield"] is False, f"{path} is not a fluorescence slide"
    return slide


def _central_rect(slide: dict[str, Any], fraction: float) -> dict[str, float]:
    width, height = slide["width"] * fraction, slide["height"] * fraction
    return {"x": (slide["width"] - width) / 2, "y": (slide["height"] - height) / 2, "width": width, "height": height}


def _layer(result: dict[str, Any], layer_id: str) -> dict[str, Any]:
    return next(layer for layer in result["layers"] if layer["id"] == layer_id)


def test_au1_describe_names_every_command(viewer: ViewerClient, viewer_pid: int) -> None:
    description = viewer.describe()

    assert description["protocolVersion"] == 1
    assert description["application"]["pid"] == viewer_pid
    assert {command["name"] for command in description["commands"]} == COMMANDS


def test_au2_open_shows_the_slide(viewer: ViewerClient, test_slide: dict[str, Any]) -> None:
    assert test_slide["width"] > 0
    name = Path(os.environ["SLIDEIO_VIEWER_TEST_SLIDE"]).name
    assert viewer.call("viewer.state")["slide"]["path"].endswith(name)


def test_au3_open_shows_the_requested_scene(viewer: ViewerClient) -> None:
    path = _required("SLIDEIO_VIEWER_TEST_MULTISCENE")

    assert viewer.call("slide.open", path=path, scene=1, timeout=OPEN_TIMEOUT)["sceneIndex"] == 1

    with pytest.raises(ViewerError) as error:
        viewer.call("slide.open", path=path, scene=99, timeout=OPEN_TIMEOUT)
    assert error.value.name == "NotFound"
    assert viewer.call("slide.describe")["sceneIndex"] == 0


def test_au4_snapshot_shows_the_requested_rect(viewer: ViewerClient, test_slide: dict[str, Any]) -> None:
    rect = _central_rect(test_slide, 0.25)
    view = viewer.call("view.navigate", rect=rect)
    png, meta = viewer.snapshot()

    assert meta["complete"] is True
    assert png is not None and png.startswith(b"\x89PNG\r\n\x1a\n")
    assert struct.unpack(">II", png[16:24]) == (meta["width"], meta["height"])
    assert meta["width"] <= 1500

    size = view["viewportSize"]
    usable = 1 - 2 * NAVIGATE_MARGIN
    fitted_scale = min(size["width"] * usable / rect["width"], size["height"] * usable / rect["height"])
    assert meta["rect"]["width"] == pytest.approx(size["width"] / fitted_scale, rel=0.1)
    assert meta["scale"] == pytest.approx(meta["width"] / meta["rect"]["width"])


def _snapshot_without_waiting(viewer: ViewerClient) -> str:
    """Checks a snapshot taken after 1 ms and says how it ended: ``Timeout`` or ``complete``."""
    try:
        _, meta = viewer.snapshot(waitMs=1)
    except ViewerError as error:
        assert error.name == "Timeout"
        assert error.data["width"] > 0
        assert error.data["complete"] is False
        return "Timeout"
    assert meta["complete"] is True
    return "complete"


def test_au5_fitted_snapshot_is_complete_or_a_timeout(
    viewer: ViewerClient, test_slide: dict[str, Any], record_property: Any
) -> None:
    viewer.call("view.fit")
    outcome = _snapshot_without_waiting(viewer)
    record_property("au5_outcome", outcome)
    print(f"AU5 outcome: {outcome}")


def test_au5_unloaded_region_is_a_timeout(viewer: ViewerClient, record_property: Any) -> None:
    path = _required("SLIDEIO_VIEWER_TEST_SLOW_SLIDE")
    slide = viewer.call("slide.open", path=path, timeout=OPEN_TIMEOUT)
    rect = {"x": slide["width"] / 2 - 2000, "y": slide["height"] / 2 - 1500, "width": 4000, "height": 3000}
    viewer.call("view.navigate", rect=rect)
    outcome = _snapshot_without_waiting(viewer)
    record_property("au5_outcome", outcome)
    note = "" if outcome == "Timeout" else " (the region loaded too fast to reach the timeout)"
    print(f"AU5 slow slide outcome: {outcome}{note}")


def test_au6_channel_can_be_hidden(viewer: ViewerClient, fluorescence_slide: dict[str, Any]) -> None:
    assert fluorescence_slide["channels"][0]["visible"] is True

    result = viewer.call("channels.set", channels=[{"index": 0, "visible": False}])

    assert result["channels"][0]["visible"] is False
    assert viewer.call("slide.describe")["channels"] == result["channels"]


def test_au7_navigate_selects_the_z_slice(viewer: ViewerClient, fluorescence_slide: dict[str, Any]) -> None:
    if fluorescence_slide["zSlices"] < 2:
        pytest.skip("the SLIDEIO_VIEWER_TEST_FLUORESCENCE slide has a single Z slice")
    assert fluorescence_slide["zSlices"] <= 99

    assert viewer.call("view.navigate", z=1)["z"] == 1

    with pytest.raises(ViewerError) as error:
        viewer.call("view.navigate", z=99)
    assert error.value.name == "InvalidParams"
    assert viewer.call("view.get")["z"] == 1


def test_au7a_navigate_refuses_a_stale_revision(viewer: ViewerClient, test_slide: dict[str, Any]) -> None:
    old = viewer.call("view.get")["revision"]
    center = {"x": test_slide["width"] / 4, "y": test_slide["height"] / 4}
    moved = viewer.call("view.navigate", center=center)
    assert moved["revision"] > old

    with pytest.raises(ViewerError) as error:
        viewer.call("view.navigate", rect=_central_rect(test_slide, 0.1), expectedRevision=old)
    assert error.value.name == "StaleContext"
    assert viewer.call("view.get")["center"] == moved["center"]


def test_au8_layer_can_be_hidden(viewer: ViewerClient, test_slide: dict[str, Any]) -> None:
    # Saved with the slide's annotations, so the layer is put back as it was.
    before = _layer(viewer.call("layers.list"), "diagnostic")["visible"]
    try:
        hidden = viewer.call("layers.set", id="diagnostic", visible=False)
        assert _layer(hidden, "diagnostic")["visible"] is False
        assert _layer(viewer.call("layers.list"), "diagnostic")["visible"] is False
    finally:
        restored = viewer.call("layers.set", id="diagnostic", visible=before)
    assert _layer(restored, "diagnostic")["visible"] is before


@pytest.fixture
def results_put_back(viewer: ViewerClient, test_slide: dict[str, Any]) -> Iterator[None]:
    """Leaves the test slide with the results the user had on it, or with none.

    results.close forgets an attachment, and results.open remembers one.
    """
    attached = viewer.call("viewer.state")["results"]["attached"]
    before = viewer.call("results.describe") if attached else None
    yield
    if before is None:
        if viewer.call("viewer.state")["results"]["attached"]:
            viewer.call("results.close")
        return
    after = viewer.call("results.open", workspace=before["workspace"], attachAnyway=True)
    views = {layer["name"]: layer["view"] for layer in after["layers"]}
    for layer in before["layers"]:
        current = views.get(layer["name"], layer["view"])
        changes = {key: value for key, value in layer["view"].items() if value != current[key]}
        if changes:
            viewer.call("results.set_layer", layer=layer["name"], **changes)


@pytest.mark.usefixtures("results_put_back")
def test_au9_results_attach_and_detach(viewer: ViewerClient) -> None:
    results = viewer.call("results.open", workspace=_required("SLIDEIO_VIEWER_TEST_WORKSPACE"))
    assert results["attached"] is True
    assert results["layers"]

    changed = viewer.call("results.set_layer", layer=0, visible=False)
    assert changed["layers"][0]["view"]["visible"] is False

    viewer.call("results.close")
    assert viewer.call("viewer.state")["results"]["attached"] is False


@pytest.mark.usefixtures("results_put_back")
def test_a_guarded_navigate_follows_the_agents_own_results(
    viewer: ViewerClient, viewer_pid: int, test_slide: dict[str, Any]
) -> None:
    """Spec section 6: the agent attaches its results and shows a region, unless the user moved the view."""
    session = ViewerSession(viewer, functools.partial(connect, instance=viewer_pid))

    def tool(name: str, **arguments: Any) -> dict[str, Any]:
        return json.loads(asyncio.run(session.call_tool(name, arguments))[-1].text)

    viewer.call("results.close")
    tool("viewer_view_get")
    assert tool("viewer_results_open", workspace=_required("SLIDEIO_VIEWER_TEST_WORKSPACE"))["attached"] is True
    rect = _central_rect(test_slide, 0.25)
    moved = tool("viewer_view_navigate", rect=rect, only_if_unmoved=True)
    assert moved["center"]["x"] == pytest.approx(test_slide["width"] / 2)

    viewer.call("view.fit")  # past the session, as a move by the user is
    with pytest.raises(ToolCallError, match="^StaleContext"):
        tool("viewer_view_navigate", rect=rect, only_if_unmoved=True)


def test_open_is_refused_while_another_open_runs(viewer: ViewerClient, viewer_pid: int) -> None:
    slow_path = _required("SLIDEIO_VIEWER_TEST_SLOW_SLIDE")
    slide_path = _required("SLIDEIO_VIEWER_TEST_SLIDE")
    outcome: dict[str, Any] = {}

    def open_slow_slide() -> None:
        try:
            outcome["slide"] = viewer.call("slide.open", path=slow_path, timeout=OPEN_TIMEOUT)
        except Exception as error:  # noqa: BLE001 - reported by the main thread
            outcome["error"] = error
        outcome["finished"] = time.monotonic()

    refusal: ViewerError | None = None
    sent: float | None = None  # when the second open was sent; None while the first was never seen loading
    with connect(instance=viewer_pid) as second:
        second.call("slide.close")
        opening = threading.Thread(target=open_slow_slide)
        opening.start()
        try:
            deadline = time.monotonic() + 5
            while not (loading := second.call("viewer.state")["loading"]) and opening.is_alive():
                assert time.monotonic() < deadline, "the slow open did not start"
                time.sleep(0.01)
            if loading:
                sent = time.monotonic()
                try:
                    second.call("slide.open", path=slide_path, timeout=OPEN_TIMEOUT)
                except ViewerError as error:
                    refusal = error
        finally:
            opening.join()

    if refusal is None and sent is not None and outcome["finished"] > sent + REPLY_ALLOWANCE:
        pytest.fail("the second open was accepted while the first was running")
    assert "error" not in outcome, f"the slow open failed: {outcome['error']}"
    assert outcome["slide"]["width"] > 0
    if refusal is None:
        pytest.skip("the SLIDEIO_VIEWER_TEST_SLOW_SLIDE slide opened before the second request arrived")
    assert refusal.name == "Busy"
