#pragma once

#include "slideio/viewer/app/JsonRpc.h"

#include <QByteArray>
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QMap>
#include <QObject>
#include <QString>
#include <QStringList>

#include <functional>
#include <memory>
#include <optional>
#include <vector>

class QLocalServer;
class QLocalSocket;

namespace slideio::viewer::app
{

/// Answers one request, now or later. Copies share one state: the first answer
/// is sent and later ones are ignored. An answer to a notification, or to a
/// connection that has closed since, is dropped silently.
class Responder
{
public:
    void result(const QJsonValue& value);
    void error(int code, const QString& message, QJsonObject data = {});
    void error(const jsonrpc::CommandError& failure);
    bool answered() const;

private:
    friend class AutomationServer;
    struct State;

    explicit Responder(std::shared_ptr<State> state);
    /// Marks the request answered. True when the caller has a reply to send.
    bool claim();

    std::shared_ptr<State> m_state;
};

struct CommandSpec
{
    QString name;
    QString description;
    QJsonObject paramsSchema;
    QJsonObject resultSchema;
};

using Handler = std::function<void(const QJsonObject& params, Responder respond)>;

/// The path of the first key in `value` that `schema` does not name and forbids
/// by `additionalProperties: false`, such as "channels[0].colour"; the check
/// every request passes before its handler runs. `path` is where `value` is.
/// Objects are followed only where the schema names their keys; nested arrays are
/// followed as deep as the value goes, also where `items` is missing or empty.
[[nodiscard]] std::optional<QString> unknownParameter(const QJsonObject& schema, const QJsonValue& value,
                                                      const QString& path = {});

/// The automation endpoint: newline-delimited JSON-RPC 2.0 over a local socket
/// only this user can open, dispatched to registered commands on the thread the
/// server lives in.
///
/// ACCESS-CONTROL CODE: a change to how connections are accepted needs Security
/// review. UserAccessOption limits the endpoint to this user, not to this
/// computer: Qt 6.7.3 creates the Windows pipe without
/// PIPE_REJECT_REMOTE_CLIENTS, so the same account could reach it from another
/// machine over SMB (\\host\pipe\...). Every accepted Windows connection is
/// therefore asked where its client runs, and is kept only when Windows answers
/// that it is local. Any other answer, a failure to answer included, drops it
/// without a reply.
class AutomationServer : public QObject
{
    Q_OBJECT

public:
    /// A connection sending a longer line is closed.
    static constexpr qint64 kMaxLineBytes = 16LL * 1024 * 1024;

    explicit AutomationServer(QObject* parent = nullptr);
    /// Closes everything without emitting clientCountChanged.
    ~AutomationServer() override;

    /// Removes a stale socket of that name first. False, with a logged warning,
    /// when the name cannot be listened on or the server already listens.
    bool listen(const QString& serverName);
    /// Stops listening and closes every connection.
    void close();
    bool isListening() const;
    QString fullServerName() const;

    /// Replaces an earlier registration of the same name. Where the parameter
    /// schema says `additionalProperties: false`, at any depth of its
    /// `properties` and `items`, a request with a key it does not name is
    /// answered kInvalidParams and the handler does not run.
    void registerCommand(CommandSpec spec, Handler handler);
    /// One {name, description, params, result} per command, sorted by name.
    QJsonArray catalog() const;

    /// While check() returns a reason, every command not exempt is answered
    /// kBusy with that reason in data.reason.
    void setBusyCheck(std::function<std::optional<QString>()> check);
    void setBusyExempt(QStringList names);

    int clientCount() const;
    /// Closes every connection and keeps listening. Answers already given are
    /// still delivered.
    void disconnectClients();

signals:
    void clientCountChanged(int count);
    /// Emitted for every well-formed request, before it is dispatched.
    void commandReceived(const QString& method, const QJsonObject& params);
    /// A connection was dropped unserved, not being known to be local. The
    /// reason may hold a computer name the client's side chose.
    void clientRefused(const QString& reason);

private:
    struct Connection
    {
        QLocalSocket* socket;
        QByteArray buffer;
        bool drainPending = false;
    };
    struct Command
    {
        CommandSpec spec;
        Handler handler;
    };

    void acceptConnections();
    /// Buffers what has arrived and schedules a drain. Handlers never run inside
    /// a socket signal: readyRead is not emitted recursively, so a handler with
    /// a nested event loop would leave its own connection unread.
    void receive(QLocalSocket* socket);
    void scheduleDrain(Connection& connection);
    /// Handles one buffered line and schedules the next drain before doing so.
    void drain(QLocalSocket* socket);
    void handleLine(QLocalSocket* socket, const QByteArray& line);
    void dispatch(const jsonrpc::Request& request, Responder respond);
    /// Null once the connection is gone.
    Connection* findConnection(const QLocalSocket* socket);
    void dropConnection(QLocalSocket* socket);

    QLocalServer* m_server;
    std::vector<Connection> m_connections;
    QMap<QString, Command> m_commands;
    std::function<std::optional<QString>()> m_busyCheck;
    QStringList m_busyExempt;
};

} // namespace slideio::viewer::app
