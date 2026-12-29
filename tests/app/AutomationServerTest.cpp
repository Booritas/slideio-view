#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "slideio/viewer/app/AutomationServer.h"
#include "slideio/viewer/app/JsonRpc.h"
#include "support/CoreApplicationFixture.h"

#include <QByteArray>
#include <QEventLoop>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QList>
#include <QLocalSocket>
#include <QString>
#include <QStringList>
#include <QTimer>

#include <atomic>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>

#ifdef Q_OS_WIN
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

using slideio::viewer::app::AutomationServer;
using slideio::viewer::app::Responder;
namespace jsonrpc = slideio::viewer::app::jsonrpc;

namespace
{

constexpr int kTimeoutMs = 10000;

QString uniqueName()
{
    static int counter = 0;
    return QStringLiteral("slideio-viewer-test-%1-%2").arg(QCoreApplication::applicationPid()).arg(++counter);
}

bool connectClient(QLocalSocket& client, const AutomationServer& server)
{
    client.connectToServer(server.fullServerName());
    return client.waitForConnected(kTimeoutMs);
}

/// Everything the client receives until `lines` newlines have arrived.
QByteArray readLines(QLocalSocket& client, int lines = 1)
{
    QByteArray received;
    qsizetype seen = 0;
    waitUntil(
        [&] {
            const QByteArray chunk = client.readAll();
            seen += chunk.count('\n');
            received += chunk;
            return seen >= lines;
        },
        kTimeoutMs);
    return received;
}

QByteArray roundTrip(QLocalSocket& client, const QByteArray& line)
{
    client.write(line);
    client.flush();
    return readLines(client);
}

QJsonObject toObject(const QByteArray& line)
{
    return QJsonDocument::fromJson(line).object();
}

QByteArray request(int id, const char* method)
{
    return QByteArray(R"({"jsonrpc":"2.0","id":)") + QByteArray::number(id) + R"(,"method":")" + method + "\"}\n";
}

QJsonObject call(QLocalSocket& client, const char* method)
{
    return toObject(roundTrip(client, request(1, method)));
}

/// What a modal dialog opened by a handler does: a nested event loop, here run
/// until done() holds. False when it still does not after kTimeoutMs.
bool runNestedLoop(const std::function<bool()>& done)
{
    QEventLoop loop;
    QTimer poll;
    QObject::connect(&poll, &QTimer::timeout, &loop, [&] {
        if (done()) {
            loop.exit(1);
        }
    });
    poll.start(5);
    QTimer::singleShot(kTimeoutMs, &loop, [&] { loop.exit(0); });
    return loop.exec() == 1;
}

void answerOk(const QJsonObject&, Responder respond)
{
    respond.result(QStringLiteral("ok"));
}

} // namespace

TEST_CASE("a registered command answers over a local socket", "[AutomationServer]")
{
    coreApplication();
    AutomationServer server;
    QList<int> counts;
    QStringList received;
    QObject::connect(&server, &AutomationServer::clientCountChanged, &server, [&](int count) { counts << count; });
    QObject::connect(&server, &AutomationServer::commandReceived, &server,
                     [&](const QString& method, const QJsonObject& params) {
                         received << QStringLiteral("%1 %2").arg(method).arg(params["x"].toInt());
                     });
    server.registerCommand({"echo.ping", "replies", {}, {}}, [](const QJsonObject& params, Responder respond) {
        respond.result(QJsonObject{{"got", params["x"]}});
        respond.error(jsonrpc::kFailed, "a second answer is ignored");
    });
    CHECK_FALSE(server.isListening());
    REQUIRE(server.listen(uniqueName()));
    CHECK(server.isListening());

    QLocalSocket client;
    REQUIRE(connectClient(client, server));
    REQUIRE(waitUntil([&] { return server.clientCount() == 1; }, kTimeoutMs));

    const QByteArray ping = R"({"jsonrpc":"2.0","id":1,"method":"echo.ping","params":{"x":5}})";
    const QJsonObject reply = toObject(roundTrip(client, ping + "\n"));
    CHECK(reply["id"].toInt() == 1);
    CHECK(reply["result"].toObject()["got"].toInt() == 5);
    CHECK(received == QStringList{"echo.ping 5"});

    // The next line on the wire answers the next request, so the ignored second
    // answer above was not sent. An empty line and a CR are tolerated.
    const QJsonObject second = toObject(roundTrip(client, "\r\n\n" + ping + "\r\n"));
    CHECK(second["result"].toObject()["got"].toInt() == 5);

    client.disconnectFromServer();
    REQUIRE(waitUntil([&] { return server.clientCount() == 0; }, kTimeoutMs));
    CHECK(counts == QList<int>{1, 0});
}

TEST_CASE("a request split across writes is answered once it is complete", "[AutomationServer]")
{
    coreApplication();
    AutomationServer server;
    int calls = 0;
    server.registerCommand({"a", "", {}, {}}, [&](const QJsonObject&, Responder respond) {
        ++calls;
        respond.result(calls);
    });
    REQUIRE(server.listen(uniqueName()));
    QLocalSocket client;
    REQUIRE(connectClient(client, server));

    // The server's end of the connection: its QLocalServer, and so the server,
    // parents it. Watched with a slot connected after the server's own, so when
    // ours runs the server has already read what arrived.
    REQUIRE(waitUntil([&] { return server.clientCount() == 1; }, kTimeoutMs));
    const QList<QLocalSocket*> serverSockets = server.findChildren<QLocalSocket*>();
    REQUIRE(serverSockets.size() == 1);
    QLocalSocket* serverSide = serverSockets.first();
    int reads = 0;
    QObject::connect(serverSide, &QLocalSocket::readyRead, &server, [&] { ++reads; });

    // Half a line, and wait until the server has READ it, not merely until the
    // client has sent it: only then is the second half certain to arrive in a
    // read of its own.
    const QByteArray line = request(1, "a");
    client.write(line.left(10));
    client.flush();
    REQUIRE(waitUntil([&] { return reads >= 1 && serverSide->bytesAvailable() == 0; }, kTimeoutMs));
    waitUntil([] { return false; }, 50); // let the drain the read posted run
    CHECK(calls == 0);
    const int readsBeforeRest = reads;

    CHECK(toObject(roundTrip(client, line.mid(10)))["result"].toInt() == 1);
    CHECK(reads > readsBeforeRest); // the rest came in a later read
    CHECK(calls == 1);
}

TEST_CASE("unknown method, parse failure, busy and exempt", "[AutomationServer]")
{
    coreApplication();
    AutomationServer server;
    server.registerCommand({"a", "", {}, {}}, answerOk);
    server.registerCommand({"viewer.state", "", {}, {}}, answerOk);
    REQUIRE(server.listen(uniqueName()));
    QLocalSocket client;
    REQUIRE(connectClient(client, server));

    const QJsonObject unknown = call(client, "nope")["error"].toObject();
    CHECK(unknown["code"].toInt() == jsonrpc::kMethodNotFound);
    CHECK(unknown["data"].toObject()["detail"].toString() == "nope");
    CHECK(unknown["data"].toObject()["name"].toString() == "MethodNotFound");

    const QJsonObject bad = toObject(roundTrip(client, "{bad\n"));
    CHECK(bad["error"].toObject()["code"].toInt() == jsonrpc::kParseError);
    CHECK(bad["id"].isNull());

    std::optional<QString> reason = QStringLiteral("modal");
    server.setBusyCheck([&] { return reason; });
    server.setBusyExempt({"viewer.state"});
    const QJsonObject busy = call(client, "a")["error"].toObject();
    CHECK(busy["code"].toInt() == jsonrpc::kBusy);
    CHECK(busy["data"].toObject()["reason"].toString() == "modal");
    CHECK(call(client, "viewer.state")["result"].toString() == "ok");

    reason.reset();
    CHECK(call(client, "a")["result"].toString() == "ok");
}

TEST_CASE("two pipelined requests are answered, order free", "[AutomationServer]")
{
    coreApplication();
    AutomationServer server;
    std::optional<Responder> deferred;
    server.registerCommand({"later", "", {}, {}}, [&](const QJsonObject&, Responder respond) { deferred = respond; });
    server.registerCommand({"now", "", {}, {}}, [&](const QJsonObject&, Responder respond) {
        respond.result(QStringLiteral("now"));
        deferred->result(QStringLiteral("later"));
    });
    REQUIRE(server.listen(uniqueName()));
    QLocalSocket client;
    REQUIRE(connectClient(client, server));

    client.write(request(1, "later") + request(2, "now"));
    const QList<QByteArray> lines = readLines(client, 2).split('\n');
    REQUIRE(lines.size() == 3); // two terminated lines, then nothing
    QJsonObject byId;
    for (const QByteArray& line : lines.first(2)) {
        const QJsonObject reply = toObject(line);
        byId.insert(QString::number(reply["id"].toInt()), reply["result"]);
    }
    CHECK(byId["1"].toString() == "later");
    CHECK(byId["2"].toString() == "now");
}

TEST_CASE("a notification is handled without a reply", "[AutomationServer]")
{
    coreApplication();
    AutomationServer server;
    int calls = 0;
    server.registerCommand({"a", "", {}, {}}, [&](const QJsonObject& params, Responder respond) {
        ++calls;
        answerOk(params, respond);
    });
    REQUIRE(server.listen(uniqueName()));
    QLocalSocket client;
    REQUIRE(connectClient(client, server));

    // Neither a handled notification nor an unknown one may put a line ahead of
    // the reply to the request that follows them.
    const QByteArray reply = roundTrip(client, R"({"jsonrpc":"2.0","method":"a"})"
                                               "\n"
                                               R"({"jsonrpc":"2.0","method":"nope"})"
                                               "\n" +
                                                   request(7, "a"));
    CHECK(reply.count('\n') == 1);
    CHECK(toObject(reply)["id"].toInt() == 7);
    CHECK(calls == 2);
}

TEST_CASE("a deferred responder after the socket closed is dropped without crashing", "[AutomationServer]")
{
    coreApplication();
    AutomationServer server;
    std::optional<Responder> stored;
    server.registerCommand({"slow", "", {}, {}}, [&](const QJsonObject&, Responder respond) { stored = respond; });
    REQUIRE(server.listen(uniqueName()));
    QLocalSocket client;
    REQUIRE(connectClient(client, server));
    client.write(request(1, "slow"));
    REQUIRE(waitUntil([&] { return stored.has_value(); }, kTimeoutMs));
    CHECK_FALSE(stored->answered());

    client.disconnectFromServer();
    REQUIRE(waitUntil([&] { return server.clientCount() == 0; }, kTimeoutMs));
    stored->result(1);
    CHECK(stored->answered());
    CHECK(server.clientCount() == 0);
}

TEST_CASE("a line over the limit closes the connection", "[AutomationServer]")
{
    coreApplication();
    AutomationServer server;
    REQUIRE(server.listen(uniqueName()));
    QLocalSocket client;
    REQUIRE(connectClient(client, server));
    REQUIRE(waitUntil([&] { return server.clientCount() == 1; }, kTimeoutMs));

    // Refused with its newline too, not only while the line is still growing.
    const char* tail = GENERATE("a", "a\n");
    const QByteArray chunk(1024 * 1024, 'a');
    for (qint64 written = 0; written < AutomationServer::kMaxLineBytes; written += chunk.size()) {
        client.write(chunk);
    }
    client.write(tail);
    CHECK(waitUntil([&] { return server.clientCount() == 0; }, kTimeoutMs));
    CHECK(waitUntil([&] { return client.state() == QLocalSocket::UnconnectedState; }, kTimeoutMs));
    CHECK(client.readAll().isEmpty());
    CHECK(server.isListening());
}

TEST_CASE("a terminated line over the limit is not run", "[AutomationServer]")
{
    coreApplication();
    AutomationServer server;
    int calls = 0;
    server.registerCommand({"a", "", {}, {}}, [&](const QJsonObject& params, Responder respond) {
        ++calls;
        answerOk(params, respond);
    });
    REQUIRE(server.listen(uniqueName()));
    QLocalSocket client;
    REQUIRE(connectClient(client, server));

    // A valid request, padded with spaces. At the limit it is answered; one
    // byte longer it closes the connection, although its newline has arrived.
    const QByteArray line = request(1, "a").trimmed();
    const auto padded = [&line](qint64 length) { return line + QByteArray(length - line.size(), ' ') + '\n'; };
    CHECK(toObject(roundTrip(client, padded(AutomationServer::kMaxLineBytes)))["result"].toString() == "ok");
    CHECK(calls == 1);

    client.write(padded(AutomationServer::kMaxLineBytes + 1));
    CHECK(waitUntil([&] { return server.clientCount() == 0; }, kTimeoutMs));
    CHECK(waitUntil([&] { return client.state() == QLocalSocket::UnconnectedState; }, kTimeoutMs));
    CHECK(client.readAll().isEmpty());
    CHECK(calls == 1);
}

TEST_CASE("a parameter the schema forbids is refused by its path", "[AutomationServer]")
{
    coreApplication();
    AutomationServer server;
    int calls = 0;
    const auto handler = [&](const QJsonObject& params, Responder respond) {
        ++calls;
        answerOk(params, respond);
    };
    const QJsonObject closed = QJsonDocument::fromJson(R"({"type":"object","additionalProperties":false,"properties":{
        "z":{"type":"integer"},
        "free":{"type":"object"},
        "center":{"type":"object","additionalProperties":false,"properties":{"x":{},"y":{}}},
        "channels":{"type":"array","items":{"type":"object","additionalProperties":false,"properties":{
            "index":{"type":"integer"},"color":{"type":"string"},
            "range":{"type":["object","string"],"additionalProperties":false,"properties":{"min":{},"max":{}}}}}}}})")
                                   .object();
    REQUIRE_FALSE(closed.isEmpty());
    QJsonObject open = closed;
    open.remove("additionalProperties");
    server.registerCommand({"closed", "", closed, {}}, handler);
    server.registerCommand({"none", "", QJsonObject{{"type", "object"}, {"additionalProperties", false}}, {}},
                           handler);
    server.registerCommand({"open", "", open, {}}, handler);
    server.registerCommand({"schemaless", "", {}, {}}, handler);
    REQUIRE(server.listen(uniqueName()));
    QLocalSocket client;
    REQUIRE(connectClient(client, server));
    const auto send = [&](const char* method, const char* params) {
        return toObject(roundTrip(client, QByteArray(R"({"jsonrpc":"2.0","id":1,"method":")") + method
                                              + R"(","params":)" + params + "}\n"));
    };

    const QList<QStringList> refused = {
        {"closed", R"({"z":1,"centre":{"x":1,"y":1}})", "centre"},
        {"closed", R"({"center":{"x":1,"y":1,"w":2}})", "center.w"},
        {"closed", R"({"channels":[{"index":0,"colour":"#ff0000"}]})", "channels[0].colour"},
        {"closed", R"({"channels":[{"index":0},{"index":1,"range":{"min":0,"mx":1}}]})", "channels[1].range.mx"},
        {"none", R"({"a":1})", "a"},
        {"open", R"({"extra":1,"center":{"w":2}})", "center.w"},
    };
    for (const QStringList& each : refused) {
        INFO(each[1].toStdString());
        const QJsonObject error =
            send(each[0].toUtf8().constData(), each[1].toUtf8().constData())["error"].toObject();
        CHECK(error["code"].toInt() == jsonrpc::kInvalidParams);
        CHECK(error["data"].toObject()["detail"].toString() == each[2]);
        CHECK(error["message"].toString().contains(each[2]));
    }
    CHECK(calls == 0);

    const QList<QStringList> accepted = {
        {"closed", R"({"z":1,"center":{"x":1,"y":1},"channels":[{"index":0,"range":{"min":0,"max":1}}]})"},
        {"closed", R"({"channels":[{"index":0,"range":"auto"}],"free":{"anything":{"goes":1}}})"},
        // The wrong type is the handler's to refuse, in its own words.
        {"closed", R"({"channels":5,"center":[1]})"},
        {"none", "{}"},
        {"open", R"({"extra":{"deep":1}})"},
        {"schemaless", R"({"extra":1})"},
    };
    for (const QStringList& each : accepted) {
        INFO(each[1].toStdString());
        CHECK(send(each[0].toUtf8().constData(), each[1].toUtf8().constData())["result"].toString() == "ok");
    }
    CHECK(calls == accepted.size());
}

#ifdef Q_OS_WIN
TEST_CASE("a client that reaches the pipe over the network is dropped", "[AutomationServer]")
{
    coreApplication();
    AutomationServer server;
    int calls = 0;
    QStringList refusals;
    server.registerCommand({"a", "", {}, {}}, [&](const QJsonObject& params, Responder respond) {
        ++calls;
        answerOk(params, respond);
    });
    QObject::connect(&server, &AutomationServer::clientRefused, &server,
                     [&](const QString& reason) { refusals << reason; });
    const QString name = uniqueName();
    REQUIRE(server.listen(name));

    // The loopback address goes through SMB, as another computer would. On a
    // thread of its own, because these calls block until this one serves them.
    const std::wstring remote = (QStringLiteral(R"(\\127.0.0.1\pipe\)") + name).toStdWString();
    const QByteArray line = request(1, "a");
    DWORD openError = 0;
    DWORD available = 0;
    bool dropped = false;
    std::atomic<bool> finished = false;
    std::thread client([&] {
        const HANDLE pipe =
            CreateFileW(remote.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (pipe == INVALID_HANDLE_VALUE) {
            openError = GetLastError();
        } else {
            DWORD written = 0;
            (void)WriteFile(pipe, line.constData(), static_cast<DWORD>(line.size()), &written, nullptr);
            // Peeked, never read: a read would block for good on a server that
            // kept the connection.
            for (int waited = 0; waited < kTimeoutMs && !dropped && available == 0; waited += 10) {
                dropped = !PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr);
                Sleep(10);
            }
            CloseHandle(pipe);
        }
        finished = true;
    });
    const bool ended = waitUntil([&] { return finished.load(); }, 3 * kTimeoutMs);
    if (!ended) {
        server.close(); // breaks whatever the thread is waiting for
    }
    client.join();
    REQUIRE(ended);
    if (openError != 0) {
        SKIP("this computer serves no named pipes over SMB, error " << openError);
    }
    CHECK(dropped);
    CHECK(available == 0);
    CHECK(refusals.size() == 1);
    CHECK(calls == 0);
    CHECK(server.clientCount() == 0);

    QLocalSocket local;
    REQUIRE(connectClient(local, server));
    CHECK(call(local, "a")["result"].toString() == "ok");
    CHECK(refusals.size() == 1);
}
#endif

TEST_CASE("a 4 MiB result arrives as one line", "[AutomationServer]")
{
    coreApplication();
    AutomationServer server;
    const QString big(4 * 1024 * 1024, QLatin1Char('x'));
    server.registerCommand({"big", "", {}, {}}, [&](const QJsonObject&, Responder respond) { respond.result(big); });
    REQUIRE(server.listen(uniqueName()));
    QLocalSocket client;
    REQUIRE(connectClient(client, server));

    const QByteArray reply = roundTrip(client, request(1, "big"));
    REQUIRE(reply.endsWith('\n'));
    CHECK(reply.count('\n') == 1);
    // Compared outside CHECK, which would print both strings on a failure.
    const bool same = toObject(reply)["result"].toString() == big;
    CHECK(same);
}

TEST_CASE("the catalog lists commands sorted with their schemas", "[AutomationServer]")
{
    coreApplication();
    AutomationServer server;
    server.registerCommand({"b.x", "first", {}, {}}, answerOk);
    server.registerCommand({"a.y", "throws", QJsonObject{{"type", "object"}}, QJsonObject{{"type", "string"}}},
                           [](const QJsonObject&, Responder) { throw std::runtime_error("boom"); });
    server.registerCommand({"b.x", "second", {}, {}}, answerOk);

    const QJsonArray catalog = server.catalog();
    REQUIRE(catalog.size() == 2);
    const QJsonObject first = catalog[0].toObject();
    CHECK(first["name"].toString() == "a.y");
    CHECK(first["description"].toString() == "throws");
    CHECK(first["params"].toObject()["type"].toString() == "object");
    CHECK(first["result"].toObject()["type"].toString() == "string");
    CHECK(catalog[1].toObject()["name"].toString() == "b.x");
    CHECK(catalog[1].toObject()["description"].toString() == "second");

    REQUIRE(server.listen(uniqueName()));
    QLocalSocket client;
    REQUIRE(connectClient(client, server));
    const QJsonObject error = call(client, "a.y")["error"].toObject();
    CHECK(error["code"].toInt() == jsonrpc::kFailed);
    CHECK(error["message"].toString() == "boom");

    server.registerCommand({"odd", "", {}, {}}, [](const QJsonObject&, Responder) { throw 42; });
    CHECK(call(client, "odd")["error"].toObject()["code"].toInt() == jsonrpc::kFailed);
}

TEST_CASE("disconnectClients drops every client and keeps listening", "[AutomationServer]")
{
    coreApplication();
    AutomationServer server;
    server.registerCommand({"a", "", {}, {}}, answerOk);
    REQUIRE(server.listen(uniqueName()));
    QLocalSocket one;
    QLocalSocket two;
    REQUIRE(connectClient(one, server));
    REQUIRE(connectClient(two, server));
    REQUIRE(waitUntil([&] { return server.clientCount() == 2; }, kTimeoutMs));

    server.disconnectClients();
    CHECK(server.clientCount() == 0);
    CHECK(server.isListening());
    CHECK(waitUntil(
        [&] {
            return one.state() == QLocalSocket::UnconnectedState && two.state() == QLocalSocket::UnconnectedState;
        },
        kTimeoutMs));

    QLocalSocket three;
    REQUIRE(connectClient(three, server));
    CHECK(call(three, "a")["result"].toString() == "ok");
    CHECK(server.clientCount() == 1);

    server.close();
    CHECK_FALSE(server.isListening());
    CHECK(server.clientCount() == 0);
}

TEST_CASE("a handler may drop the connection it is answering", "[AutomationServer]")
{
    coreApplication();
    AutomationServer server;
    int calls = 0;
    server.registerCommand({"drop", "", {}, {}}, [&](const QJsonObject& params, Responder respond) {
        ++calls;
        answerOk(params, respond);
        server.disconnectClients();
    });
    REQUIRE(server.listen(uniqueName()));
    QLocalSocket client;
    REQUIRE(connectClient(client, server));

    // The answer written before the drop still arrives; the second request, in
    // the buffer of a connection that is gone, is not run.
    const QByteArray reply = roundTrip(client, request(1, "drop") + request(2, "drop"));
    CHECK(toObject(reply)["id"].toInt() == 1);
    CHECK(waitUntil([&] { return client.state() == QLocalSocket::UnconnectedState; }, kTimeoutMs));
    CHECK(calls == 1);
}

TEST_CASE("a request is answered while an earlier handler runs a nested event loop", "[AutomationServer]")
{
    coreApplication();
    // The second request either follows the first in one write, or is sent once
    // the first one's handler is already inside its loop.
    const bool pipelined = GENERATE(true, false);
    AutomationServer server;
    QLocalSocket client;
    QByteArray received;
    bool answeredInside = false;
    server.registerCommand({"modal", "", {}, {}}, [&](const QJsonObject& params, Responder respond) {
        if (!pipelined) {
            client.write(request(2, "state"));
        }
        answeredInside = runNestedLoop([&] {
            received += client.readAll();
            return received.endsWith('\n');
        });
        answerOk(params, respond);
    });
    server.registerCommand({"state", "", {}, {}}, answerOk);
    REQUIRE(server.listen(uniqueName()));
    REQUIRE(connectClient(client, server));

    client.write(pipelined ? request(1, "modal") + request(2, "state") : request(1, "modal"));
    const QByteArray last = readLines(client);
    CHECK(answeredInside);
    CHECK(toObject(received)["id"].toInt() == 2);
    CHECK(toObject(last)["id"].toInt() == 1);
}

TEST_CASE("a client may disconnect while its handler runs a nested event loop", "[AutomationServer]")
{
    coreApplication();
    AutomationServer server;
    QLocalSocket client;
    bool finished = false;
    bool socketDeleted = false;
    server.registerCommand({"modal", "", {}, {}}, [&](const QJsonObject& params, Responder respond) {
        client.disconnectFromServer();
        socketDeleted = runNestedLoop([&] { return server.findChildren<QLocalSocket*>().isEmpty(); });
        answerOk(params, respond);
        finished = true;
    });
    REQUIRE(server.listen(uniqueName()));
    REQUIRE(connectClient(client, server));
    client.write(request(1, "modal"));
    REQUIRE(waitUntil([&] { return finished; }, 2 * kTimeoutMs));
    CHECK(socketDeleted);
    CHECK(server.clientCount() == 0);
}

TEST_CASE("every request of a client that writes and closes is run", "[AutomationServer]")
{
    coreApplication();
    AutomationServer server;
    int calls = 0;
    server.registerCommand({"a", "", {}, {}}, [&](const QJsonObject& params, Responder respond) {
        ++calls;
        answerOk(params, respond);
    });
    REQUIRE(server.listen(uniqueName()));
    QLocalSocket client;
    REQUIRE(connectClient(client, server));
    REQUIRE(waitUntil([&] { return server.clientCount() == 1; }, kTimeoutMs));
    client.write(request(1, "a") + request(2, "a") + request(3, "a"));
    client.disconnectFromServer(); // closes once the bytes are written
    REQUIRE(waitUntil([&] { return server.clientCount() == 0; }, kTimeoutMs));
    CHECK(calls == 3);
}
