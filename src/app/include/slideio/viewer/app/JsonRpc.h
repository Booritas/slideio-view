#pragma once

#include <QByteArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QString>

#include <variant>

/// JSON-RPC 2.0 framing for the automation endpoint: one JSON object per line.
namespace slideio::viewer::app::jsonrpc
{

constexpr int kParseError = -32700;
constexpr int kInvalidRequest = -32600;
constexpr int kMethodNotFound = -32601;
constexpr int kInvalidParams = -32602;
constexpr int kNoSlide = 1000;
constexpr int kBusy = 1001;
constexpr int kRefused = 1002;
constexpr int kNotFound = 1003;
constexpr int kFailed = 1004;
constexpr int kTimeout = 1005;
constexpr int kSuperseded = 1006;
constexpr int kStaleContext = 1007;

/// The wire name of an error code, or "Error" for a code not listed above.
const char* errorName(int code);

struct Request
{
    QJsonValue id; ///< QJsonValue::Undefined for a notification
    QString method;
    QJsonObject params;

    bool isNotification() const { return id.isUndefined(); }
};

struct ParseFailure
{
    int code;
    QString message;
    QJsonValue id; ///< the request's id when it had a usable one, else null
};

std::variant<Request, ParseFailure> parseRequestLine(const QByteArray& line);

/// Compact JSON terminated by '\n'.
QByteArray resultMessage(const QJsonValue& id, const QJsonValue& result);

/// Compact JSON terminated by '\n'; data["name"] is set to errorName(code).
QByteArray errorMessage(const QJsonValue& id, int code, const QString& message, QJsonObject data = {});

/// The error type of the automation layer's pure functions.
struct CommandError
{
    int code;
    QString message;
    QJsonObject data;
};

template <typename T>
using Expected = std::variant<T, CommandError>;

} // namespace slideio::viewer::app::jsonrpc
