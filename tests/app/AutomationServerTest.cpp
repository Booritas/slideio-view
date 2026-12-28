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

#include <functional>
#include <optional>
#include <stdexcept>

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

    const QByteArray line = request(1, "a");
    client.write(line.left(10));
    REQUIRE(waitUntil([&] { return client.bytesToWrite() == 0 && server.clientCount() == 1; }, kTimeoutMs));
    CHECK(calls == 0);
    CHECK(toObject(roundTrip(client, line.mid(10)))["result"].toInt() == 1);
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
