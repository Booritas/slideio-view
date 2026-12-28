#include "slideio/viewer/app/AutomationServer.h"

#include <QLocalServer>
#include <QLocalSocket>
#include <QPointer>
#include <QtLogging>

#include <algorithm>
#include <exception>
#include <utility>
#include <variant>

#ifdef Q_OS_WIN
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace slideio::viewer::app
{

namespace
{

/// Closes a socket the server no longer tracks and deletes it once it has
/// closed. Not at once: an answer still being written is delivered first.
void closeAndDelete(QLocalSocket* socket)
{
    QObject::connect(socket, &QLocalSocket::disconnected, socket, &QObject::deleteLater);
    socket->disconnectFromServer();
    if (socket->state() == QLocalSocket::UnconnectedState) {
        socket->deleteLater();
    }
}

/// Why the client on `socket` must not be served, if it must not: it is not
/// known to run on this computer. Access-control code; see AutomationServer.
std::optional<QString> peerRefusal(const QLocalSocket& socket)
{
#ifdef Q_OS_WIN
    const auto pipe = reinterpret_cast<HANDLE>(socket.socketDescriptor());
    wchar_t computer[256] = {};
    if (GetNamedPipeClientComputerNameW(pipe, computer, sizeof(computer)) != 0) {
        return QStringLiteral("it came over the network, from %1").arg(QString::fromWCharArray(computer));
    }
    // The call fails with this one error for a local client. After any other
    // failure nothing is known about the client, so it is refused as well.
    const DWORD error = GetLastError();
    if (error != ERROR_PIPE_LOCAL) {
        return QStringLiteral("whether it is local could not be determined (error %1)").arg(error);
    }
#else
    Q_UNUSED(socket); // a Unix domain socket has no remote clients
#endif
    return std::nullopt;
}

/// The path of the first key in `value` that `schema` does not name and forbids
/// by `additionalProperties: false`, such as "channels[0].colour". Descends no
/// deeper than the schema does.
std::optional<QString> unknownParameter(const QJsonObject& schema, const QJsonValue& value, const QString& path)
{
    if (value.isObject()) {
        const QJsonObject properties = schema.value(QLatin1String("properties")).toObject();
        const bool closed = !schema.value(QLatin1String("additionalProperties")).toBool(true);
        const QJsonObject object = value.toObject();
        for (auto it = object.begin(); it != object.end(); ++it) {
            const QString key = path.isEmpty() ? it.key() : path + QLatin1Char('.') + it.key();
            const auto property = properties.constFind(it.key());
            if (property == properties.constEnd()) {
                if (closed) {
                    return key;
                }
                continue;
            }
            if (auto unknown = unknownParameter(property->toObject(), it.value(), key)) {
                return unknown;
            }
        }
    } else if (value.isArray()) {
        const QJsonObject items = schema.value(QLatin1String("items")).toObject();
        const QJsonArray array = value.toArray();
        for (qsizetype i = 0; i < array.size(); ++i) {
            if (auto unknown = unknownParameter(items, array.at(i), QStringLiteral("%1[%2]").arg(path).arg(i))) {
                return unknown;
            }
        }
    }
    return std::nullopt;
}

} // namespace

struct Responder::State
{
    QPointer<QLocalSocket> socket;
    QJsonValue id;
    bool notification = false;
    bool answered = false;

    void send(const QByteArray& message)
    {
        socket->write(message);
        socket->flush();
    }
};

Responder::Responder(std::shared_ptr<State> state)
    : m_state(std::move(state))
{
}

bool Responder::claim()
{
    if (m_state->answered) {
        return false;
    }
    m_state->answered = true;
    return !m_state->notification && m_state->socket && m_state->socket->state() == QLocalSocket::ConnectedState;
}

void Responder::result(const QJsonValue& value)
{
    if (claim()) {
        m_state->send(jsonrpc::resultMessage(m_state->id, value));
    }
}

void Responder::error(int code, const QString& message, QJsonObject data)
{
    if (claim()) {
        m_state->send(jsonrpc::errorMessage(m_state->id, code, message, std::move(data)));
    }
}

void Responder::error(const jsonrpc::CommandError& failure)
{
    error(failure.code, failure.message, failure.data);
}

bool Responder::answered() const
{
    return m_state->answered;
}

AutomationServer::AutomationServer(QObject* parent)
    : QObject(parent)
    , m_server(new QLocalServer(this))
{
    connect(m_server, &QLocalServer::newConnection, this, &AutomationServer::acceptConnections);
}

AutomationServer::~AutomationServer()
{
    // A receiver must not be told about a server that is half destroyed.
    blockSignals(true);
    close();
}

bool AutomationServer::listen(const QString& serverName)
{
    if (isListening()) {
        // Checked before removeServer(), which would take our own socket away.
        qWarning("Automation: already listening on %s", qUtf8Printable(fullServerName()));
        return false;
    }
    QLocalServer::removeServer(serverName);
    m_server->setSocketOptions(QLocalServer::UserAccessOption);
    if (!m_server->listen(serverName)) {
        qWarning("Automation: cannot listen on %s: %s", qUtf8Printable(serverName),
                 qUtf8Printable(m_server->errorString()));
        return false;
    }
    return true;
}

void AutomationServer::close()
{
    m_server->close();
    disconnectClients();
}

bool AutomationServer::isListening() const
{
    return m_server->isListening();
}

QString AutomationServer::fullServerName() const
{
    return m_server->fullServerName();
}

void AutomationServer::registerCommand(CommandSpec spec, Handler handler)
{
    const QString name = spec.name;
    m_commands.insert(name, Command{std::move(spec), std::move(handler)});
}

QJsonArray AutomationServer::catalog() const
{
    QJsonArray commands;
    for (const Command& command : m_commands) { // QMap iterates in key order
        commands.append(QJsonObject{{QStringLiteral("name"), command.spec.name},
                                    {QStringLiteral("description"), command.spec.description},
                                    {QStringLiteral("params"), command.spec.paramsSchema},
                                    {QStringLiteral("result"), command.spec.resultSchema}});
    }
    return commands;
}

void AutomationServer::setBusyCheck(std::function<std::optional<QString>()> check)
{
    m_busyCheck = std::move(check);
}

void AutomationServer::setBusyExempt(QStringList names)
{
    m_busyExempt = std::move(names);
}

int AutomationServer::clientCount() const
{
    return static_cast<int>(m_connections.size());
}

void AutomationServer::disconnectClients()
{
    if (m_connections.empty()) {
        return;
    }
    const std::vector<Connection> dropped = std::exchange(m_connections, {});
    for (const Connection& connection : dropped) {
        connection.socket->disconnect(this);
        closeAndDelete(connection.socket);
    }
    emit clientCountChanged(clientCount());
}

void AutomationServer::acceptConnections()
{
    while (QLocalSocket* socket = m_server->nextPendingConnection()) {
        if (const std::optional<QString> reason = peerRefusal(*socket)) {
            socket->abort(); // at once: the deletion waits for the event loop
            socket->deleteLater();
            emit clientRefused(*reason);
            continue;
        }
        m_connections.push_back(Connection{socket, {}, false});
        connect(socket, &QLocalSocket::readyRead, this, [this, socket] { receive(socket); });
        // The drain drops the connection once the requests it left are handled.
        connect(socket, &QLocalSocket::disconnected, this, [this, socket] { receive(socket); });
        emit clientCountChanged(clientCount());
    }
}

void AutomationServer::receive(QLocalSocket* socket)
{
    Connection* connection = findConnection(socket);
    if (!connection) {
        return;
    }
    if (socket->bytesAvailable() > 0) {
        connection->buffer += socket->readAll();
    }
    scheduleDrain(*connection);
}

void AutomationServer::scheduleDrain(Connection& connection)
{
    if (connection.drainPending) {
        return;
    }
    connection.drainPending = true;
    // Posted to the server, not to the socket, which may be deleted while a
    // handler this drain called is still running.
    QMetaObject::invokeMethod(
        this, [this, socket = connection.socket] { drain(socket); }, Qt::QueuedConnection);
}

void AutomationServer::drain(QLocalSocket* socket)
{
    Connection* connection = findConnection(socket);
    if (!connection) {
        return;
    }
    connection->drainPending = false;

    const qsizetype end = connection->buffer.indexOf('\n');
    const qsizetype length = end < 0 ? connection->buffer.size() : end;
    if (length > kMaxLineBytes) {
        qWarning("Automation: a client sent a line over %lld bytes; closing its connection",
                 static_cast<long long>(kMaxLineBytes));
        dropConnection(socket);
        return;
    }
    if (end < 0) {
        if (socket->state() == QLocalSocket::UnconnectedState) {
            dropConnection(socket);
        }
        return;
    }
    QByteArray line = connection->buffer.first(end);
    connection->buffer.remove(0, end + 1);
    if (line.endsWith('\r')) {
        line.chop(1);
    }
    // Before the handler runs, so that the lines after this one are served from
    // a nested event loop it may start. Nothing may touch the connection or the
    // socket after handleLine(): either can be gone by then.
    scheduleDrain(*connection);
    if (!line.isEmpty()) {
        handleLine(socket, line);
    }
}

void AutomationServer::handleLine(QLocalSocket* socket, const QByteArray& line)
{
    auto state = std::make_shared<Responder::State>();
    state->socket = socket;
    Responder respond(state);

    const std::variant<jsonrpc::Request, jsonrpc::ParseFailure> parsed = jsonrpc::parseRequestLine(line);
    if (const auto* failure = std::get_if<jsonrpc::ParseFailure>(&parsed)) {
        state->id = failure->id;
        respond.error(failure->code, failure->message);
        return;
    }
    const auto& request = std::get<jsonrpc::Request>(parsed);
    state->id = request.id;
    state->notification = request.isNotification();
    dispatch(request, respond);
}

void AutomationServer::dispatch(const jsonrpc::Request& request, Responder respond)
{
    emit commandReceived(request.method, request.params);

    const auto found = m_commands.constFind(request.method);
    if (found == m_commands.constEnd()) {
        respond.error(jsonrpc::kMethodNotFound, QStringLiteral("Unknown method"),
                      {{QStringLiteral("detail"), request.method}});
        return;
    }
    // Copies: the handler may register commands, its own name included.
    const Handler handler = found->handler;
    const QJsonObject schema = found->spec.paramsSchema;

    if (m_busyCheck && !m_busyExempt.contains(request.method)) {
        if (const std::optional<QString> reason = m_busyCheck()) {
            respond.error(jsonrpc::kBusy, QStringLiteral("The viewer is busy"), {{QStringLiteral("reason"), *reason}});
            return;
        }
    }
    // Refused rather than ignored: a misspelt parameter would otherwise be
    // answered as a success that did not do what the client asked.
    if (const std::optional<QString> unknown = unknownParameter(schema, request.params, QString())) {
        respond.error(jsonrpc::kInvalidParams, QStringLiteral("Unknown parameter %1").arg(*unknown),
                      {{QStringLiteral("detail"), *unknown}});
        return;
    }
    try {
        handler(request.params, respond);
    } catch (const std::exception& failure) {
        respond.error(jsonrpc::kFailed, QString::fromUtf8(failure.what()));
    } catch (...) {
        respond.error(jsonrpc::kFailed, QStringLiteral("The command failed with an unknown error"));
    }
}

AutomationServer::Connection* AutomationServer::findConnection(const QLocalSocket* socket)
{
    const auto found = std::find_if(m_connections.begin(), m_connections.end(),
                                    [socket](const Connection& connection) { return connection.socket == socket; });
    return found == m_connections.end() ? nullptr : &*found;
}

void AutomationServer::dropConnection(QLocalSocket* socket)
{
    const Connection* connection = findConnection(socket);
    if (!connection) {
        return;
    }
    m_connections.erase(m_connections.begin() + (connection - m_connections.data()));
    socket->disconnect(this);
    closeAndDelete(socket);
    emit clientCountChanged(clientCount());
}

} // namespace slideio::viewer::app
