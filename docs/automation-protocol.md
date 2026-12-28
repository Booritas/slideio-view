# Viewer automation protocol

SlideIO Viewer accepts commands from programs that the same user runs on the
same computer. This document describes protocol **version 1**: how to find a
running viewer, how to talk to it, and what every command takes and returns.

Python programs do not need it: the client and the MCP server in
[`python/`](../python/README.md) speak this protocol. The design and its reasons
are in
[`2026-12-28-viewer-automation-design.md`](superpowers/specs/2026-12-28-viewer-automation-design.md).

A snapshot, a slide path and an annotation can identify a patient. Read
[Security and patient data](#security-and-patient-data) before sending any of
them further.

## Finding a viewer

Each viewer that accepts clients writes an instance file named `<pid>.json`,
where `<pid>` is its process id:

| Platform | Folder |
|---|---|
| Windows | `%LOCALAPPDATA%\SlideIO\SlideIO Viewer\automation` |
| macOS | `~/Library/Application Support/SlideIO/SlideIO Viewer/automation` |
| Linux | `$XDG_DATA_HOME/SlideIO/SlideIO Viewer/automation`, by default under `~/.local/share` |

```json
{
    "applicationVersion": "0.3.0",
    "pid": 37724,
    "protocolVersion": 1,
    "serverName": "\\\\.\\pipe\\slideio-viewer-37724",
    "startedAt": "2026-12-28T21:45:03Z"
}
```

| Key | Meaning |
|---|---|
| `pid` | the viewer's process id |
| `serverName` | the full name to connect to, used as it is |
| `applicationVersion` | the viewer's version |
| `protocolVersion` | the protocol it speaks; refuse one you do not know |
| `startedAt` | when it began listening, in UTC |

The server is named `slideio-viewer-<pid>`. On Windows `serverName` is the named
pipe `\\.\pipe\slideio-viewer-<pid>`. On Linux and macOS it is the path of a Unix
domain socket in the temporary folder.

- **Check that the process is alive.** A viewer removes its file when it exits
  or stops listening, but a killed one leaves it behind. The next viewer to start
  listening deletes files that are malformed or name a dead process.
- **Choose when several are listed.** Each may show another patient's slide.
- **No file** means that no viewer is running, or that *Allow local automation
  clients* is off in its Preferences. A viewer does not listen at all when the
  user has no local data folder.

Any number of clients may connect. The viewer's status bar shows how many are
connected. *Disconnect clients*, in Preferences and on that indicator's context
menu, closes every connection; a client may then connect again.

## Messages

The protocol is [JSON-RPC 2.0](https://www.jsonrpc.org/specification), one
message per line, in UTF-8, each line ended by `\n`. The viewer never puts a line
break inside a message, ignores empty lines, and accepts `\r\n`.

- **`id`** is a string, a number or null. A request without `id` is a
  notification: it is run and gets no answer, not even when it fails. Only a line
  that is not a valid request is answered, with `id` null.
- **`params`** is an object. Arrays are not accepted, nor are batches.
- **A parameter that the command's schema does not name is refused** with
  `InvalidParams`, inside nested objects too, and nothing is done. `data.detail`
  is its path, such as `rect.w` or `channels[0].colour`.
- **Answers may come out of order.** Several requests may be sent without
  waiting, so match answers by `id`.
- **A line over 16 MiB** closes the connection without an answer.
- The viewer sends no notifications in version 1. Ignore a message without `id`,
  so that a later version can add them.

In the examples `>` is what the client sent and `<` what the viewer answered.

## Errors

Every error carries its name in `data.name`:

```
> {"jsonrpc":"2.0","id":7,"method":"view.get","params":{}}
< {"error":{"code":1000,"data":{"name":"NoSlide"},"message":"No slide is open"},"id":7,"jsonrpc":"2.0"}
```

| Code | `data.name` | Meaning | Other `data` |
|---|---|---|---|
| -32700 | `ParseError` | the line is not JSON; `id` is null | |
| -32600 | `InvalidRequest` | not a JSON-RPC 2.0 request | |
| -32601 | `MethodNotFound` | no such command | `detail`: the method |
| -32602 | `InvalidParams` | a parameter is missing, wrong or unknown | `detail`: the parameter, for an unknown one its path; absent when `params` is not an object |
| 1000 | `NoSlide` | the command needs an open slide, or a scene rather than an associated image | |
| 1001 | `Busy` | a dialog is open, or the file of an annotation import is being read; or, for `slide.open` and `slide.set_scene`, a slide is being opened | `reason` |
| 1002 | `Refused` | the viewer does not allow it now | `detail`; `attachAnyway` from `results.open` |
| 1003 | `NotFound` | no such scene, channel, layer, annotation, class or workspace | `detail`: what is missing |
| 1004 | `Failed` | the command ran and failed; `message` says why | |
| 1005 | `Timeout` | `view.snapshot` ran out of time | the snapshot so far |
| 1006 | `Superseded` | another open or a close replaced this open | |
| 1007 | `StaleContext` | the state is no longer at `expectedRevision` | `revision`: the current one |

```
> {"jsonrpc":"2.0","id":17,"method":"view.navigate","params":{}}
< {"error":{"code":-32602,"data":{"detail":"rect","name":"InvalidParams"},"message":"Give at least one of rect, center, scale, z and t."},"id":17,"jsonrpc":"2.0"}
```

```
> {"jsonrpc":"2.0","id":18,"method":"view.navigate","params":{"z":0,"centre":{"x":1,"y":1}}}
< {"error":{"code":-32602,"data":{"detail":"centre","name":"InvalidParams"},"message":"Unknown parameter centre"},"id":18,"jsonrpc":"2.0"}
```

Decide by `code` or `data.name`. `message` is for people and may change.

**While a slide is being opened**, no slide is open yet, so most commands answer
`NoSlide`. Only `slide.open` and `slide.set_scene` answer `Busy`, and
`slide.close` cancels the open. `viewer.state` tells the two apart: `loading` is
true while an open is under way.

## Dialogs

While a modal dialog is open, every command except `viewer.describe` and
`viewer.state` is `Busy`, and `viewer.state` reports `modalDialog: true`. Only a
person can answer the dialog; retry afterwards.

```
> {"jsonrpc":"2.0","id":49,"method":"view.get","params":{}}
< {"error":{"code":1001,"data":{"name":"Busy","reason":"a dialog is open"},"message":"The viewer is busy"},"id":49,"jsonrpc":"2.0"}
```

The same commands are `Busy` with the reason "an import is reading" while the
viewer reads the file of an annotation import that the user started.

Opening and closing slides can bring up a dialog:

- **The slide cannot be opened.** `slide.open` answers `Failed` and the viewer
  shows an error box.
- **The annotation file cannot be read**, or annotations were saved for the same
  path under another slide id. `slide.open` succeeds and the viewer shows a
  notice.

  In both cases the answer does not wait for a person, but later commands are
  `Busy` until someone closes the box.
- **The annotations were saved for another slide.** The viewer asks what to do
  with them, and `slide.open` always waits for the answer.
- **The annotations of the slide being closed cannot be saved.** The viewer asks
  what to do, and `slide.close` or `slide.open` waits for the answer.

When an answer is slow, ask `viewer.state` on a second connection whether a
dialog is open.

## Coordinates, colours and indices

- **Coordinates** are level-0 pixels of the current scene, `x` to the right and
  `y` down, from the upper-left edge of the scene.
- **A rectangle** `{x, y, width, height}` is half-open. It covers
  `[x, x + width)` by `[y, y + height)`.
- **A pixel** at integer `(column, row)` has its centre at
  `(column + 0.5, row + 0.5)`.
- **`scale`** is screen pixels per slide pixel. In a snapshot it is image pixels
  per slide pixel.
- **A snapshot's `rect`** is the slide rectangle its image spans edge to edge.
  Image pixel `(px, py)` has its centre at `(rect.x + (px + 0.5) / scale,
  rect.y + (py + 0.5) / scale)`. Without the `+ 0.5` a point lands half an image
  pixel off.
- **Colours** are `"#rrggbb"`. The GeoJSON of `annotations.list` has the export
  format's own forms.
- **Indices** start at 0.

A view may reach past the slide. Its `rect` is reported as it is, so `x` and `y`
can be negative.

## Revision

`viewer.state`, the `view.*` commands and `annotations.show` report `revision`, a
number that counts changes to where and how the user is looking at the slide. It
grows when:

- a slide or scene is opened or closed
- the view is moved, zoomed or resized with the window
- another Z slice or time frame is chosen
- channel settings change
- the list of annotation layers changes: visibility, lock, opacity, name, order
- processing results are attached or detached

It does not grow when:

- annotations are drawn, edited, deleted or undone
- colour management is turned on or off in the normal colour view
- the calibration changes
- attached results are refreshed or drawn differently
- the selection changes, or another layer becomes active

**An unchanged revision does not mean an identical picture or an identical list of
annotations.** Ask again for whatever has to be current. One action may raise the
revision by more than one, so compare for equality only.

`view.navigate` and `view.snapshot` take `expectedRevision`. When the state has
moved on, they do nothing and answer `StaleContext`. Use it to show the user
something only if they have not moved since:

```
> {"jsonrpc":"2.0","id":16,"method":"view.navigate","params":{"rect":{"x":0,"y":0,"width":100,"height":100},"expectedRevision":13}}
< {"error":{"code":1007,"data":{"name":"StaleContext","revision":14},"message":"The viewer's state has changed since revision 13"},"id":16,"jsonrpc":"2.0"}
```

## Commands

A command that "returns `view.get`" returns the same object as `view.get` does.
All commands except `viewer.*`, `slide.open` and `slide.close` need a scene on
screen and answer `NoSlide` without one.

In the examples, `…` stands for the rest of a long string or list. The paths of
files written for the examples were shortened to `D:/work`.

### Viewer

#### `viewer.describe`

Names the application, the protocol version and every command. No parameters.

`commands` is the catalog, sorted by name. Each entry has `name`, `description`,
and JSON Schemas for the parameters (`params`) and the result (`result`). The
result schemas name only the top-level keys.

```
> {"jsonrpc":"2.0","id":5,"method":"viewer.describe","params":{}}
< {"id":5,"jsonrpc":"2.0","result":{"application":{"name":"SlideIO Viewer","pid":37724,"version":"0.3.0"},"commands":[{"description":"Reports the visible slide rectangle in level-0 pixels, its centre, the scale in screen pixels per slide pixel, and the Z slice and time frame.","name":"view.get","params":{"additionalProperties":false,"type":"object"},"result":{"properties":{"center":{"type":"object"},"rect":{"type":"object"},"revision":{"type":"integer"},"scale":{"type":"number"},"t":{"type":"integer"},"viewportSize":{"type":"object"},"z":{"type":"integer"}},"type":"object"}},"…"],"protocolVersion":1}}
```

#### `viewer.state`

Reports what the viewer shows. No parameters. It answers at any time, also
without a slide or under a dialog.

| Key | Meaning |
|---|---|
| `revision` | see [Revision](#revision) |
| `slide` | `path`, `sceneIndex`, `slideId` and `associatedImage`; null when nothing is open |
| `loading` | whether a slide is being opened |
| `view` | the `view.get` result, or null when no scene is drawn |
| `results` | `attached` and `workspace` |
| `selection` | `{annotationId}`, or null |
| `modalDialog` | whether a dialog is open |

`slide.associatedImage` is always null in version 1. The viewer shows associated
images in windows of their own, never in the view.

```
> {"jsonrpc":"2.0","id":4,"method":"viewer.state","params":{}}
< {"id":4,"jsonrpc":"2.0","result":{"loading":false,"modalDialog":false,"results":{"attached":true,"workspace":"D:\\Projects\\slideio\\processing-results\\live-smoke.ws"},"revision":5,"selection":null,"slide":{"associatedImage":null,"path":"d:/Projects/slideio/images/images/svs/JP2K-33003-1.svs","sceneIndex":0,"slideId":"adf6e9fcfb3ba67a"},"view":{"center":{"x":7687,"y":8748.5},"rect":{"height":17497,"width":35140.36273764259,"x":-9883.181368821293,"y":0},"revision":5,"scale":0.07515574098416872,"t":0,"viewportSize":{"height":1315,"width":2641},"z":0}}}
```

### Slide

#### `slide.open`

Opens a slide in place of the open one, waits until it is shown, and returns
`slide.describe`.

| Parameter | Type | Default | Meaning |
|---|---|---|---|
| `path` | string | required | the slide file, or a DICOM folder; must be absolute |
| `scene` | integer | 0 | index of the scene to show |
| `driver` | string | from the path | SlideIO driver, such as `SVS` or `CZI` |

- A `path` that is not absolute is `InvalidParams`, and the open slide stays open.
- The previous slide is closed first, also when the new one then fails to open.
- For another scene than 0 the viewer opens scene 0 and then switches. When the
  file has no such scene, the answer is `NotFound` and scene 0 stays open.
- While any slide is being opened, by a client or the user, the answer is `Busy`.
- An open replaced by the user's own open or a close is `Superseded`.
- Dialogs can delay the answer, see [Dialogs](#dialogs).
- The user's Recent Files and settings follow, as for a slide they open.

```
> {"jsonrpc":"2.0","id":9,"method":"slide.open","params":{"path":"d:/Projects/slideio/images/images/svs/JP2K-33003-1.svs"}}
< {"id":9,"jsonrpc":"2.0","result":{"associatedImages":["Thumbnail","Label","Macro"],"brightfield":true,"calibration":{"micronsPerPixelX":0.24979999999999997,"micronsPerPixelY":0.24979999999999997,"source":"metadata"},"channels":[{"color":"#ff0000","dataType":"uint8","displayRange":{"auto":true,"max":255,"min":0},"index":0,"intensity":1,"name":"","visible":true},{"color":"#00ff00","dataType":"uint8","displayRange":{"auto":true,"max":255,"min":0},"index":1,"intensity":1,"name":"","visible":true},{"color":"#0000ff","dataType":"uint8","displayRange":{"auto":true,"max":255,"min":0},"index":2,"intensity":1,"name":"","visible":true}],"colorManagement":false,"compression":"JPEG 2000","driver":"SVS","height":17497,"levels":[{"height":17497,"index":0,"scale":1,"width":15374},{"height":4374,"index":1,"scale":0.24996747755951607,"width":3843},{"height":2187,"index":2,"scale":0.1249512163392741,"width":1921}],"magnification":40,"path":"d:/Projects/slideio/images/images/svs/JP2K-33003-1.svs","sceneIndex":0,"sceneName":"Image","scenes":[{"channels":3,"height":17497,"index":0,"name":"Image","width":15374}],"slideId":"adf6e9fcfb3ba67a","stain":null,"tFrames":1,"width":15374,"zSlices":1}}
```

#### `slide.close`

Closes the slide after saving its annotations. Does nothing when none is open.
No parameters; returns `{}`.

```
> {"jsonrpc":"2.0","id":6,"method":"slide.close","params":{}}
< {"id":6,"jsonrpc":"2.0","result":{}}
```

#### `slide.describe`

Describes the open scene. No parameters.

| Key | Meaning |
|---|---|
| `path`, `driver`, `slideId` | the file, the driver that reads it, and the viewer's id for its content |
| `sceneIndex`, `sceneName` | the scene shown |
| `width`, `height` | size in level-0 pixels |
| `brightfield` | whether the image is drawn as brightfield |
| `channels` | see below |
| `zSlices`, `tFrames` | how many there are, at least 1 |
| `levels` | the zoom levels in the file: `index`, `width`, `height`, `scale` |
| `magnification`, `compression` | as the file states them; 0 and `""` when it states none |
| `calibration` | `micronsPerPixelX`, `micronsPerPixelY` and `source`: `metadata`, `manual` or `none`; both sizes are 0 with `none` |
| `scenes` | `index`, `name`, `width`, `height` and `channels`, a count |
| `associatedImages` | names only; the images are not available to clients |
| `colorManagement` | whether colours are managed |
| `stain` | `{preset, residual}` in a stain-separated view, otherwise null |

A channel has `index`, `name`, `dataType`, `color`, `visible`, `intensity` and
`displayRange` `{min, max, auto}`. `auto` is false after someone set the range.
A channel whose range was not detected still reports the numbers the viewer holds
for it, with `auto: true`. In a stain-separated view the channels are the stains.

```
> {"jsonrpc":"2.0","id":10,"method":"slide.describe","params":{}}
< {"id":10,"jsonrpc":"2.0","result":{"associatedImages":["Thumbnail","Label","Macro"],"brightfield":true,"calibration":{"micronsPerPixelX":0.24979999999999997,"micronsPerPixelY":0.24979999999999997,"source":"metadata"},"channels":[{"color":"#ff0000","dataType":"uint8","displayRange":{"auto":true,"max":255,"min":0},"index":0,"intensity":1,"name":"","visible":true},"…"],"colorManagement":false,"compression":"JPEG 2000","driver":"SVS","height":17497,"levels":[{"height":17497,"index":0,"scale":1,"width":15374},"…"],"magnification":40,"path":"d:/Projects/slideio/images/images/svs/JP2K-33003-1.svs","sceneIndex":0,"sceneName":"Image","scenes":[{"channels":3,"height":17497,"index":0,"name":"Image","width":15374}],"slideId":"adf6e9fcfb3ba67a","stain":null,"tFrames":1,"width":15374,"zSlices":1}}
```

#### `slide.set_scene`

Switches to another scene, waits until it is shown, and returns `slide.describe`.
Asking for the scene already shown answers at once, as here.

| Parameter | Type | Default | Meaning |
|---|---|---|---|
| `index` | integer | required | a scene's index, as listed in `scenes` |

An unknown index is `NotFound` and changes nothing. `Busy`, `Superseded` and
dialogs apply as for `slide.open`.

```
> {"jsonrpc":"2.0","id":11,"method":"slide.set_scene","params":{"index":0}}
< {"id":11,"jsonrpc":"2.0","result":{"associatedImages":["Thumbnail","Label","Macro"],"brightfield":true,"calibration":{"micronsPerPixelX":0.24979999999999997,"micronsPerPixelY":0.24979999999999997,"source":"metadata"},"channels":[{"color":"#ff0000","dataType":"uint8","displayRange":{"auto":true,"max":255,"min":0},"index":0,"intensity":1,"name":"","visible":true},"…"],"colorManagement":false,"compression":"JPEG 2000","driver":"SVS","height":17497,"levels":[{"height":17497,"index":0,"scale":1,"width":15374},"…"],"magnification":40,"path":"d:/Projects/slideio/images/images/svs/JP2K-33003-1.svs","sceneIndex":0,"sceneName":"Image","scenes":[{"channels":3,"height":17497,"index":0,"name":"Image","width":15374}],"slideId":"adf6e9fcfb3ba67a","stain":null,"tFrames":1,"width":15374,"zSlices":1}}
```

### View

#### `view.get`

Reports the view. No parameters. `rect` is the visible slide rectangle, `center`
its centre, and `viewportSize` the view's size in pixels.

```
> {"jsonrpc":"2.0","id":14,"method":"view.get","params":{}}
< {"id":14,"jsonrpc":"2.0","result":{"center":{"x":7687,"y":8748.5},"rect":{"height":17497,"width":35140.36273764259,"x":-9883.181368821293,"y":0},"revision":13,"scale":0.07515574098416872,"t":0,"viewportSize":{"height":1315,"width":2641},"z":0}}
```

#### `view.navigate`

Moves the view and returns `view.get`.

| Parameter | Type | Default | Meaning |
|---|---|---|---|
| `rect` | rectangle | | slide rectangle to fit; not together with `center` or `scale` |
| `center` | `{x, y}` | current centre | slide point to centre on |
| `scale` | number | current scale | above 0, clamped to the viewer's zoom limits |
| `z`, `t` | integer | current ones | Z slice and time frame |
| `margin` | number | 0.05 | share of the view left free on each side of `rect`, 0 to 0.45 |
| `expectedRevision` | integer | | see [Revision](#revision) |

- At least one of `rect`, `center`, `scale`, `z` and `t` is needed. A request
  that names none is `InvalidParams`.
- A `z` or `t` that the slide does not have is `InvalidParams`.
- `scale` alone zooms about the current centre and does not move it.
- The centre, also that of `rect`, is kept within the slide rectangle grown by
  one slide width on the left and right and one slide height above and below. A
  centre farther out is moved to that limit without an error; `center` in the
  answer says where the view is.

```
> {"jsonrpc":"2.0","id":15,"method":"view.navigate","params":{"rect":{"x":6000,"y":7000,"width":2000,"height":1500}}}
< {"id":15,"jsonrpc":"2.0","result":{"center":{"x":7000,"y":7750},"rect":{"height":1666.6666666666665,"width":3347.2750316856777,"x":5326.362484157161,"y":6916.666666666667},"revision":14,"scale":0.789,"t":0,"viewportSize":{"height":1315,"width":2641},"z":0}}
```

#### `view.fit`

Fits the whole slide in the view and returns `view.get`. No parameters.

```
> {"jsonrpc":"2.0","id":13,"method":"view.fit","params":{}}
< {"id":13,"jsonrpc":"2.0","result":{"center":{"x":7687,"y":8748.5},"rect":{"height":17497,"width":35140.36273764259,"x":-9883.181368821293,"y":0},"revision":13,"scale":0.07515574098416872,"t":0,"viewportSize":{"height":1315,"width":2641},"z":0}}
```

#### `view.snapshot`

Takes a PNG picture of the view as the user sees it, after its tiles have loaded.

| Parameter | Type | Default | Meaning |
|---|---|---|---|
| `region` | rectangle | | slide rectangle to move the view to first, with a margin of 0.05 |
| `maxEdge` | integer | 1500 | longest edge of the picture in pixels; values above 4096 count as 4096 |
| `waitMs` | integer | 5000 | how long to wait for the tiles, in milliseconds |
| `overlays` | boolean | true | whether annotations and processing results are drawn |
| `savePath` | string | | PNG file to write instead of returning the picture; must be absolute and end in `.png` |
| `expectedRevision` | integer | | see [Revision](#revision) |

| Key | Meaning |
|---|---|
| `png` | the picture in base64; null with `savePath` |
| `width`, `height` | the picture's size in pixels |
| `rect`, `scale` | what the picture spans, see [Coordinates](#coordinates-colours-and-indices) |
| `z`, `t`, `revision` | the state it was taken in |
| `complete` | whether every visible tile was drawn |
| `savedTo` | the file written, only with `savePath` |

- **The view moves to `region` and stays there.** The picture shows the whole
  view, which is usually more than `region`.
- **There is no `z` or `t` parameter.** Call `view.navigate` first.
- The picture is never enlarged. The minimap, the scale bar and the Z/T sliders
  are not in it.
- `savePath` replaces an existing file without asking. When writing fails, the
  answer is `Failed` and the existing file is kept. Another path than an absolute
  one ending in `.png` is `InvalidParams`, and no picture is taken.
- A `region` that is not a rectangle is `InvalidParams` with `data.detail`
  `"region"`.
- The centre of `region` is limited as `view.navigate` limits it.
- **`expectedRevision` is checked only at the start.** When the user moves the
  view during the wait, the picture is of the new view. Read `rect` in the result
  rather than assuming `region`.
- When the slide is closed during the wait, the answer is `Failed` with "no frame
  could be captured".

```
> {"jsonrpc":"2.0","id":21,"method":"view.snapshot","params":{"maxEdge":800}}
< {"id":21,"jsonrpc":"2.0","result":{"complete":true,"height":398,"png":"iVBORw0KGgoAAAAN…","rect":{"height":1666.6666666666665,"width":3347.2750316856777,"x":5326.362484157161,"y":6916.666666666667},"revision":16,"scale":0.23870162817114732,"t":0,"width":799,"z":0}}
```

```
> {"jsonrpc":"2.0","id":22,"method":"view.snapshot","params":{"savePath":"D:/work/shot.png"}}
< {"id":22,"jsonrpc":"2.0","result":{"complete":true,"height":747,"png":null,"rect":{"height":1666.6666666666665,"width":3347.2750316856777,"x":5326.362484157161,"y":6916.666666666667},"revision":16,"savedTo":"D:/work/shot.png","scale":0.44812570995834916,"t":0,"width":1500,"z":0}}
```

**A view that is not complete after `waitMs` is a `Timeout` error.** Its `data`
is the whole result with `complete: false`, the picture included. With `savePath`
the file has been written all the same. Areas that had not loaded may look blurred
or empty, so do not read them as tissue. Retry with a longer `waitMs`.

```
> {"jsonrpc":"2.0","id":24,"method":"view.snapshot","params":{"waitMs":0,"maxEdge":300}}
< {"error":{"code":1005,"data":{"complete":false,"height":149,"name":"Timeout","png":"iVBORw0KGgoAAAAN…","rect":{"height":1315,"width":2641,"x":1679.5,"y":2342.5},"revision":17,"scale":0.11321469140477092,"t":0,"width":299,"z":0},"message":"The view did not finish rendering within 0 ms"},"id":24,"jsonrpc":"2.0"}
```

`complete` has two limits:

- On a slide without zoom levels the viewer builds its own in the background.
  Until those are ready, `complete` can be true over a coarser picture.
- It says nothing about processing results, which are drawn a moment after they
  are attached.

### Channels

#### `channels.set`

Changes how channels are drawn, as the Channels panel does, and returns the
`channels` of `slide.describe`.

| Parameter | Type | Default | Meaning |
|---|---|---|---|
| `channels` | array | required | the changes, one object per channel |

Each object needs `index` and may have these; what it leaves out stays as it is:

| Key | Type | Meaning |
|---|---|---|
| `visible` | boolean | whether the channel is drawn |
| `color` | string | `#rrggbb` |
| `intensity` | number | brightness factor, 0 to 4 |
| `displayRange` | `{min, max}` or `"auto"` | values shown as black and at full intensity, `min` below `max`; `"auto"` returns to the detected range |

Either all changes are applied or, on an error, none. An unknown index is
`NotFound`.

A channel of `slide.describe` can be sent back as it is. Its `name` and
`dataType` are accepted and ignored. A `displayRange` with `auto: true` and the
channel's current numbers changes nothing, so an automatic range stays automatic.
Any other range given is applied and the channel then reports `auto: false`; send
`"auto"` to return to the detected range.

```
> {"jsonrpc":"2.0","id":25,"method":"channels.set","params":{"channels":[{"index":0,"visible":false}]}}
< {"id":25,"jsonrpc":"2.0","result":{"channels":[{"color":"#ff0000","dataType":"uint8","displayRange":{"auto":true,"max":255,"min":0},"index":0,"intensity":1,"name":"","visible":false},{"color":"#00ff00","dataType":"uint8","displayRange":{"auto":true,"max":255,"min":0},"index":1,"intensity":1,"name":"","visible":true},{"color":"#0000ff","dataType":"uint8","displayRange":{"auto":true,"max":255,"min":0},"index":2,"intensity":1,"name":"","visible":true}]}}
```

### Annotation layers

`layers.*` and `annotations.*` need the scene's annotations. They answer `Refused`
with `data.detail` `"annotationsNotLoaded"` when:

- the annotation file could not be loaded
- the stored annotations were saved for another slide and the user chose to
  ignore them
- the viewer could not identify the slide, so that its `slideId` is empty

This way missing annotations are never read as "no annotations". A scene that has
no annotation file yet counts as loaded and answers normally.

#### `layers.list`

Lists the scene's layers from bottom to top. No parameters. New annotations go to
the `active` layer.

```
> {"jsonrpc":"2.0","id":28,"method":"layers.list","params":{}}
< {"id":28,"jsonrpc":"2.0","result":{"layers":[{"active":true,"annotationCount":1,"id":"diagnostic","locked":false,"name":"Diagnostic","opacity":1,"visible":true},{"active":false,"annotationCount":0,"id":"teaching","locked":false,"name":"Teaching","opacity":1,"visible":true},{"active":false,"annotationCount":0,"id":"research","locked":false,"name":"Research","opacity":1,"visible":true}]}}
```

#### `layers.set`

Changes one layer and returns `layers.list`.

| Parameter | Type | Default | Meaning |
|---|---|---|---|
| `id` | string | required | the layer's id |
| `visible` | boolean | unchanged | whether its annotations are drawn |
| `locked` | boolean | unchanged | whether its annotations are protected from editing |
| `opacity` | number | unchanged | clamped to 0 to 1 |

- The change is saved with the scene's annotations.
- When the annotations are open read-only, `visible`, `locked` and `opacity`
  apply until the slide is closed and nothing is saved. The Layers panel itself
  allows only the visibility to change there.
- Hiding the selected annotation's layer clears the selection.
- A layer of `layers.list` can be sent back as it is. Its `name`, `active` and
  `annotationCount` are accepted and ignored: this command neither renames a layer
  nor makes it the active one.

```
> {"jsonrpc":"2.0","id":29,"method":"layers.set","params":{"id":"teaching","visible":false}}
< {"id":29,"jsonrpc":"2.0","result":{"layers":[{"active":true,"annotationCount":1,"id":"diagnostic","locked":false,"name":"Diagnostic","opacity":1,"visible":true},{"active":false,"annotationCount":0,"id":"teaching","locked":false,"name":"Teaching","opacity":1,"visible":false},{"active":false,"annotationCount":0,"id":"research","locked":false,"name":"Research","opacity":1,"visible":true}]}}
```

#### `layers.set_active`

Makes a layer the active one and returns `layers.list`.

| Parameter | Type | Default | Meaning |
|---|---|---|---|
| `id` | string | required | the layer's id |

```
> {"jsonrpc":"2.0","id":31,"method":"layers.set_active","params":{"id":"research"}}
< {"id":31,"jsonrpc":"2.0","result":{"layers":[{"active":false,"annotationCount":1,"id":"diagnostic","locked":false,"name":"Diagnostic","opacity":1,"visible":true},{"active":false,"annotationCount":0,"id":"teaching","locked":false,"name":"Teaching","opacity":1,"visible":false},{"active":true,"annotationCount":0,"id":"research","locked":false,"name":"Research","opacity":1,"visible":true}]}}
```

### Annotations

Clients can read, select and show annotations. They cannot create, change or
delete them.

#### `annotations.list`

Lists the scene's annotations, those on hidden layers included.

| Parameter | Type | Default | Meaning |
|---|---|---|---|
| `layer` | string | every layer | only annotations on the layer with this id |
| `selected` | boolean | false | only the selected annotation |
| `geojson` | boolean | false | add `featureCollection` with the full geometry |

An annotation has `id`, `type`, `label`, `classification`, `layerId`, `bounds`
and `selected`. `type` is `rectangle`, `ellipse`, `polygon`, `region`, `point`,
`arrow`, `text`, `ruler`, `angle` or `polyline`, which is an open freehand line.
`featureCollection` holds the listed annotations as
*File > Export Annotations as GeoJSON* writes them.

```
> {"jsonrpc":"2.0","id":32,"method":"annotations.list","params":{"geojson":true}}
< {"id":32,"jsonrpc":"2.0","result":{"annotations":[{"bounds":{"height":1500,"width":2000,"x":6000,"y":7000},"classification":"Tumor","id":"6f2c1c0e-5d0b-4c57-9a3e-0b1f6a7c2d11","label":"Region 1","layerId":"diagnostic","selected":false,"type":"polygon"}],"featureCollection":{"features":[{"geometry":{"coordinates":[[[6000,7000],[8000,7000],[8000,8500],[6000,8500],[6000,7000]]],"type":"Polygon"},"id":"6f2c1c0e-5d0b-4c57-9a3e-0b1f6a7c2d11","properties":{"classification":{"color":[230,126,34],"name":"Tumor"},"color":[230,126,34],"name":"Region 1","objectType":"annotation","slideio":{"author":"reader","color":"#E67E22FF","createdAt":"2026-12-28T20:00:00Z","fillOpacity":0.30000001192092896,"layer":"Diagnostic","lineWidth":2,"modifiedAt":"2026-12-28T20:00:00Z","notes":"","type":"polygon"}},"type":"Feature"}],"slideio":{"calibrationSource":"metadata","coordinates":"level-0 pixels of the scene; origin top-left, x right, y down","exportedAt":"2026-12-28T21:45:07Z","format":"slideio-viewer annotation export","formatVersion":1,"pixelSizeMicrons":[0.24979999999999997,0.24979999999999997],"scene":0,"slide":"d:/Projects/slideio/images/images/svs/JP2K-33003-1.svs","slideId":"adf6e9fcfb3ba67a"},"type":"FeatureCollection"}}}
```

#### `annotations.select`

Selects an annotation without moving the view. Returns `selection` as
`viewer.state` does: `{annotationId}`, or null when nothing is selected.

| Parameter | Type | Default | Meaning |
|---|---|---|---|
| `id` | string or null | required | the annotation's id, or null to select nothing |

An annotation on a hidden layer is `Refused`.

```
> {"jsonrpc":"2.0","id":33,"method":"annotations.select","params":{"id":"6f2c1c0e-5d0b-4c57-9a3e-0b1f6a7c2d11"}}
< {"id":33,"jsonrpc":"2.0","result":{"selection":{"annotationId":"6f2c1c0e-5d0b-4c57-9a3e-0b1f6a7c2d11"}}}
```

#### `annotations.show`

Moves the view to an annotation, with a margin of 0.15 on each side, and returns
`view.get`. It does not select it.

| Parameter | Type | Default | Meaning |
|---|---|---|---|
| `id` | string | required | the annotation's id |

```
> {"jsonrpc":"2.0","id":36,"method":"annotations.show","params":{"id":"6f2c1c0e-5d0b-4c57-9a3e-0b1f6a7c2d11"}}
< {"id":36,"jsonrpc":"2.0","result":{"center":{"x":7000,"y":7750},"rect":{"height":2142.857142857143,"width":4303.639326453015,"x":4848.180336773492,"y":6678.571428571428},"revision":21,"scale":0.6136666666666666,"t":0,"viewportSize":{"height":1315,"width":2641},"z":0}}
```

### Processing results

These commands work on a slideio-processor workspace drawn over the slide. The
viewer only reads it. All of them except `results.open` and `results.close`
answer `Refused` with `data.detail` `"notAttached"` when no results are attached;
`viewer.state` says so in `results.attached`.

#### `results.open`

Attaches a workspace to the open scene, shows the Results tab, remembers the
workspace for the slide, and returns `results.describe`.

| Parameter | Type | Default | Meaning |
|---|---|---|---|
| `workspace` | string | required | the folder that holds `workspace.store`; must be absolute |
| `attachAnyway` | boolean | false | attach although the workspace names a slide at another path |

- A `workspace` that is not an absolute path is `InvalidParams`.
- A folder without `workspace.store` is `NotFound`; one that cannot be read is
  `Failed`.
- A workspace made from another scene is `Refused` with `data.detail` `"scene"`.
- One made from a slide at another path is `Refused` with `data.detail`
  `"slideMoved"` and `data.attachAnyway` true. Repeat with `attachAnyway` only
  when it is known to be the same slide.

A workspace may be attached before or while a run writes to it. The viewer
follows it and draws each stage when it completes.

```
> {"jsonrpc":"2.0","id":37,"method":"results.open","params":{"workspace":"D:/Projects/slideio/processing-results/jpk.ws"}}
< {"id":37,"jsonrpc":"2.0","result":{"attached":true,"layers":[{"classes":[],"index":0,"name":"tissue","objectCount":2,"stageState":"","unclassifiedCount":2,"updating":false,"view":{"colour":"#0072b2","colourByClass":true,"fill":false,"fillOpacity":0.3,"hiddenClasses":[],"visible":true}},{"classes":[],"index":1,"name":"nuclei","objectCount":6985,"stageState":"","unclassifiedCount":6985,"updating":false,"view":{"colour":"#e67e22","colourByClass":true,"fill":false,"fillOpacity":0.3,"hiddenClasses":[],"visible":true}}],"live":{"reason":"","state":"watching"},"selection":null,"workspace":"D:/Projects/slideio/processing-results/jpk.ws"}}
```

#### `results.close`

Detaches the results and forgets them for this slide, so that they do not come
back when it is next opened. The workspace is not touched. No parameters; returns
`{}`, also when nothing was attached.

```
> {"jsonrpc":"2.0","id":43,"method":"results.close","params":{}}
< {"id":43,"jsonrpc":"2.0","result":{}}
```

#### `results.reload`

Reads the workspace again, keeps the layer settings, and returns
`results.describe`. No parameters. Results that cannot be read are detached and
the answer is `Failed`.

```
> {"jsonrpc":"2.0","id":40,"method":"results.reload","params":{}}
< {"id":40,"jsonrpc":"2.0","result":{"attached":true,"layers":[{"classes":[],"index":0,"name":"tissue","objectCount":2,"stageState":"","unclassifiedCount":2,"updating":false,"view":{"colour":"#0072b2","colourByClass":true,"fill":true,"fillOpacity":0.4,"hiddenClasses":[],"visible":true}},"…"],"live":{"reason":"","state":"watching"},"selection":null,"workspace":"D:/Projects/slideio/processing-results/jpk.ws"}}
```

#### `results.describe`

Describes the attached results. No parameters.

| Key | Meaning |
|---|---|
| `workspace` | the attached folder |
| `live` | `state`: `watching`, `unavailable` or `off`, with the `reason` when unavailable |
| `layers` | see below |
| `selection` | the selected object, or null: `id`, `layer`, `classes`, `stage` and `measurements` with `name`, `value`, `unit` and `assertedBy` |

A layer has `index`, `name`, `objectCount`, `unclassifiedCount`, `stageState`,
`updating`, `classes` with `name`, `count` and `color`, and `view`, which holds
the settings of `results.set_layer`. `view.colour` is the colour in use, also
when it is the default one.

| `stageState` | Meaning for the layer |
|---|---|
| `""` | its stages are complete and up to date, or have not started |
| `"running"` | a stage was writing to it when the results were last read |
| `"stale"` | its objects are out of date with their inputs, but still drawn and counted |
| `"failed"` | a stage that writes to it failed; that stage's objects are not included |

To see whether a run is writing now, use `updating` rather than `stageState`.

Counts are for the whole layer and for completed stages only. While `updating` is
true a run is writing to the layer. `selection` can be null for a moment after a
click, until the details have been read.

```
> {"jsonrpc":"2.0","id":38,"method":"results.describe","params":{}}
< {"id":38,"jsonrpc":"2.0","result":{"attached":true,"layers":[{"classes":[],"index":0,"name":"tissue","objectCount":2,"stageState":"","unclassifiedCount":2,"updating":false,"view":{"colour":"#0072b2","colourByClass":true,"fill":false,"fillOpacity":0.3,"hiddenClasses":[],"visible":true}},{"classes":[],"index":1,"name":"nuclei","objectCount":6985,"stageState":"","unclassifiedCount":6985,"updating":false,"view":{"colour":"#e67e22","colourByClass":true,"fill":false,"fillOpacity":0.3,"hiddenClasses":[],"visible":true}}],"live":{"reason":"","state":"watching"},"selection":null,"workspace":"D:/Projects/slideio/processing-results/jpk.ws"}}
```

#### `results.set_layer`

Changes how one layer is drawn, as the Results tab does, and returns
`results.describe`. The settings are remembered for the slide.

| Parameter | Type | Default | Meaning |
|---|---|---|---|
| `layer` | integer or string | required | the layer's index or name |
| `visible` | boolean | unchanged | whether it is drawn |
| `fill` | boolean | unchanged | whether outlines are filled |
| `fillOpacity` | number | unchanged | clamped to 0 to 1 |
| `colourByClass` | boolean | unchanged | whether objects take their class's colour |
| `hiddenClasses` | array of strings | unchanged | classes not drawn, in any case; replaces the current list; `""` stands for objects without a class |
| `colour` | string or null | unchanged | the layer's own colour as `#rrggbb`, or null for the default |

The keys of a layer's `view` in `results.describe` can be sent back as they are,
beside `layer`. That makes the reported `colour` the layer's own one. The other
keys of the layer, such as `objectCount`, are refused.

An unknown `layer` is `NotFound`. So is a name in `hiddenClasses` that the layer
does not have, with `data.detail` `"hiddenClasses"`; names that are in the current
list are always accepted.

```
> {"jsonrpc":"2.0","id":39,"method":"results.set_layer","params":{"layer":0,"fill":true,"fillOpacity":0.4}}
< {"id":39,"jsonrpc":"2.0","result":{"attached":true,"layers":[{"classes":[],"index":0,"name":"tissue","objectCount":2,"stageState":"","unclassifiedCount":2,"updating":false,"view":{"colour":"#0072b2","colourByClass":true,"fill":true,"fillOpacity":0.4,"hiddenClasses":[],"visible":true}},"…"],"live":{"reason":"","state":"watching"},"selection":null,"workspace":"D:/Projects/slideio/processing-results/jpk.ws"}}
```

#### `results.set_class_color`

Changes the colour of a class on every slide, remembers it, and returns
`results.describe`.

| Parameter | Type | Default | Meaning |
|---|---|---|---|
| `class` | string | required | the class's name, in any case |
| `color` | string | required | `#rrggbb` only; a colour with an alpha part is `InvalidParams` |

A class that no attached layer has is `NotFound`. The workspace of this example
is a copy in which some nuclei were given a class for the purpose.

```
> {"jsonrpc":"2.0","id":6,"method":"results.set_class_color","params":{"class":"tumour","color":"#2e7d32"}}
< {"id":6,"jsonrpc":"2.0","result":{"attached":true,"layers":[{"classes":[],"index":0,"name":"tissue","objectCount":2,"stageState":"","unclassifiedCount":2,"updating":false,"view":{"colour":"#0072b2","colourByClass":true,"fill":false,"fillOpacity":0.3,"hiddenClasses":[],"visible":true}},{"classes":[{"color":"#2e7d32","count":2329,"name":"tumour"}],"index":1,"name":"nuclei","objectCount":6985,"stageState":"","unclassifiedCount":4656,"updating":false,"view":{"colour":"#e67e22","colourByClass":true,"fill":false,"fillOpacity":0.3,"hiddenClasses":[],"visible":true}}],"live":{"reason":"","state":"watching"},"selection":null,"workspace":"D:/work/classes.ws"}}
```

## Clients in this repository

The Python client and MCP server are described in
[`python/README.md`](../python/README.md). Some of their behaviour matters when
reading this document:

- **The call timeout covers the answer, not the sending.** When a viewer is
  frozen but alive, a call with a large request can block past its timeout.
- **A call waits 30 s for its answer by default.** Pass `timeout=` to
  `snapshot()` when `waitMs` comes near that, and to `slide.open` for a slow file.
- **`connect(launch=True)` starts a viewer only when none is running.** Otherwise
  it connects to the running one, or raises `AmbiguousViewer` when there are
  several.
- **The MCP server leaves the picture out of a timed-out snapshot.** The agent
  gets the rest of the result and is told to retry with a longer `waitMs`.
- **The MCP tools are built from the catalog** when the server starts, one per
  command, named like `viewer_view_get`.

## Security and patient data

- **No network port.** The endpoint is a named pipe on Windows and a Unix domain
  socket elsewhere. A Unix domain socket cannot be reached from another computer.
- **On Windows the viewer drops connections from the network.** Windows file
  sharing (SMB) also carries named pipes, and the Qt version this viewer uses,
  6.7.3, creates the pipe without `PIPE_REJECT_REMOTE_CLIENTS`, the flag that
  refuses them. The viewer therefore asks Windows about every new connection and
  keeps only one that Windows reports as local (`ERROR_PIPE_LOCAL`). Any other is
  closed without an answer, before a command is read, and leaves a warning in the
  log. That includes a program on this computer that connects through
  `\\127.0.0.1\pipe`.
- **Same user only.** The operating system admits only the user who runs the
  viewer (Qt's `UserAccessOption`). This is the only other barrier.
- **No token.** Every program of that user can connect, open any slide the user
  can read, and take snapshots. The viewer relies on being installed in a secure
  environment. An installation outside one should turn *Allow local automation
  clients* off in Preferences or review this decision.
- **Snapshots can contain PHI.** So can paths, labels and annotations. They are
  protected health information under the HIPAA Security Rule and personal data
  under the GDPR. The client is responsible for them once it has them.
- **The MCP server passes results on.** Snapshots go to the MCP client and from
  there to its model endpoint. Use it only with an endpoint approved for such
  data.
- **Label and macro images are not available to clients.** They are where a
  patient's name is printed. Only their names are listed.

**Every command is written to the viewer's log** with its name and parameters:

- a string over 200 characters, and any `png`, is replaced by its size in bytes
- an array over 32 elements is replaced by its length
- the parameters are cut at 2000 bytes
- a method name over 200 characters is replaced by its size, and control
  characters in it by `?`

Paths and slide ids do appear in the log. That was decided for the viewer's
secure environment.
