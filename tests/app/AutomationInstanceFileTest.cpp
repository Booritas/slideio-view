#include <catch2/catch_test_macros.hpp>

#include "slideio/viewer/app/AutomationInstanceFile.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>

#include <limits>

using namespace slideio::viewer::app;

TEST_CASE("an instance file round-trips", "[AutomationInstanceFile]")
{
    QTemporaryDir dir;
    InstanceRecord r{4242, "\\\\.\\pipe\\slideio-viewer-4242", "0.3.0", 1, "2026-12-28T10:00:00Z"};
    REQUIRE(writeInstance(dir.path(), r));
    REQUIRE(QFileInfo::exists(dir.path() + "/4242.json"));
    const auto listed = listInstances(dir.path(), [](qint64 pid) { return pid == 4242; });
    REQUIRE(listed.size() == 1);
    CHECK(listed[0].pid == 4242);
    CHECK(listed[0].serverName == r.serverName);
    CHECK(listed[0].applicationVersion == r.applicationVersion);
    CHECK(listed[0].protocolVersion == 1);
    CHECK(listed[0].startedAt == r.startedAt);
    CHECK(removeInstance(dir.path(), 4242));
    CHECK(listInstances(dir.path(), [](qint64) { return true; }).empty());
}

TEST_CASE("an instance file carries exactly the keys a client reads", "[AutomationInstanceFile]")
{
    QTemporaryDir dir;
    // The directory does not exist yet; writeInstance creates it.
    const QString directory = dir.path() + "/automation";
    REQUIRE(writeInstance(directory, InstanceRecord{7, "name", "0.3.0", 1, "2026-12-28T10:00:00Z"}));
    QFile file(directory + "/7.json");
    REQUIRE(file.open(QIODevice::ReadOnly));
    const QJsonObject object = QJsonDocument::fromJson(file.readAll()).object();
    CHECK(object.keys()
          == QStringList{"applicationVersion", "pid", "protocolVersion", "serverName", "startedAt"});
}

TEST_CASE("listInstances sorts by pid", "[AutomationInstanceFile]")
{
    QTemporaryDir dir;
    REQUIRE(writeInstance(dir.path(), InstanceRecord{10, "a", "v", 1, ""}));
    REQUIRE(writeInstance(dir.path(), InstanceRecord{9, "b", "v", 1, ""}));
    const auto listed = listInstances(dir.path(), [](qint64) { return true; });
    REQUIRE(listed.size() == 2);
    CHECK(listed[0].pid == 9);
    CHECK(listed[1].pid == 10);
}

TEST_CASE("malformed and dead instances are skipped by list and deleted by sweep", "[AutomationInstanceFile]")
{
    QTemporaryDir dir;
    writeInstance(dir.path(), InstanceRecord{1, "a", "v", 1, ""});
    writeInstance(dir.path(), InstanceRecord{2, "b", "v", 1, ""});
    {
        QFile f(dir.path() + "/3.json");
        REQUIRE(f.open(QIODevice::WriteOnly));
        f.write("{not json");
    }
    {
        QFile f(dir.path() + "/4.json");
        REQUIRE(f.open(QIODevice::WriteOnly));
        f.write(R"({"pid":4})"); // no serverName
    }
    const auto alive = [](qint64 pid) { return pid == 2; };
    CHECK(listInstances(dir.path(), alive).size() == 1);
    CHECK(sweepInstances(dir.path(), alive) == 3);
    CHECK(QDir(dir.path()).entryList({"*.json"}).size() == 1);
    CHECK(sweepInstances(dir.path() + "/missing", alive) == 0);
    CHECK_FALSE(parseInstance("[]").has_value());
}

TEST_CASE("parseInstance requires a pid, a server name and a protocol version", "[AutomationInstanceFile]")
{
    CHECK(parseInstance(R"({"pid":1,"serverName":"a","protocolVersion":1})").has_value());
    CHECK_FALSE(parseInstance(R"({"pid":0,"serverName":"a","protocolVersion":1})").has_value());
    CHECK_FALSE(parseInstance(R"({"pid":1,"serverName":"","protocolVersion":1})").has_value());
    CHECK_FALSE(parseInstance(R"({"pid":1,"serverName":"a","protocolVersion":0})").has_value());
}

TEST_CASE("processIsAlive sees this process and not a free pid", "[AutomationInstanceFile]")
{
    CHECK(processIsAlive(QCoreApplication::applicationPid()));
    CHECK_FALSE(processIsAlive(std::numeric_limits<qint64>::max() / 2));
    CHECK_FALSE(processIsAlive(0));
    CHECK_FALSE(processIsAlive(-1));
}

TEST_CASE("instanceDirectory is the automation folder beside the logs", "[AutomationInstanceFile]")
{
    CHECK(instanceDirectory("C:/x/SlideIO Viewer") == "C:/x/SlideIO Viewer/automation");
}
