# slideio-viewer (Python)

A Python client for a running SlideIO Viewer. It talks to the viewer over a
local pipe or socket that only your user account can open.

## Install

From a checkout of this repository, with Python 3.10 or later:

```bash
python -m pip install -e python
```

## Use

```python
from slideio_viewer import ViewerError, connect

with connect() as viewer:                      # the only running viewer
    print(viewer.call("view.get"))
    png, meta = viewer.snapshot(maxEdge=1500)  # PNG bytes and the slide rectangle they show
    try:
        viewer.call("slide.set_scene", index=1)
    except ViewerError as error:
        print(error.name, error.message)       # e.g. NotFound
```

- With several viewers running, pass `connect(instance=<pid>)`;
  `list_instances()` lists them.
- `connect(launch=True, executable="path/to/slideio-viewer")` starts a viewer
  when none is running, and otherwise connects to the running one. A viewer it
  starts stays open when the client closes.
- `viewer.catalog` lists every command with its parameters.
- A lost connection raises `ConnectionError`, a missing reply `TimeoutError`.
  In both cases the command may still have run.
- A client serves one caller at a time. Do not share it between threads
  without a lock.

If no viewer is found, check *Allow local automation clients* in the viewer's
Preferences.

## Patient data

A snapshot is a picture of the slide, and slide paths and annotations can
identify a patient. Handle them as PHI under the HIPAA Security Rule and as
personal data under the GDPR, wherever your script stores or sends them.

## MCP server

`slideio-viewer-mcp`, the command that offers these functions to an AI agent,
is added by the MCP server module and does not work yet.

## Tests

```bash
python -m pip install -e "python[test]"
python -m pytest python/tests -q
```
