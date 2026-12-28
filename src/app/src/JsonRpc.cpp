#include "slideio/viewer/app/JsonRpc.h"

#include <QJsonDocument>
#include <QJsonParseError>

namespace slideio::viewer::app::jsonrpc
{

namespace
{

QByteArray toLine(const QJsonObject& message)
{
    return QJsonDocument(message).toJson(QJsonDocument::Compact) + '\n';
}

} // namespace

const char* errorName(int code)
{
    switch (code) {
    case kParseError: return "ParseError";
    case kInvalidRequest: return "InvalidRequest";
    case kMethodNotFound: return "MethodNotFound";
    case kInvalidParams: return "InvalidParams";
    case kNoSlide: return "NoSlide";
    case kBusy: return "Busy";
    case kRefused: return "Refused";
    case kNotFound: return "NotFound";
    case kFailed: return "Failed";
    case kTimeout: return "Timeout";
    case kSuperseded: return "Superseded";
    case kStaleContext: return "StaleContext";
    default: return "Error";
    }
}

std::variant<Request, ParseFailure> parseRequestLine(const QByteArray& line)
{
    QJsonParseError error;
    const QJsonDocument document = QJsonDocument::fromJson(line, &error);
    if (error.error != QJsonParseError::NoError) {
        return ParseFailure{kParseError, error.errorString(), QJsonValue()};
    }
    if (!document.isObject()) {
        return ParseFailure{kInvalidRequest, QStringLiteral("A request must be a JSON object"), QJsonValue()};
    }
    const QJsonObject object = document.object();

    // Read first, so that every later failure can be addressed to the request.
    const QJsonValue id = object.value(QStringLiteral("id"));
    if (!id.isUndefined() && !id.isNull() && !id.isDouble() && !id.isString()) {
        return ParseFailure{kInvalidRequest, QStringLiteral("\"id\" must be a string, a number or null"),
                            QJsonValue()};
    }
    const QJsonValue failureId = id.isUndefined() ? QJsonValue() : id;

    if (object.value(QStringLiteral("jsonrpc")).toString() != QStringLiteral("2.0")) {
        return ParseFailure{kInvalidRequest, QStringLiteral("\"jsonrpc\" must be \"2.0\""), failureId};
    }
    const QString method = object.value(QStringLiteral("method")).toString();
    if (method.isEmpty()) {
        return ParseFailure{kInvalidRequest, QStringLiteral("\"method\" must be a non-empty string"), failureId};
    }
    const QJsonValue params = object.value(QStringLiteral("params"));
    if (!params.isUndefined() && !params.isObject()) {
        return ParseFailure{kInvalidParams, QStringLiteral("\"params\" must be an object"), failureId};
    }
    return Request{id, method, params.toObject()};
}

QByteArray resultMessage(const QJsonValue& id, const QJsonValue& result)
{
    return toLine(QJsonObject{{QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                              {QStringLiteral("id"), id},
                              {QStringLiteral("result"), result}});
}

QByteArray errorMessage(const QJsonValue& id, int code, const QString& message, QJsonObject data)
{
    data.insert(QStringLiteral("name"), QString::fromLatin1(errorName(code)));
    const QJsonObject error{{QStringLiteral("code"), code},
                            {QStringLiteral("message"), message},
                            {QStringLiteral("data"), data}};
    return toLine(QJsonObject{{QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                              {QStringLiteral("id"), id},
                              {QStringLiteral("error"), error}});
}

} // namespace slideio::viewer::app::jsonrpc
