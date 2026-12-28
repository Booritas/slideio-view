# Viewer Automation Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** A local JSON-RPC endpoint inside the running viewer, a Python client that finds and drives it, and an MCP server built on the client, so an agent can open a slide, see what the user sees, navigate, set channels and layers, and attach processing results.

**Architecture:** `app::AutomationServer` (Qt Core + Qt Network, no widgets) owns the `QLocalServer`, newline-framed JSON-RPC 2.0, a command registry and the catalog. `ui::AutomationCommands` registers one thin handler per command, each calling a public method of `MainWindow` that does what the user gesture does. Pure conversions live in `ui::AutomationJson` and are unit-tested; the server is tested in app-tests through a real `QLocalSocket` under a `QCoreApplication`. A Python package `slideio_viewer` holds the client and the `slideio-viewer-mcp` server whose tools are generated from the catalog.

**Tech Stack:** C++17, Qt 6.7.3 (Core, Network, Widgets), Catch2 v3, CMake/Conan; Python 3.10+, `mcp>=1.2`, pytest.

**Spec:** `docs/superpowers/specs/2026-12-28-viewer-automation-design.md` (approved 2026-12-28). Section numbers below (§) refer to it.

## Global Constraints

- Core stays Qt-free; nothing in this plan touches `src/core`.
- `app` links `Qt6::Core` PUBLIC and gains `Qt6::Network` PRIVATE; `ui` links `app`. No `QNetworkAccessManager`, no TCP (§8).
- No test constructs a widget or a `QApplication`. app-tests may construct one `QCoreApplication` (§10).
- Never run a Qt-linked test executable directly; run through `ctest --test-dir build/build -C Release -R <suite> --output-on-failure` (CLAUDE.md). Build with `cmake --build build/build --config Release --target <target>`.
- Coding conventions: PascalCase classes, camelCase functions, `m_` members, `k` constants, 4-space indent, 120 columns, Allman braces for functions, `#pragma once`, include order own header / project / Qt / std.
- Protocol version is `1`. Error codes and names: `-32700 ParseError`, `-32600 InvalidRequest`, `-32601 MethodNotFound`, `-32602 InvalidParams`, `1000 NoSlide`, `1001 Busy`, `1002 Refused`, `1003 NotFound`, `1004 Failed`, `1005 Timeout`, `1006 Superseded`, `1007 StaleContext`. Every error carries `data.name` (§5.2).
- Wire: one JSON object per `\n`-terminated line, UTF-8, no `\r`; a line over 16 MiB closes the connection (§5.2, §7.1).
- Server name `slideio-viewer-<pid>`; `QLocalServer::UserAccessOption`; instance files in `<AppLocalDataLocation>/automation/<pid>.json` (§5.1).
- Snapshot: default `maxEdge` 1500, ceiling 4096, default `waitMs` 5000; a timed-out snapshot is error `1005` with the full result in `data` (§5.5).
- Coordinates: level-0 pixels, half-open rectangles, pixel centres at `+0.5` (§5.3). Colours `#rrggbb` lower-case on the wire.
- Settings key `automation/enabled`, default true; Preferences label *Allow local automation clients*; button *Disconnect clients*; status text *Automation: n client(s)* (§5.1).
- Python: `slideio_viewer` depends on `mcp>=1.2` only, never on `slideio_processor` (§7.3). MCP tool names `viewer_<command with . replaced by _>`; `slide.open` and `results.open` 120 s timeout, others 30 s.
- Commit after each task on branch `feat/automation`; do not push (the owner pushes in batches).

## Review Focus

1. A navigate rectangle with a NaN, infinite, negative or zero extent must be `InvalidParams`, never a view at scale 0 or infinity. Pinned in Task 5 (`parseNavigate`).
2. A `channels.set` whose second patch is bad must apply nothing from its first patch: the whole call is atomic. Pinned in Task 5 (`applyChannelPatches`).
3. A client that sends 16 MiB without a newline, or disconnects while an open is pending, must not crash the viewer or write to a dead socket. Pinned in Task 3.
4. An instance file with malformed JSON, or naming a dead pid, must be skipped by a client and removed by the sweep, never crash either. Pinned in Task 4.
5. A `slide.open` that is overtaken by a user's own Open must answer `Superseded`, never hang the client or report the user's slide as the requested one; a second automated open while one is pending must be `Busy`. The Busy half is pinned by a live test in Task 14; the Superseded half is manual check AU17 in Task 16, because only a user gesture can overtake an automated open.

---

### Task 1: JSON-RPC framing and error vocabulary

**Files:**
- Create: `src/app/include/slideio/viewer/app/JsonRpc.h`, `src/app/src/JsonRpc.cpp`
- Modify: `src/app/CMakeLists.txt` (add the .cpp)
- Test: `tests/app/JsonRpcTest.cpp`; add to `tests/CMakeLists.txt` app-tests sources

**Interfaces:**
- Produces, namespace `slideio::viewer::app::jsonrpc`:
  - `constexpr int kParseError = -32700, kInvalidRequest = -32600, kMethodNotFound = -32601, kInvalidParams = -32602, kNoSlide = 1000, kBusy = 1001, kRefused = 1002, kNotFound = 1003, kFailed = 1004, kTimeout = 1005, kSuperseded = 1006, kStaleContext = 1007;`
  - `const char* errorName(int code);` — the names in Global Constraints; `"Error"` for any other code.
  - `struct Request { QJsonValue id; QString method; QJsonObject params; bool isNotification() const; };` — `id` is `QJsonValue::Undefined` for a notification.
  - `struct ParseFailure { int code; QString message; QJsonValue id; };`
  - `std::variant<Request, ParseFailure> parseRequestLine(const QByteArray& line);`
  - `QByteArray resultMessage(const QJsonValue& id, const QJsonValue& result);` — compact JSON plus `\n`.
  - `QByteArray errorMessage(const QJsonValue& id, int code, const QString& message, QJsonObject data = {});` — sets `data["name"] = errorName(code)` before writing.
  - `struct CommandError { int code; QString message; QJsonObject data; };` and `template <typename T> using Expected = std::variant<T, CommandError>;` — the error type every pure function in this plan returns.

- [ ] **Step 1: Write the failing tests**

```cpp
TEST_CASE("parseRequestLine accepts a request and a notification", "[JsonRpc]")
{
    auto r = std::get<jsonrpc::Request>(jsonrpc::parseRequestLine(R"({"jsonrpc":"2.0","id":7,"method":"view.get","params":{"a":1}})"));
    CHECK(r.id.toInt() == 7); CHECK(r.method == "view.get"); CHECK(r.params["a"].toInt() == 1); CHECK_FALSE(r.isNotification());
    auto n = std::get<jsonrpc::Request>(jsonrpc::parseRequestLine(R"({"jsonrpc":"2.0","method":"slide.close"})"));
    CHECK(n.isNotification()); CHECK(n.params.isEmpty());
    auto s = std::get<jsonrpc::Request>(jsonrpc::parseRequestLine(R"({"jsonrpc":"2.0","id":"abc","method":"x"})"));
    CHECK(s.id.toString() == "abc");
}
TEST_CASE("parseRequestLine refuses what is not a request", "[JsonRpc]")
{
    CHECK(std::get<jsonrpc::ParseFailure>(jsonrpc::parseRequestLine("{not json")).code == jsonrpc::kParseError);
    CHECK(std::get<jsonrpc::ParseFailure>(jsonrpc::parseRequestLine("[1,2]")).code == jsonrpc::kInvalidRequest);
    CHECK(std::get<jsonrpc::ParseFailure>(jsonrpc::parseRequestLine(R"({"jsonrpc":"1.0","id":1,"method":"x"})")).code == jsonrpc::kInvalidRequest);
    CHECK(std::get<jsonrpc::ParseFailure>(jsonrpc::parseRequestLine(R"({"jsonrpc":"2.0","id":1})")).code == jsonrpc::kInvalidRequest);
    auto f = std::get<jsonrpc::ParseFailure>(jsonrpc::parseRequestLine(R"({"jsonrpc":"2.0","id":3,"method":"x","params":[1]})"));
    CHECK(f.code == jsonrpc::kInvalidParams); CHECK(f.id.toInt() == 3);   // the id survives so the error can be addressed
    CHECK(std::get<jsonrpc::ParseFailure>(jsonrpc::parseRequestLine(R"({"jsonrpc":"2.0","id":{},"method":"x"})")).code == jsonrpc::kInvalidRequest);
}
TEST_CASE("messages are one compact line with the error name in data", "[JsonRpc]")
{
    const QByteArray ok = jsonrpc::resultMessage(QJsonValue(7), QJsonObject{{"a", 1}});
    CHECK(ok.endsWith('\n')); CHECK(ok.count('\n') == 1);
    const QJsonObject o = QJsonDocument::fromJson(ok).object();
    CHECK(o["jsonrpc"].toString() == "2.0"); CHECK(o["id"].toInt() == 7); CHECK(o["result"].toObject()["a"].toInt() == 1);
    const QJsonObject e = QJsonDocument::fromJson(jsonrpc::errorMessage(QJsonValue(), jsonrpc::kBusy, "dialog", QJsonObject{{"reason", "modal"}})).object();
    CHECK(e["id"].isNull()); CHECK(e["error"].toObject()["code"].toInt() == 1001);
    CHECK(e["error"].toObject()["data"].toObject()["name"].toString() == "Busy");
    CHECK(e["error"].toObject()["data"].toObject()["reason"].toString() == "modal");
    CHECK(jsonrpc::errorName(-32601) == std::string("MethodNotFound")); CHECK(jsonrpc::errorName(42) == std::string("Error"));
}
TEST_CASE("a string result with a newline is still one line", "[JsonRpc]")
{
    CHECK(jsonrpc::resultMessage(QJsonValue(1), QJsonValue("a\nb")).count('\n') == 1);
}
```

- [ ] **Step 2: Run to verify failure**

Run: `cmake --build build/build --config Release --target slideio-viewer-app-tests` — Expected: compile error, `JsonRpc.h` not found.

- [ ] **Step 3: Implement `JsonRpc.{h,cpp}`**

Rules: the line must parse as a JSON object; `jsonrpc` must equal `"2.0"`; `method` a non-empty string; `params` absent or an object; `id` absent (notification), null, number or string, anything else `InvalidRequest`. A `ParseFailure` carries the request's `id` when the object had a usable one, else null. Use `QJsonDocument::toJson(QJsonDocument::Compact)`.

- [ ] **Step 4: Run tests** — `ctest --test-dir build/build -C Release -R app-tests --output-on-failure` — Expected: PASS.

- [ ] **Step 5: Commit** — `git add src/app tests && git commit -m "feat(app): JSON-RPC framing and the automation error vocabulary"`

---

### Task 2: Instance files

**Files:**
- Create: `src/app/include/slideio/viewer/app/AutomationInstanceFile.h`, `src/app/src/AutomationInstanceFile.cpp`
- Modify: `src/app/CMakeLists.txt`
- Test: `tests/app/AutomationInstanceFileTest.cpp`

**Interfaces:**
- Produces, namespace `slideio::viewer::app`:
  - `struct InstanceRecord { qint64 pid = 0; QString serverName; QString applicationVersion; int protocolVersion = 0; QString startedAt; };` — `serverName` is the FULL server name (`QLocalServer::fullServerName()`), so a client needs no platform rule to build it.
  - `QString instanceDirectory(const QString& appLocalDataDir);` → `<dir>/automation`.
  - `bool writeInstance(const QString& directory, const InstanceRecord& record);` — creates the directory, writes `<pid>.json` atomically (`QSaveFile`).
  - `bool removeInstance(const QString& directory, qint64 pid);`
  - `std::optional<InstanceRecord> parseInstance(const QByteArray& json);` — nullopt unless `pid > 0`, `serverName` non-empty and `protocolVersion > 0`.
  - `std::vector<InstanceRecord> listInstances(const QString& directory, const std::function<bool(qint64)>& isAlive);` — parseable and alive only, sorted by pid.
  - `int sweepInstances(const QString& directory, const std::function<bool(qint64)>& isAlive);` — deletes every `*.json` that is malformed or names a dead pid; returns the count; a missing directory is 0.
  - `bool processIsAlive(qint64 pid);` — Windows `OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION)` + `GetExitCodeProcess == STILL_ACTIVE`; elsewhere `kill(pid, 0) == 0 || errno == EPERM`.

- [ ] **Step 1: Write the failing tests** (a `QTemporaryDir` per case; `isAlive` is a lambda over a set of pids)

```cpp
TEST_CASE("an instance file round-trips", "[AutomationInstanceFile]")
{
    QTemporaryDir dir; InstanceRecord r{4242, "\\\\.\\pipe\\slideio-viewer-4242", "0.3.0", 1, "2026-12-28T10:00:00Z"};
    REQUIRE(writeInstance(dir.path(), r));
    REQUIRE(QFileInfo::exists(dir.path() + "/4242.json"));
    const auto listed = listInstances(dir.path(), [](qint64 pid) { return pid == 4242; });
    REQUIRE(listed.size() == 1); CHECK(listed[0].serverName == r.serverName); CHECK(listed[0].protocolVersion == 1);
    CHECK(removeInstance(dir.path(), 4242)); CHECK(listInstances(dir.path(), [](qint64) { return true; }).empty());
}
TEST_CASE("malformed and dead instances are skipped by list and deleted by sweep", "[AutomationInstanceFile]")
{
    QTemporaryDir dir;
    writeInstance(dir.path(), InstanceRecord{1, "a", "v", 1, ""});
    writeInstance(dir.path(), InstanceRecord{2, "b", "v", 1, ""});
    { QFile f(dir.path() + "/3.json"); f.open(QIODevice::WriteOnly); f.write("{not json"); }
    { QFile f(dir.path() + "/4.json"); f.open(QIODevice::WriteOnly); f.write(R"({"pid":4})"); }   // no serverName
    const auto alive = [](qint64 pid) { return pid == 2; };
    CHECK(listInstances(dir.path(), alive).size() == 1);
    CHECK(sweepInstances(dir.path(), alive) == 3);
    CHECK(QDir(dir.path()).entryList({"*.json"}).size() == 1);
    CHECK(sweepInstances(dir.path() + "/missing", alive) == 0);
    CHECK_FALSE(parseInstance("[]").has_value());
}
TEST_CASE("processIsAlive sees this process and not a free pid", "[AutomationInstanceFile]")
{
    CHECK(processIsAlive(QCoreApplication::applicationPid()));
    CHECK_FALSE(processIsAlive(std::numeric_limits<qint64>::max() / 2));
}
TEST_CASE("instanceDirectory is the automation folder beside the logs", "[AutomationInstanceFile]")
{
    CHECK(instanceDirectory("C:/x/SlideIO Viewer") == "C:/x/SlideIO Viewer/automation");
}
```

`QCoreApplication::applicationPid()` is static and needs no application object.

- [ ] **Step 2: Run to verify failure** — compile error.
- [ ] **Step 3: Implement** — JSON keys exactly `pid`, `serverName`, `applicationVersion`, `protocolVersion`, `startedAt`.
- [ ] **Step 4: Run app-tests** — PASS.
- [ ] **Step 5: Commit** — `git commit -m "feat(app): automation instance files"`

---

### Task 3: The automation server

**Files:**
- Create: `src/app/include/slideio/viewer/app/AutomationServer.h`, `src/app/src/AutomationServer.cpp`
- Create: `tests/app/support/CoreApplicationFixture.h` (header-only helpers)
- Modify: `CMakeLists.txt:45` (`find_package(Qt6 REQUIRED COMPONENTS Core Widgets OpenGLWidgets Network)`), `CMakeLists.txt:316-322` (move `Network` from `_qt_libs_optional` to `_qt_libs_required`), `src/app/CMakeLists.txt` (`PRIVATE Qt6::Network`, the .cpp, the header for AUTOMOC), `scripts/check-windows-qt-deploy.ps1:10-15` (add `bin\Qt6Network$suffix.dll`), `conanfile.py:36-38` (reword the brotli comment: QtNetwork is now linked for local sockets; brotli stays off because it serves HTTP compression), `CLAUDE.md:78` (drop "Qt6::Network is still unused"; say app links it for the automation server)
- Test: `tests/app/AutomationServerTest.cpp`

**Interfaces:**
- Produces, namespace `slideio::viewer::app`:
  - `class Responder` — copyable handle over shared state: `void result(const QJsonValue&)`, `void error(int code, const QString& message, QJsonObject data = {})`, `void error(const jsonrpc::CommandError&)`, `bool answered() const`. At most one answer; later calls are ignored; an answer after the connection closed is dropped silently.
  - `struct CommandSpec { QString name; QString description; QJsonObject paramsSchema; QJsonObject resultSchema; };`
  - `using Handler = std::function<void(const QJsonObject& params, Responder respond)>;`
  - `class AutomationServer : public QObject`:
    - `explicit AutomationServer(QObject* parent = nullptr);`
    - `bool listen(const QString& serverName);` — calls `QLocalServer::removeServer(serverName)` first (a stale Unix socket), sets `UserAccessOption`, listens. `void close();` closes the listener and every connection. `bool isListening() const; QString fullServerName() const;`
    - `void registerCommand(CommandSpec spec, Handler handler);` — replaces an earlier registration of the same name.
    - `QJsonArray catalog() const;` — one object per command, keys `name`, `description`, `params`, `result`, sorted by name.
    - `void setBusyCheck(std::function<std::optional<QString>()> check);` and `void setBusyExempt(QStringList names);` — when `check()` returns a reason, a non-exempt command is answered `kBusy` with `data.reason`.
    - `int clientCount() const; void disconnectClients();`
    - `static constexpr qint64 kMaxLineBytes = 16LL * 1024 * 1024;`
    - signals `void clientCountChanged(int count);` `void commandReceived(const QString& method, const QJsonObject& params);` (emitted before dispatch, for logging).
  - Dispatch rules: `ParseFailure` → its error with its id; notification → handled, no reply; unknown method → `kMethodNotFound` with `data.detail = method`; handler throwing `std::exception` → `kFailed` with `what()`; a handler answering synchronously or later both work.
- `CoreApplicationFixture.h` produces: `QCoreApplication& coreApplication();` (function-local static built with a fake `argc/argv`) and `bool waitUntil(const std::function<bool()>& done, int timeoutMs);` (spins `QCoreApplication::processEvents(QEventLoop::AllEvents, 10)` until `done()` or the timeout).

- [ ] **Step 1: Write the failing tests** (each test calls `coreApplication()` first; server names `QStringLiteral("slideio-viewer-test-%1-%2").arg(QCoreApplication::applicationPid()).arg(counter)`; a helper `QByteArray roundTrip(QLocalSocket&, const QByteArray& line, int ms = 2000)` writes the line and `waitUntil`s for a `\n`)

```cpp
TEST_CASE("a registered command answers over a local socket", "[AutomationServer]")
{
    AutomationServer server; server.registerCommand({"echo.ping", "replies", {}, {}}, [](const QJsonObject& p, Responder r) { r.result(QJsonObject{{"got", p["x"]}}); });
    REQUIRE(server.listen(name())); QLocalSocket client; client.connectToServer(server.fullServerName()); REQUIRE(client.waitForConnected(2000));
    REQUIRE(waitUntil([&] { return server.clientCount() == 1; }, 2000));
    const QJsonObject reply = QJsonDocument::fromJson(roundTrip(client, R"({"jsonrpc":"2.0","id":1,"method":"echo.ping","params":{"x":5}})" "\n")).object();
    CHECK(reply["id"].toInt() == 1); CHECK(reply["result"].toObject()["got"].toInt() == 5);
}
TEST_CASE("unknown method, parse failure, busy and exempt", "[AutomationServer]")
{
    // -32601 with data.detail == "nope"; "{bad" -> -32700 with null id;
    // setBusyCheck returning "modal" -> command "a" gets 1001 with data.reason "modal", exempt "viewer.state" still answers.
}
TEST_CASE("two pipelined requests are answered, order free", "[AutomationServer]")
{
    // write both lines at once; collect two replies; ids 1 and 2 both present.
}
TEST_CASE("a deferred responder after the socket closed is dropped without crashing", "[AutomationServer]")
{
    // handler stores Responder in a test variable; client disconnects; waitUntil clientCount()==0; stored.result(1); CHECK(stored.answered()) is false or true -- the assertion is that nothing crashes and clientCount stays 0.
}
TEST_CASE("a line over the limit closes the connection", "[AutomationServer]")
{
    // write kMaxLineBytes + 1 bytes of 'a' with no newline in 1 MiB chunks; waitUntil clientCount()==0 within 10 s.
}
TEST_CASE("a 4 MiB result arrives as one line", "[AutomationServer]")
{
    // handler returns QString(4 * 1024 * 1024, 'x'); the reply is read fully and parses; result length == 4 MiB.
}
TEST_CASE("the catalog lists commands sorted with their schemas", "[AutomationServer]")
{
    // register "b.x" then "a.y" with paramsSchema {"type":"object"}; catalog()[0]["name"] == "a.y"; ["params"]["type"] == "object"; a handler throwing std::runtime_error("boom") -> 1004 with message "boom".
}
TEST_CASE("disconnectClients drops every client and keeps listening", "[AutomationServer]") { /* two clients; disconnectClients(); clientCount()==0; isListening(); a new client connects */ }
```

- [ ] **Step 2: Run to verify failure** — compile error (`AutomationServer.h`).
- [ ] **Step 3: CMake and deploy changes listed under Files**, then implement `AutomationServer.{h,cpp}`. Per connection keep a `QByteArray` buffer; on `readyRead` append, split on `\n`, dispatch each complete line; if the buffer exceeds `kMaxLineBytes` with no newline, `disconnectFromServer()` and log once. Responder state: `struct State { QPointer<QLocalSocket> socket; QJsonValue id; bool notification; bool answered; }`.
- [ ] **Step 4: Build and run app-tests** — PASS. Also run `ctest -R "core-tests|infra-tests|ui-tests"` once to confirm the `find_package` change broke nothing.
- [ ] **Step 5: Commit** — `git commit -m "feat(app): AutomationServer over QLocalServer with a command catalog"`

---

### Task 4: Automation settings

**Files:**
- Create: `src/ui/include/slideio/viewer/ui/AutomationSettings.h`, `src/ui/src/AutomationSettings.cpp`
- Modify: `src/ui/CMakeLists.txt`
- Test: `tests/ui/AutomationSettingsTest.cpp`; add to ui-tests sources

**Interfaces:**
- Produces, namespace `slideio::viewer::ui`: `struct AutomationSettings { bool enabled = true; };` `AutomationSettings loadAutomationSettings(QSettings&);` `void saveAutomationSettings(QSettings&, const AutomationSettings&);` key `automation/enabled`. Follows `BuiltLevelCacheSettings.h` in shape.

- [ ] **Step 1: Tests** (a `QSettings` over a `QTemporaryFile` INI, as `BuiltLevelCacheSettingsTest.cpp` does): default is enabled when the key is absent; `saveAutomationSettings({false})` then load → false; the stored key is `automation/enabled`.
- [ ] **Step 2: Fail** — compile error. **Step 3: Implement.** **Step 4: ui-tests PASS.**
- [ ] **Step 5: Commit** — `git commit -m "feat(ui): automation/enabled preference"`

---

### Task 5: Pure JSON conversions and parameter parsing

**Files:**
- Create: `src/ui/include/slideio/viewer/ui/AutomationJson.h`, `src/ui/src/AutomationJson.cpp`
- Modify: `src/ui/CMakeLists.txt`
- Test: `tests/ui/AutomationJsonTest.cpp`

**Interfaces:**
- Consumes: `jsonrpc::CommandError`, `jsonrpc::Expected<T>` (Task 1); `core::SlideInfo`, `core::ChannelInfo`, `core::Calibration`, `core::Annotation`, `core::AnnotationLayer`, `core::ResultLayerInfo`, `core::ResultsLayerView`, `core::ResultDetails`, `core::Color`, `core::Rect<double>`; `core::annotationTypeName`, `core::effectiveLayerId`, `core::calibrationSourceName`.
- Produces, namespace `slideio::viewer::ui`:
  - `constexpr int kProtocolVersion = 1; constexpr int kDefaultSnapshotMaxEdge = 1500; constexpr int kMaxSnapshotMaxEdge = 4096; constexpr int kDefaultSnapshotWaitMs = 5000; constexpr double kDefaultNavigateMargin = 0.05;`
  - `QString hexColor(float r, float g, float b);` (`#rrggbb`, components clamped to [0,1], rounded) and `QString hexColor(core::Color);` and `bool parseHexColor(const QString&, float& r, float& g, float& b);` (exactly `#` + 6 hex digits, either case) and `bool parseHexColor(const QString&, core::Color&);` (same rule, alpha 255).
  - `QJsonObject rectJson(const core::Rect<double>&);` and `jsonrpc::Expected<core::Rect<double>> parseRect(const QJsonValue&);` — all four finite, width and height > 0.
  - `struct ViewState { core::Rect<double> rect; double centerX = 0, centerY = 0, scale = 1; int z = 0, t = 0; int viewportWidth = 0, viewportHeight = 0; quint64 revision = 0; };` `QJsonObject viewJson(const ViewState&);` keys as §5.3 `view.get`.
  - `struct NavigateParams { std::optional<core::Rect<double>> rect; std::optional<double> centerX, centerY, scale; std::optional<int> z, t; double margin = kDefaultNavigateMargin; std::optional<quint64> expectedRevision; };` `jsonrpc::Expected<NavigateParams> parseNavigate(const QJsonObject& params, int zSlices, int tFrames);` — `rect` with `center` or `scale` is `kInvalidParams`; `center` needs both `x` and `y`; `scale` finite > 0; `z`/`t` in `[0, count)` else `kInvalidParams` with `data.detail` naming the field; `margin` in [0, 0.45].
  - `QJsonObject calibrationJson(const core::Calibration&);` — `micronsPerPixelX`, `micronsPerPixelY`, `source` from `calibrationSourceName`.
  - `QJsonArray channelsJson(const std::vector<core::ChannelInfo>&);` — per §5.3: `index, name, dataType` (as `core::dataTypeName` if one exists, else the enum's int), `color`, `visible`, `intensity`, `displayRange {min, max, auto}` where `auto = !userOverrideRange`.
  - `QJsonObject slideJson(const core::SlideInfo&, int sceneIndex, const std::string& slideId, const core::Calibration&, bool colorManaged);` — every key of §5.3 `slide.describe`; `levels[]` from `info.levels` (`index, width, height, scale`); `scenes[]` from `info.scenes` where `!isAuxiliary`; `associatedImages[]` names from `info.auxImages`; `stain` null when `info.stainRendition` is None, else `{preset, residual}` using the preset's name as `StainSeparationPolicy` spells it.
  - `jsonrpc::Expected<std::vector<core::ChannelInfo>> applyChannelPatches(const std::vector<core::ChannelInfo>& current, const QJsonValue& patches);` — `patches` must be a non-empty array of objects; each has `index` in range (else `kNotFound`, `data.detail = "channel <i>"`); optional `visible` bool, `color` hex, `intensity` finite in [0, 4], `displayRange` either `"auto"` (copy `autoDisplayRange` into `displayRange`, `userOverrideRange = false`) or `{min, max}` finite with `min < max` (`userOverrideRange = true`, `displayRange.autoDetected = false`). Validate every patch before applying any.
  - `jsonrpc::Expected<std::vector<core::AnnotationLayer>> applyLayerPatch(std::vector<core::AnnotationLayer> layers, const QJsonObject& params);` — `id` required; unknown → `kNotFound`; `visible`, `locked` bool; `opacity` finite, clamped to [0, 1].
  - `QJsonObject layerJson(const core::AnnotationLayer&, int annotationCount, bool active);`
  - `QJsonObject annotationJson(const core::Annotation&, const std::vector<core::AnnotationLayer>&, bool selected);` — `id, type (core::annotationTypeName), label, classification, layerId (effectiveLayerId), bounds (rectJson of boundingBox), selected`.
  - `jsonrpc::Expected<QSize> snapshotTargetSize(QSize framebuffer, int maxEdge);` — `maxEdge < 1` → `kInvalidParams`; `maxEdge > 4096` → clamp to 4096; returns the framebuffer size scaled so the longer edge is ≤ `maxEdge`, never upscaled, keeping aspect (round, minimum 1).
  - `QJsonObject resultsLayerJson(const core::ResultLayerInfo&, int index, const core::ResultsLayerView&, bool updating, const std::vector<core::Color>& classColours, core::Color layerColour);` — §5.3 `results.describe` layer object; `classes[i].color = hexColor(classColours[i])`; `view.colour` the view's colour when set else `hexColor(layerColour)`.
  - `QJsonObject resultDetailsJson(const std::string& id, const core::ResultDetails&);` — `id, layer, classes[], stage, measurements[{name, value, unit, assertedBy}]`.
  - `jsonrpc::Expected<core::ResultsLayerView> applyResultsLayerPatch(core::ResultsLayerView view, const QJsonObject& params);` — `visible`, `fill`, `colourByClass` bool; `fillOpacity` finite clamped [0,1]; `hiddenClasses` array of strings; `colour` hex or null (clears).

- [ ] **Step 1: Write the failing tests** — one `TEST_CASE` per function above; the ones that pin Review Focus 1 and 2:

```cpp
TEST_CASE("parseNavigate refuses a rect it cannot show", "[AutomationJson]")
{
    for (const char* bad : {R"({"rect":{"x":0,"y":0,"width":0,"height":5}})", R"({"rect":{"x":0,"y":0,"width":-1,"height":5}})",
                            R"({"rect":{"x":"NaN","y":0,"width":1,"height":1}})", R"({"rect":{"x":0,"y":0,"width":1e400,"height":1}})",
                            R"({"rect":{"x":0,"y":0,"width":1,"height":1},"scale":2})", R"({"scale":0})", R"({"z":3})"}) {
        INFO(bad);
        const auto r = parseNavigate(QJsonDocument::fromJson(bad).object(), 3, 1);
        REQUIRE(std::holds_alternative<jsonrpc::CommandError>(r));
        CHECK(std::get<jsonrpc::CommandError>(r).code == jsonrpc::kInvalidParams);
    }
    const auto ok = std::get<NavigateParams>(parseNavigate(QJsonDocument::fromJson(R"({"center":{"x":10,"y":20},"scale":0.5,"z":2,"expectedRevision":9})").object(), 3, 1));
    CHECK(ok.centerX == 10); CHECK(ok.scale == 0.5); CHECK(ok.z == 2); CHECK(ok.expectedRevision == 9); CHECK(ok.margin == 0.05);
}
TEST_CASE("applyChannelPatches is all or nothing", "[AutomationJson]")
{
    std::vector<core::ChannelInfo> ch(2);
    const QJsonValue patches = QJsonDocument::fromJson(R"([{"index":0,"visible":false},{"index":7,"visible":false}])").array();
    const auto r = applyChannelPatches(ch, patches);
    REQUIRE(std::holds_alternative<jsonrpc::CommandError>(r)); CHECK(std::get<jsonrpc::CommandError>(r).code == jsonrpc::kNotFound);
    const auto good = std::get<std::vector<core::ChannelInfo>>(applyChannelPatches(ch, QJsonDocument::fromJson(R"([{"index":1,"color":"#FF0080","intensity":2,"displayRange":{"min":10,"max":200}}])").array()));
    CHECK(good[1].colorR == 1.0f); CHECK(good[1].colorG == 0.0f); CHECK(good[1].colorB == Catch::Approx(128.0f / 255.0f));
    CHECK(good[1].userOverrideRange); CHECK(good[1].displayRange.displayMin == 10); CHECK_FALSE(good[0].userOverrideRange);
    CHECK(std::get<jsonrpc::CommandError>(applyChannelPatches(ch, QJsonDocument::fromJson(R"([{"index":0,"color":"red"}])").array())).code == jsonrpc::kInvalidParams);
}
TEST_CASE("snapshotTargetSize caps the long edge and never upscales", "[AutomationJson]")
{
    CHECK(std::get<QSize>(snapshotTargetSize({3000, 2000}, 1500)) == QSize(1500, 1000));
    CHECK(std::get<QSize>(snapshotTargetSize({800, 600}, 1500)) == QSize(800, 600));
    CHECK(std::get<QSize>(snapshotTargetSize({9000, 100}, 10000)) == QSize(4096, 46));
    CHECK(std::holds_alternative<jsonrpc::CommandError>(snapshotTargetSize({800, 600}, 0)));
}
TEST_CASE("hexColor and parseHexColor round-trip", "[AutomationJson]") { /* #ff0080 -> floats -> #ff0080; "ff0080", "#ff00", "#gg0000" refused */ }
TEST_CASE("slideJson describes a fluorescence scene and a manual calibration", "[AutomationJson]")
{
    // SlideInfo with width 1000, height 500, 3 channels named DAPI/GFP/TxRed, numZSlices 5, scenes {0 "A", 1 "B"}, auxImages {"label"}, levels {0: 1000x500 scale 1, 1: 500x250 scale 0.5}
    // Calibration{ {0.25, 0.25}, Manual } -> json["calibration"]["source"] == "manual"; json["zSlices"] == 5; json["associatedImages"] == ["label"]; json["scenes"].size()==2; json["channels"][0]["name"]=="DAPI"; json["stain"].isNull()
}
TEST_CASE("slideJson describes an RGB scene and a stain view", "[AutomationJson]") { /* 3-channel Byte brightfield, resolutionX/Y 2.5e-7, no override -> calibration.source "metadata", micronsPerPixelX 0.25, brightfield true, stain null; with stainRendition HE + residual -> stain {preset: "H&E", residual: true} */ }
TEST_CASE("applyLayerPatch clamps opacity and refuses an unknown id", "[AutomationJson]") { /* defaultLayers(); {"id":"teaching","opacity":7} -> 1.0; {"id":"nope"} -> kNotFound; {"id":"diagnostic","visible":false} -> visible false, others untouched */ }
TEST_CASE("annotationJson names the serializer's type and the effective layer", "[AutomationJson]") { /* a RectangleGeometry annotation with empty layerId on defaultLayers() -> type "rectangle", layerId "diagnostic", bounds width/height */ }
TEST_CASE("resultsLayerJson and applyResultsLayerPatch", "[AutomationJson]") { /* classes[0].count, view.hiddenClasses round trip; "colour": null clears; fillOpacity 3 -> 1 */ }
```

- [ ] **Step 2: Run to verify failure** — compile error.
- [ ] **Step 3: Implement `AutomationJson.{h,cpp}`** — one function per bullet; `jsonrpc::CommandError{kInvalidParams, "...", {{"detail", field}}}` for every refusal.
- [ ] **Step 4: ui-tests PASS.**
- [ ] **Step 5: Commit** — `git commit -m "feat(ui): automation JSON conversions and parameter parsing"`

---

### Task 6: ViewportWidget additions — rect navigation, frame completeness, snapshot

**Files:**
- Modify: `src/ui/include/slideio/viewer/ui/ViewportWidget.h` (public section near `showAnnotation`, signals block), `src/ui/src/ViewportWidget.cpp` (`showAnnotation` at :3366 as the pattern; `setZSlice`/`setTFrame` :5462-5518; `setChannelSettings` :3436; `paintGL` tail :6076-6097; `paintOverlay` :5111)

**Interfaces:**
- Produces on `ViewportWidget`:
  - `void showRect(const core::RectF& target, double marginFraction);` — like `showAnnotation` without the lookup: `activateSnapshot` when GL is up, `controller->showRect`, `emit viewportChanged()`, `update()`. No-op without a controller.
  - `void setView(double centerX, double centerY, double scale);` — same pattern over `controller->setView`.
  - `bool lastFrameComplete() const;` — what the last `paintGL` reported.
  - `void setOverlaysSuppressed(bool suppressed);` — `paintOverlay()` returns at once while true.
  - `void requestSnapshot(int waitMs, bool overlays, std::function<void(const QImage& image, bool complete)> done);` — appends `done` to a pending list, calls `update()`, and completes the whole list on the next `frameRendered(true)` or when a single-shot timer of `waitMs` fires, whichever first: `setOverlaysSuppressed(!overlays)`, `QImage image = grabFramebuffer()`, `setOverlaysSuppressed(false)`, then each `done(image, complete)`. With no slide open, `done(QImage(), false)` at once.
  - signals: `void frameRendered(bool complete);` emitted at the end of `paintGL` with `complete = (tilesSkipped == 0 && !morePending)`, also from the early "no tiles visible" return with `true`; `void zTChanged(int z, int t);` emitted by `setZSlice`/`setTFrame` after the change; `void channelSettingsChanged();` emitted by `setChannelSettings` when it applied.

- [ ] **Step 1: Add the declarations and implement them.** `paintGL` keeps `tilesSkipped` and `morePending` as they are and adds the one `emit` after `paintOverlay()`; the early return at :5694-5705 emits `frameRendered(true)` before returning. Pending snapshot requests are a `std::vector<std::function<...>>` plus a `QTimer*` in `Impl`; `closeSlide()` completes any pending request with `(QImage(), false)` (add to `releaseSlide`).
- [ ] **Step 2: Build** — `cmake --build build/build --config Release` — Expected: success, zero new warnings.
- [ ] **Step 3: Run all four suites** — PASS (nothing here is reachable from a test; the suites prove nothing broke).
- [ ] **Step 4: Commit** — `git commit -m "feat(ui): rect navigation, frame completeness and snapshot capture on the viewport"`

---

### Task 7: The scripting surface on MainWindow

**Files:**
- Modify: `src/ui/include/slideio/viewer/ui/MainWindow.h` (public section), `src/ui/src/MainWindow.cpp` (scene lambda :1864-1878, channel wire :1904, Z/T wires :1949-1957, `attachResults` :3236, `openProcessingResults` :3335-3408, `closeProcessingResults` :3302, `reloadProcessingResults` :3410, `saveResultsSettings` :3316, results callbacks :3679-3740, `refreshCalibration` :2863, slideOpened/slideClosed handlers :1479/:1752)
- Modify: `src/ui/include/slideio/viewer/ui/ChannelMixerPanel.h`, `src/ui/src/ChannelMixerPanel.cpp` (`setChannels` :607)

**Interfaces:**
- Consumes: Task 6's `zTChanged`, `channelSettingsChanged`, `viewportChanged`.
- Produces on `MainWindow` (all UI thread):
  - `void closeSlide();` — exactly what the Close action's lambda at :1125-1137 does (move that body into this method and have the lambda call it).
  - `bool setScene(int index);` — the Scenes-panel lambda's body (:1864-1878) made a method taking the index; returns false when no file is open, the index is out of `[0, slideInfo().scenes.size())`, or the scene is already shown. The lambda calls it.
  - `bool setZT(int z, int t);` — false when no slide, or `z` not in `[0, numZSlices)` or `t` not in `[0, numTFrames)`; else `viewport.setZSlice(z); viewport.setTFrame(t); ztNavigationWidget->setCurrentValues(z, t)`.
  - `void applyChannelSettings(const std::vector<core::ChannelInfo>& channels);` — `channelMixerPanel->applyChannelSettings(channels)`, which emits `channelSettingsChanged` into the existing wire.
  - `enum class ResultsAttachOutcome { Attached, RefusedScene, SlideMoved, NotFound, Failed };` `struct ResultsAttachResult { ResultsAttachOutcome outcome; QString message; };` `ResultsAttachResult attachResultsWorkspace(const std::string& dir, bool attachAnyway);` — the body of `openProcessingResults` from after the folder dialog, with the three boxes replaced by returns carrying the boxes' exact `tr()` texts as `message`; a `dir` with no `workspace.store` file is `NotFound` before any open; `Attached` after `attachResults(...)`, `resultsAttachAnywayPath`, `saveResultsSettings()`, `resultsPanel->show(); raise()`. `openProcessingResults()` becomes: dialog, call this, show the box the outcome names (a `SlideMoved` outcome shows the Attach-anyway box and on accept calls again with `attachAnyway = true`).
  - `void closeResults();` → `Impl::closeProcessingResults()`. `std::optional<QString> reloadResults();` → `reloadProcessingResults` with the box's text returned instead of shown (the box stays for the menu path: the menu lambda shows what the method returns).
  - `void setResultsLayerView(int layer, const core::ResultsLayerView& view);` — `results->setLayerView`, `saveResultsSettings()`, `viewportWidget->update()`, `resultsPanel->scheduleRebuild()`.
  - `void setResultsClassColour(const std::string& className, core::Color colour);` — the `classColourChosen` lambda's body (:3724-3728) plus `resultsPanel->scheduleRebuild()`.
  - `core::Calibration calibration() const;` `std::string resultsWorkspacePath() const;` `ViewportWidget& viewport();` `app::AnnotationModel& annotationModel();` `app::ResultsOverlayService& resultsService();` `bool slideLoadInFlight() const;`
  - `quint64 stateRevision() const;` — a counter in `Impl` incremented by `bumpRevision()` from: the `slideOpened` handler, the `slideClosed` handler, `viewportChanged`, `zTChanged`, `channelSettingsChanged`, `AnnotationModel::layersChanged`, and inside `attachResults`/`detachResults` (§5.2: not from results refresh or layer-view changes).
- Produces on `ChannelMixerPanel`: `void applyChannelSettings(const std::vector<core::ChannelInfo>& channels);` — sets `m_impl->channels` (size must match, else ignored), leaves `originalChannels` and `preToggleVisibility` alone, `rebuildRows()`, `emit channelSettingsChanged(channels)`.

- [ ] **Step 1: Implement every method above**, refactoring the lambdas to call them so the menu and panel paths and the automation path are the same code.
- [ ] **Step 2: Build; run all four suites** — PASS.
- [ ] **Step 3: Install and smoke by hand** (`cmake --install build/build --config Release`, viewer closed first; compare the exe timestamps): open a slide, switch scene from the panel, Open Processing Results on `D:/Projects/slideio/processing-results/jpk.ws` (expect the same boxes as before on a mismatch), toggle a channel. Record the result in the commit message.
- [ ] **Step 4: Commit** — `git commit -m "refactor(ui): MainWindow scripting surface -- scene, Z/T, channels, results without dialogs"`

---

### Task 8: Server lifecycle in MainWindow, Preferences, status bar

**Files:**
- Create: `src/ui/include/slideio/viewer/ui/AutomationCommands.h`, `src/ui/src/AutomationCommands.cpp`
- Modify: `src/ui/src/MainWindow.cpp` (constructor near :3515, destructor :4030, `openPreferences` :2462-2520), `src/ui/include/slideio/viewer/ui/PreferencesDialog.h` and `.cpp`, `src/ui/include/slideio/viewer/ui/StatusBarManager.h` and `.cpp`, `src/ui/CMakeLists.txt`

**Interfaces:**
- Consumes: `app::AutomationServer`, `app::AutomationInstanceFile` (Tasks 2-3), `ui::AutomationSettings` (Task 4), `ui::kProtocolVersion`, `viewJson`, `slideJson` (Task 5), `MainWindow::stateRevision()` and accessors (Task 7).
- Produces:
  - `void registerViewerCommands(app::AutomationServer& server, MainWindow& window);` in `AutomationCommands.h` — this task registers `viewer.describe` and `viewer.state` only; Tasks 9-11 add the rest in the same file, one `static void registerXxx(server, window)` per group.
  - `PreferencesDialog` constructor gains `bool automationEnabled` after `wandTolerance`; `[[nodiscard]] bool automationEnabled() const;` signal `void disconnectAutomationClientsRequested();` (the *Disconnect clients* button, under an "Automation" group box with the checkbox *Allow local automation clients*).
  - `StatusBarManager::setAutomationClientCount(int count);` — a permanent label *Automation: n client(s)* (`tr("Automation: %n client(s)", nullptr, count)`), hidden at 0, with a context menu holding *Disconnect clients* that emits `StatusBarManager::disconnectAutomationClientsRequested()`.
  - In `MainWindow::Impl`: `std::unique_ptr<app::AutomationServer> automation; AutomationSettings automationSettings; void startAutomation(); void stopAutomation();`
    - `startAutomation()`: with `appLocalData = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation)` (the base `AppPaths.h` already uses), `sweepInstances(instanceDirectory(appLocalData), processIsAlive)`; `automation->listen("slideio-viewer-<pid>")`; on success `writeInstance(...)` with `fullServerName()`, the application version (`QCoreApplication::applicationVersion()` or `AboutInfo`'s), `kProtocolVersion`, now in ISO 8601 UTC; log one info line with the full name; on failure log a warning and leave `automation` listening nowhere.
    - `stopAutomation()`: `automation->close()`, `removeInstance(...)`.
    - Busy check: `[]() -> std::optional<QString> { return QApplication::activeModalWidget() != nullptr ? std::optional<QString>("a dialog is open") : std::nullopt; }`; exempt `viewer.describe`, `viewer.state`.
    - `commandReceived` → `spdlog::info("Automation: {} {}", method, elidedParams)` where any string value over 200 characters and any key named `png` is replaced by `"<n bytes>"`.
    - `clientCountChanged` → status bar.
  - Constructor: read `loadAutomationSettings` once into the member, `registerViewerCommands`, `startAutomation()` when enabled. Destructor: `stopAutomation()` before `m_impl->results.reset()`. `openPreferences`: pass the member; if the dialog's value differs, save and start or stop.
  - `viewer.describe` result: `{application: {name: "SlideIO Viewer", version, pid}, protocolVersion: 1, commands: server.catalog()}`.
  - `viewer.state` result (§5.3): `revision`, `slide` (null unless `viewport.isSlideOpen()`, else `{path, sceneIndex, slideId, associatedImage}` with `associatedImage` the aux image's name or null), `loading: window.slideLoadInFlight()`, `view` (null unless a controller exists and no aux image; else `viewJson`), `results: {attached, workspace}`, `selection` (null or `{annotationId}`), `modalDialog: QApplication::activeModalWidget() != nullptr`.

- [ ] **Step 1: Implement** the above. Schemas for the two commands: `paramsSchema = {"type":"object","additionalProperties":false}`; `resultSchema = {"type":"object"}` with `properties` naming the top-level keys.
- [ ] **Step 2: Build, run suites, install.** Start the viewer, then from PowerShell:

```powershell
$p = Get-ChildItem "$env:LOCALAPPDATA\SlideIO\SlideIO Viewer\automation\*.json" | Select-Object -First 1
$name = (Get-Content $p | ConvertFrom-Json).serverName
$pipe = New-Object System.IO.Pipes.NamedPipeClientStream(".", ($name -replace '^\\\\\.\\pipe\\',''), [System.IO.Pipes.PipeDirection]::InOut)
$pipe.Connect(2000); $w = New-Object System.IO.StreamWriter($pipe); $w.AutoFlush = $true; $r = New-Object System.IO.StreamReader($pipe)
$w.Write('{"jsonrpc":"2.0","id":1,"method":"viewer.describe"}' + "`n"); $r.ReadLine()
```

Expected: one line of JSON with `"protocolVersion":1` and two commands; the status bar shows *Automation: 1 client*; the log has the connection and the command. Then open Preferences, untick the box, OK: the pipe read returns null and the instance file is gone.

- [ ] **Step 3: Commit** — `git commit -m "feat(ui): automation server lifecycle, Preferences toggle, status bar, viewer.describe/state"`

---

### Task 9: Slide and view commands

**Files:**
- Modify: `src/ui/src/AutomationCommands.cpp` (add `registerSlideCommands`, `registerViewCommands`)

**Interfaces:**
- Consumes: `MainWindow::openSlide/closeSlide/setScene/setZT/calibration/viewport/stateRevision`, `ViewportWidget::showRect/setView/requestSnapshot/fitToSlide/slideInfo/isSlideOpen/isAuxImageShown/currentSceneIndex/currentSlideId/currentFilePath/controller`, signals `slideOpened/errorOccurred/loadingFinished`; `driverIdForPath` (`DriverFilters.h`); `parseNavigate`, `snapshotTargetSize`, `slideJson`, `viewJson`, `parseRect` (Task 5).
- Produces the commands `slide.open`, `slide.close`, `slide.describe`, `slide.set_scene`, `view.get`, `view.navigate`, `view.fit`, `view.snapshot` as §5.3 specifies, with these rules:
  - A shared helper `std::optional<jsonrpc::CommandError> sceneRefusal(MainWindow&)` → `kNoSlide` ("No slide is open" / "An associated image is shown") used by every command but `slide.open`, `slide.close`, `viewer.describe` and `viewer.state`; below, "`requireScene`" means answering that error and returning when it is set.
  - `slide.close`: `window.closeSlide()` whether or not a slide is open; answer `{}`.
  - `slide.open`: `path` required string; `scene` optional int ≥ 0; `driver` optional string (default `driverIdForPath(path)`). If `window.slideLoadInFlight()` or an automation open is pending → `kBusy` (`data.reason = "an open is in progress"`). Call `window.openSlide(path, driver)`, THEN connect three one-shot connections on a small `QObject` waiter owned by the commands object: `slideOpened(p)` with `p == path` → if `scene == 0` or `scene == viewport.currentSceneIndex()` answer `slideJson(...)`, else if `scene >= scenes.size()` answer `kNotFound` (`"scene <n>"`), else call `window.setScene(scene)` and wait for the next `slideOpened` the same way; `errorOccurred(m)` → `kFailed` with `m`; `loadingFinished()` without a matching `slideOpened` → `kSuperseded`. Disconnect all three on any answer.
  - `slide.set_scene`: `index` int; `requireScene`; `window.setScene(index)` false with index out of range → `kNotFound`, same index → answer the current description; else wait for `slideOpened` as above (`errorOccurred` → `kFailed`).
  - `view.get`: build `ViewState` from `controller()->viewport()` (`visibleSlideRect`, `centerX/Y`, `scale`, `screenWidth/Height`), `currentZSlice/TFrame`, `stateRevision()`.
  - `view.navigate`: `parseNavigate(params, numZSlices, numTFrames)`; `expectedRevision` mismatch → `kStaleContext` with `data.revision`; `rect` → `showRect(rect, margin)`; `center`/`scale` → `setView(cx or current, cy or current, scale or current)`; `z`/`t` → `setZT`; answer `view.get`.
  - `view.fit`: `fitToSlide()`, answer `view.get`.
  - `view.snapshot`: `region` optional (`parseRect`), `maxEdge` default 1500, `waitMs` default 5000 (≥ 0), `overlays` default true, `savePath` optional string, `expectedRevision` (mismatch → `kStaleContext` with `data.revision`, checked before any navigation); `snapshotTargetSize(viewport.size() * devicePixelRatioF(), maxEdge)` validated first; if `region`, `showRect(region, margin 0.05)`; then `requestSnapshot(waitMs, overlays, done)` where `done` scales the image to the target size with `Qt::SmoothTransformation`, encodes PNG (`QBuffer`), and builds `{png (base64 or null), width, height, rect: rectJson(visibleSlideRect at capture), scale: width / rect.width, z, t, revision, complete, savedTo?}`; with `savePath` write the PNG there (`kFailed` when the write fails) and set `png` null. `complete == false` → `error(kTimeout, "The view did not finish rendering within <waitMs> ms", result)`; else `result`.

- [ ] **Step 1: Implement the two register functions** with schemas describing every parameter above (`"description"` on each property, the defaults as `"default"`).
- [ ] **Step 2: Build, suites, install; drive by hand** with the Task 8 pipe snippet: `slide.open` of `JP2K-33003-1.svs` answers with `width`/`height` and the window shows it; `view.navigate {"rect":{"x":10000,"y":8000,"width":2000,"height":1500}}` moves the view; `view.snapshot {"savePath":"C:/temp/snap.png"}` writes a PNG that matches the screen and reports `complete:true`; `slide.open` of a `.txt` answers `1004` and the error box appears.
- [ ] **Step 3: Commit** — `git commit -m "feat(ui): slide and view automation commands, snapshot"`

---

### Task 10: Channels, layers and annotations commands

**Files:**
- Modify: `src/ui/src/AutomationCommands.cpp` (add `registerChannelCommands`, `registerLayerCommands`, `registerAnnotationCommands`)

**Interfaces:**
- Consumes: `applyChannelPatches`, `channelsJson`, `applyLayerPatch`, `layerJson`, `annotationJson` (Task 5); `MainWindow::applyChannelSettings/annotationModel/calibration/viewport`; `app::AnnotationModel::layers/setLayers/setActiveLayer/activeLayerId/annotations/selectedId/setSelected/clearSelection/find`; `core::annotationsToGeoJson` with a `GeoJsonExportContext` built as `MainWindow::Impl::exportAnnotations` builds it (copy that construction into a helper `GeoJsonExportContext exportContextFor(MainWindow&)` in `AutomationCommands.cpp`, or expose the existing one); `ViewportWidget::showAnnotation`.
- Produces `channels.set`, `layers.list`, `layers.set`, `layers.set_active`, `annotations.list`, `annotations.select`, `annotations.show` per §5.3:
  - `channels.set`: `requireScene`; `applyChannelPatches(viewport.slideInfo().channels, params["channels"])`; `window.applyChannelSettings(result)`; answer `channelsJson(viewport.slideInfo().channels)`.
  - `layers.list`: `{layers: [...]}` bottom first; `annotationCount` counts `effectiveLayerId == layer.id`; `active == model.activeLayerId()`.
  - `layers.set`: `applyLayerPatch(model.layers(), params)`; `model.setLayers(result)` returning false → `kRefused` with the message `isValidLayerList` gives; answer `layers.list`.
  - `layers.set_active`: unknown id → `kNotFound`; `model.setActiveLayer(id)`; answer `layers.list`.
  - `annotations.list`: optional `layer` (string, unknown → `kNotFound`), `selected` bool, `geojson` bool; filter; `featureCollection` is `annotationsToGeoJson(filtered, context, now)` parsed into a `QJsonObject` (an `error` from it → `kFailed`).
  - `annotations.select`: `id` string or null; null → `clearSelection()`; a `setSelected(id)` that leaves `selectedId() != id` → `kNotFound`; answer `{selection: id or null}`.
  - `annotations.show`: `model.find(id) == nullptr` → `kNotFound`; `viewport.showAnnotation(id)`; answer `view.get`.

- [ ] **Step 1: Implement.** **Step 2: Build, suites, install; by hand:** on a fluorescence slide `channels.set` hides channel 0 and the Channels panel unticks it; `layers.set {"id":"diagnostic","visible":false}` hides annotations and the Layers tab unticks the eye; `annotations.list {"geojson":true}` returns a FeatureCollection whose feature count equals the list panel's row count.
- [ ] **Step 3: Commit** — `git commit -m "feat(ui): channels, layers and annotations automation commands"`

---

### Task 11: Results commands

**Files:**
- Modify: `src/ui/src/AutomationCommands.cpp` (add `registerResultsCommands`)

**Interfaces:**
- Consumes: `MainWindow::attachResultsWorkspace/closeResults/reloadResults/setResultsLayerView/setResultsClassColour/resultsService/resultsWorkspacePath`; `app::ResultsOverlayService::attached/layers/layerState/layerView/liveState/liveUnavailableReason/selectedId/selectedDetails/classColours/layerColour`; `resultsLayerJson`, `resultDetailsJson`, `applyResultsLayerPatch`, `parseHexColor` (Task 5).
- Produces `results.open`, `results.close`, `results.reload`, `results.describe`, `results.set_layer`, `results.set_class_color` per §5.3 and §5.7:
  - `results.open`: `requireScene`; `workspace` required string; `attachAnyway` default false; outcome mapping: `Attached` → describe; `RefusedScene` → `kRefused` with the message; `SlideMoved` → `kRefused` with the message and `data.attachAnyway = true`; `NotFound` → `kNotFound`; `Failed` → `kFailed`.
  - `results.describe`: `attached`, `workspace`, `live: {state: "off"|"watching"|"unavailable", reason}`, `layers[]` via `resultsLayerJson(layers[i], i, layerView(i), layerState(i).updating, classColours(i), layerColour(i))`, `selection` null or `resultDetailsJson(*selectedId(), *selectedDetails())` (null while details are absent).
  - `results.set_layer`: `layer` an index or a name (unknown → `kNotFound`); `applyResultsLayerPatch(layerView(i), params)`; `window.setResultsLayerView(i, view)`; describe.
  - `results.set_class_color`: `class` string, `color` hex; `window.setResultsClassColour`; describe.
  - `results.close` / `results.reload`: `requireScene`; reload's returned message → `kFailed`.

- [ ] **Step 1: Implement.** **Step 2: Build, suites, install; by hand:** `results.open` with `D:/Projects/slideio/processing-results/jpk.ws` on its slide opens the Results tab; `results.describe` counts equal the tab's; `results.open` on the wrong scene answers `1002`.
- [ ] **Step 3: Commit** — `git commit -m "feat(ui): processing-results automation commands"`

---

### Task 12: Python client

**Files:**
- Create: `python/pyproject.toml`, `python/README.md`, `python/slideio_viewer/__init__.py`, `python/slideio_viewer/_transport.py`, `python/slideio_viewer/client.py`, `python/tests/conftest.py`, `python/tests/test_client.py`

**Interfaces:**
- Produces, package `slideio_viewer` (version `0.1.0`, `requires-python >= 3.10`, dependencies `["mcp>=1.2"]`, optional `test = ["pytest>=8"]`, console script `slideio-viewer-mcp = slideio_viewer.mcp_server:main` (Task 13), pytest marker `live` registered in `[tool.pytest.ini_options]`):
  - `class ViewerError(Exception)`: attributes `code: int`, `name: str`, `message: str`, `data: dict`; `str()` is `"<name>: <message>"`.
  - `@dataclass(frozen=True) class Instance: pid: int; server_name: str; application_version: str; protocol_version: int; started_at: str; path: Path`.
  - `def instance_directory() -> Path` — Windows `%LOCALAPPDATA%/SlideIO/SlideIO Viewer/automation`; macOS `~/Library/Application Support/SlideIO/SlideIO Viewer/automation`; Linux `$XDG_DATA_HOME` or `~/.local/share` + `/SlideIO/SlideIO Viewer/automation`.
  - `def process_is_alive(pid: int) -> bool` — `os.kill(pid, 0)` on POSIX (`PermissionError` counts as alive); `ctypes.windll.kernel32.OpenProcess(0x1000, False, pid)` + `GetExitCodeProcess == 259` on Windows.
  - `def list_instances(directory: Path | None = None) -> list[Instance]` — skips malformed files and dead pids, sorted by pid.
  - `class Transport(Protocol)`: `write_line(data: bytes) -> None`, `read_line(timeout: float) -> bytes` (raises `TimeoutError`), `close() -> None`.
  - `class NamedPipeTransport(Transport)` (`open(name, "r+b", buffering=0)` over `\\.\pipe\...`; reads with `os.read` into a buffer until `\n`), `class UnixSocketTransport(Transport)` (`socket.AF_UNIX`, `settimeout`). `def open_transport(server_name: str) -> Transport` picks by `os.name`.
  - `class ViewerClient`: `__init__(self, transport: Transport, timeout: float = 30.0)`; `call(self, method: str, *, timeout: float | None = None, **params) -> Any` (ids from `itertools.count(1)`, reads lines until the matching id, raises `ViewerError` from an `error` member); `catalog` property (cached `viewer.describe()["commands"]`); `describe()`; `snapshot(**params) -> tuple[bytes | None, dict]` (decodes `png`); `close()`; context manager.
  - `def connect(instance: int | None = None, *, launch: bool = False, executable: str | None = None, timeout: float = 10.0, directory: Path | None = None) -> ViewerClient` — zero instances and not `launch` → `ViewerError(code=0, name="NoViewer", ...)`; several and `instance is None` → `ViewerError(name="AmbiguousViewer")` whose message lists the pids; `launch` → `subprocess.Popen([executable or "slideio-viewer"])` then poll `list_instances` until one new pid appears or `timeout`; refuses `protocol_version != 1` with `ViewerError(name="ProtocolVersion")`.

- [ ] **Step 1: Write the failing tests** with a `FakeTransport` in `conftest.py` (a queue of scripted reply lines; records written lines):

```python
def test_call_sends_jsonrpc_and_returns_result(fake):
    fake.replies.append(b'{"jsonrpc":"2.0","id":1,"result":{"a":1}}\n')
    assert ViewerClient(fake).call("view.get") == {"a": 1}
    sent = json.loads(fake.written[0]); assert sent == {"jsonrpc": "2.0", "id": 1, "method": "view.get", "params": {}}
def test_error_becomes_viewer_error_with_name(fake):
    fake.replies.append(b'{"jsonrpc":"2.0","id":1,"error":{"code":1001,"message":"dialog","data":{"name":"Busy","reason":"modal"}}}\n')
    with pytest.raises(ViewerError) as e: ViewerClient(fake).call("view.get")
    assert e.value.name == "Busy" and e.value.code == 1001 and e.value.data["reason"] == "modal"
def test_out_of_order_replies_are_matched_by_id(fake): ...   # reply id 2 arrives before id 1
def test_snapshot_decodes_png(fake): ...                       # png base64 of b"\x89PNG" -> bytes start with b"\x89PNG"; dict has no "png"
def test_list_instances_skips_dead_and_malformed(tmp_path, monkeypatch): ...  # monkeypatch process_is_alive
def test_connect_refuses_ambiguity_and_absence(tmp_path, monkeypatch): ...    # names both pids in the message
def test_connect_refuses_other_protocol(tmp_path, monkeypatch): ...
```

- [ ] **Step 2: Run** — `cd python && python -m pip install -e .[test] && python -m pytest -q` — Expected: ImportError / failures.
- [ ] **Step 3: Implement** the package. `python/README.md`: install, `connect()`, one `call` example, the MCP one-liner (Task 13 fills it in).
- [ ] **Step 4: Run** — PASS.
- [ ] **Step 5: Commit** — `git add python && git commit -m "feat(python): slideio_viewer client and instance discovery"`

---

### Task 13: MCP server

**Files:**
- Create: `python/slideio_viewer/mcp_server.py`, `python/tests/test_mcp_server.py`

**Interfaces:**
- Consumes: `ViewerClient`, `connect`, `ViewerError` (Task 12); `mcp.server.Server`, `mcp.server.stdio.stdio_server`, `mcp.types.Tool/TextContent/ImageContent`.
- Produces:
  - `def tool_name(command: str) -> str` → `"viewer_" + command.replace(".", "_")`; `def command_name(tool: str) -> str` the inverse.
  - `def build_tools(catalog: list[dict]) -> list[Tool]` — one per command, `inputSchema` = the command's `params` schema with `additionalProperties` as given; for `view.navigate` and `view.snapshot` add property `only_if_unmoved: {type: boolean, default: false, description: ...}`; description = the catalog's description plus, for those two, one sentence on `only_if_unmoved` (§7.3).
  - `class ViewerSession`: holds the client and `last_revision: int | None`, updated from any result or `data` carrying `revision`; `async def call_tool(self, name: str, arguments: dict) -> list[TextContent | ImageContent]` — strips `only_if_unmoved` (when true and `last_revision` is set, adds `expectedRevision`); timeout 120 for `slide.open`/`results.open`, else 30; for `view.snapshot` returns `[ImageContent(type="image", data=png_base64, mimeType="image/png"), TextContent(json without png)]`; a `ViewerError` becomes `[TextContent("<name>: <message>" + json data)]` with the tool result's `isError=True`; a transport failure reconnects once via `connect()` and retries.
  - `def main(argv=None) -> int` — args `--instance PID`, `--launch`, `--executable PATH`; connects, builds the tools, serves stdio. Its first log/docstring paragraph states that snapshots may contain PHI and go to the model endpoint (§8).

- [ ] **Step 1: Tests**: `tool_name`/`command_name` round trip; `build_tools` on a two-command catalog yields names `viewer_view_get`, `viewer_view_snapshot`, the latter with `only_if_unmoved` in `inputSchema.properties`; `call_tool("viewer_view_snapshot", {})` on a session over `FakeTransport` returns an `ImageContent` with `mimeType == "image/png"` first; `only_if_unmoved=True` with `last_revision=5` sends `expectedRevision: 5`; a `Busy` error yields `isError` content naming `Busy`.
- [ ] **Step 2: Fail** — ImportError. **Step 3: Implement.** **Step 4: PASS.**
- [ ] **Step 5: Commit** — `git commit -m "feat(python): slideio-viewer-mcp server generated from the viewer catalog"`

---

### Task 14: Live end-to-end tests and CI

**Files:**
- Create: `python/tests/test_live_viewer.py`
- Modify: `.github/workflows/build-validation.yml` (a new job `python-tests` on `ubuntu-latest`: `actions/setup-python@v5` 3.x, `pip install -e python/[test]`, `python -m pytest python/tests -m "not live" -q`)

**Interfaces:** consumes the whole client; environment `SLIDEIO_VIEWER_EXE`, `SLIDEIO_VIEWER_TEST_SLIDE` (a brightfield slide, e.g. `JP2K-33003-1.svs`), optional `SLIDEIO_VIEWER_TEST_MULTISCENE`, `SLIDEIO_VIEWER_TEST_FLUORESCENCE`, `SLIDEIO_VIEWER_TEST_WORKSPACE` (a processor workspace for the test slide).

- [ ] **Step 1: Write the live tests** (`pytestmark = pytest.mark.live`; a module fixture launches the exe with `connect(launch=True, executable=...)` when `SLIDEIO_VIEWER_EXE` is set, else `pytest.skip`; terminates the process at the end), one test per manual check AU1-AU10 of §11:
  - AU1 `describe()["protocolVersion"] == 1` and the command set equals the 23 names of the §5.3 table.
  - AU2 `slide.open` returns `width > 0`; `viewer.state()["slide"]["path"]` ends with the slide's name.
  - AU3 (skip without the multiscene variable) `scene: 1` → `sceneIndex == 1`; `scene: 99` → `ViewerError.name == "NotFound"` and `sceneIndex == 0`.
  - AU4 `view.navigate(rect=...)` then `view.snapshot()` → `complete is True`, PNG header, `width <= 1500`, `rect` width within 10 % of the request's aspect-fitted width; `scale == width / rect.width`.
  - AU5 `view.fit()` then `view.snapshot(waitMs=1)` → `Timeout` with `data["width"] > 0` (or a result when it was already complete; assert on one or the other).
  - AU6 (fluorescence) `channels.set([{index: 0, visible: False}])` → `channels[0].visible is False`; `slide.describe()` agrees.
  - AU7 (fluorescence with `zSlices > 1`) `view.navigate(z=1)` → `z == 1`; `z=99` → `InvalidParams`. AU7a: `view.get()["revision"]`, then `view.navigate(center=...)`, then `view.navigate(rect=..., expectedRevision=old)` → `StaleContext`.
  - AU8 `layers.set(id="diagnostic", visible=False)` → `visible False`; restore.
  - AU9 (workspace) `results.open` → `attached True`, `layers` non-empty; `results.set_layer(layer=0, visible=False)` → `view.visible False`; `results.close()`.
  - AU10 is a manual check (needs the processor); leave it to §11.
  - Review Focus 5: a thread calls `slide.open` of the slow PIT slide (`SLIDEIO_VIEWER_TEST_SLOW_SLIDE`, skip when unset) while the main thread calls `slide.open` of the test slide on a SECOND client connection: the second raises `ViewerError` named `Busy`; the first then returns normally.
- [ ] **Step 2: Run** `python -m pytest -m live -q` against the installed viewer with the variables set — PASS (record any failing check in the spec's §11 rather than loosening the test).
- [ ] **Step 3: Run the non-live suite** to confirm the markers are registered and the live module is skipped: `python -m pytest -q -m "not live"` — PASS, live tests reported as deselected.
- [ ] **Step 4: Commit** — `git commit -m "test(python): live end-to-end checks against the installed viewer; CI runs the unit tests"`

---

### Task 15: Protocol documentation, README, CHANGELOG

**Files:**
- Create: `docs/automation-protocol.md`
- Modify: `README.md` (an "Automation" section after "File operations", pointing at the protocol document and showing the MCP configuration snippet for Claude Code: `claude mcp add slideio-viewer -- slideio-viewer-mcp`), `CHANGELOG.md` (Unreleased → Added: the endpoint, the Python client, the MCP server; Changed: Qt Network now linked), `CLAUDE.md` (one paragraph under Key Design Decisions naming the endpoint, the scripting surface rule "every command runs the user's own code path", the revision rule, and the live tests as the manual group AU)

- [ ] **Step 1: Write `docs/automation-protocol.md`**: transport and discovery (instance file keys, server names per platform), framing, the error table with names and `data` fields, the coordinate conventions of §5.3 verbatim, every command with one example request and one example response taken from a real session (run the client against the installed viewer and paste), the catalog's shape, the revision rule, security notes of §8.
- [ ] **Step 2: Check every command name in the document against `server.catalog()`** (run `python -c "from slideio_viewer import connect; print(sorted(c['name'] for c in connect().catalog))"` and diff by eye against the document's headings).
- [ ] **Step 3: Commit** — `git commit -m "docs: automation protocol reference, README, CHANGELOG, CLAUDE.md"`

---

### Task 16: Whole-branch verification and manual group AU

- [ ] **Step 1:** Clean rebuild and all four suites: `cmake --build build/build --config Release && ctest --test-dir build/build -C Release --output-on-failure` — PASS.
- [ ] **Step 2:** Install (viewer closed; compare exe timestamps), run `python -m pytest -m live -q` — PASS.
- [ ] **Step 3:** Run AU11-AU16 of the spec's §11 by hand, plus AU17 (add it to §11): `slide.open` of the slow PIT slide from the client, then File > Open of another slide by hand before it finishes; the client raises `Superseded` and the window shows the slide opened by hand. Record each result under a new "§11 results" heading in the spec, with the date and what was observed.
- [ ] **Step 4:** Commit the spec update — `git commit -m "docs: automation -- group AU results"`.
