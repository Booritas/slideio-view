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

- `class` is a Python keyword, so pass that parameter in a dictionary:
  `viewer.call("results.set_class_color", **{"class": "Tumor", "color": "#2e7d32"})`.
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

`slideio-viewer-mcp` offers the viewer's commands to an AI agent as MCP tools
over stdio. Snapshots may contain PHI: they are sent to the MCP client and from
there to its model endpoint, so use it only with an endpoint approved for such
data.

Start the viewer, then add this to the `mcpServers` of Claude Desktop
(`claude_desktop_config.json`) or Claude Code (`.mcp.json`):

```json
{
  "mcpServers": {
    "slideio-viewer": {
      "command": "slideio-viewer-mcp"
    }
  }
}
```

- With `"args": ["--launch"]` it starts a viewer when none is running, from the
  PATH or from `--executable <path>`.
- With several viewers running, name one by its process id, for example
  `slideio-viewer-mcp --instance 12345`. The id changes at every start of the
  viewer, so do not keep it in a configuration file.
- If the client does not find the command, give its full path, for example
  `<venv>/Scripts/slideio-viewer-mcp.exe`.
- There is one tool per viewer command, named like `viewer_view_get`. The list
  is read when the server starts, so restart it after updating the viewer.
- `viewer_view_navigate` and `viewer_view_snapshot` take `only_if_unmoved`, which
  leaves the view alone when the viewer's state has changed since the agent's
  last result. Changes made by the agent's own commands do not count.
- A command is retried once, on a new connection to the same viewer, when the
  connection is lost, so it may run twice. A missing reply is reported and not
  retried. When that viewer has closed, the tools answer `NoViewer`; restart the
  server to use another one.

## Tests

```bash
python -m pip install -e "python[test]"
python -m pytest python/tests -q
```
