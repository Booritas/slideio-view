#include <catch2/catch_test_macros.hpp>

#include "slideio/viewer/app/JsonRpc.h"

#include <QJsonDocument>
#include <QJsonObject>

#include <string>
#include <variant>

using namespace slideio::viewer;
namespace jsonrpc = slideio::viewer::app::jsonrpc;

TEST_CASE("parseRequestLine accepts a request and a notification", "[JsonRpc]")
{
    auto r = std::get<jsonrpc::Request>(
        jsonrpc::parseRequestLine(R"({"jsonrpc":"2.0","id":7,"method":"view.get","params":{"a":1}})"));
    CHECK(r.id.toInt() == 7);
    CHECK(r.method == "view.get");
    CHECK(r.params["a"].toInt() == 1);
    CHECK_FALSE(r.isNotification());

    auto n = std::get<jsonrpc::Request>(jsonrpc::parseRequestLine(R"({"jsonrpc":"2.0","method":"slide.close"})"));
    CHECK(n.isNotification());
    CHECK(n.params.isEmpty());

    auto s = std::get<jsonrpc::Request>(jsonrpc::parseRequestLine(R"({"jsonrpc":"2.0","id":"abc","method":"x"})"));
    CHECK(s.id.toString() == "abc");

    auto z = std::get<jsonrpc::Request>(jsonrpc::parseRequestLine(R"({"jsonrpc":"2.0","id":null,"method":"x"})"));
    CHECK(z.id.isNull());
    CHECK_FALSE(z.isNotification());
}

TEST_CASE("parseRequestLine refuses what is not a request", "[JsonRpc]")
{
    CHECK(std::get<jsonrpc::ParseFailure>(jsonrpc::parseRequestLine("{not json")).code == jsonrpc::kParseError);
    CHECK(std::get<jsonrpc::ParseFailure>(jsonrpc::parseRequestLine("[1,2]")).code == jsonrpc::kInvalidRequest);
    CHECK(std::get<jsonrpc::ParseFailure>(
              jsonrpc::parseRequestLine(R"({"jsonrpc":"1.0","id":1,"method":"x"})")).code == jsonrpc::kInvalidRequest);
    CHECK(std::get<jsonrpc::ParseFailure>(
              jsonrpc::parseRequestLine(R"({"jsonrpc":"2.0","id":1})")).code == jsonrpc::kInvalidRequest);
    CHECK(std::get<jsonrpc::ParseFailure>(
              jsonrpc::parseRequestLine(R"({"jsonrpc":"2.0","id":1,"method":""})")).code == jsonrpc::kInvalidRequest);

    auto f = std::get<jsonrpc::ParseFailure>(
        jsonrpc::parseRequestLine(R"({"jsonrpc":"2.0","id":3,"method":"x","params":[1]})"));
    CHECK(f.code == jsonrpc::kInvalidParams);
    CHECK(f.id.toInt() == 3); // the id survives so the error can be addressed

    auto bad = std::get<jsonrpc::ParseFailure>(
        jsonrpc::parseRequestLine(R"({"jsonrpc":"2.0","id":{},"method":"x"})"));
    CHECK(bad.code == jsonrpc::kInvalidRequest);
    CHECK(bad.id.isNull());
}

TEST_CASE("messages are one compact line with the error name in data", "[JsonRpc]")
{
    const QByteArray ok = jsonrpc::resultMessage(QJsonValue(7), QJsonObject{{"a", 1}});
    CHECK(ok.endsWith('\n'));
    CHECK(ok.count('\n') == 1);
    const QJsonObject o = QJsonDocument::fromJson(ok).object();
    CHECK(o["jsonrpc"].toString() == "2.0");
    CHECK(o["id"].toInt() == 7);
    CHECK(o["result"].toObject()["a"].toInt() == 1);

    const QJsonObject e = QJsonDocument::fromJson(jsonrpc::errorMessage(
        QJsonValue(), jsonrpc::kBusy, "dialog", QJsonObject{{"reason", "modal"}})).object();
    CHECK(e["id"].isNull());
    CHECK(e["error"].toObject()["code"].toInt() == 1001);
    CHECK(e["error"].toObject()["message"].toString() == "dialog");
    CHECK(e["error"].toObject()["data"].toObject()["name"].toString() == "Busy");
    CHECK(e["error"].toObject()["data"].toObject()["reason"].toString() == "modal");
    CHECK(jsonrpc::errorName(-32601) == std::string("MethodNotFound"));
    CHECK(jsonrpc::errorName(42) == std::string("Error"));
}

TEST_CASE("a string result with a newline is still one line", "[JsonRpc]")
{
    CHECK(jsonrpc::resultMessage(QJsonValue(1), QJsonValue("a\nb")).count('\n') == 1);
}
