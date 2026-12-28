#include "slideio/viewer/app/AutomationInstanceFile.h"

#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>

#include <algorithm>
#include <limits>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <errno.h>
#include <signal.h>
#include <sys/types.h>
#endif

namespace slideio::viewer::app
{

namespace
{

QString instancePath(const QString& directory, qint64 pid)
{
    return QDir(directory).filePath(QString::number(pid) + ".json");
}

QStringList instanceFiles(const QString& directory)
{
    // QDir("") is the current directory, whose JSON files are not ours to read or delete.
    if (directory.isEmpty()) {
        return {};
    }
    const QDir dir(directory);
    QStringList paths;
    for (const QString& name : dir.entryList({"*.json"}, QDir::Files)) {
        paths.append(dir.filePath(name));
    }
    return paths;
}

std::optional<InstanceRecord> readInstance(const QString& path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return std::nullopt;
    }
    return parseInstance(file.readAll());
}

} // namespace

QString instanceDirectory(const QString& appLocalDataDir)
{
    return appLocalDataDir + "/automation";
}

bool writeInstance(const QString& directory, const InstanceRecord& record)
{
    if (!QDir().mkpath(directory)) {
        return false;
    }
    const QJsonObject object{
        {"pid", record.pid},
        {"serverName", record.serverName},
        {"applicationVersion", record.applicationVersion},
        {"protocolVersion", record.protocolVersion},
        {"startedAt", record.startedAt},
    };
    const QByteArray json = QJsonDocument(object).toJson();

    QSaveFile file(instancePath(directory, record.pid));
    if (!file.open(QIODevice::WriteOnly)) {
        return false;
    }
    if (file.write(json) != json.size()) {
        return false;
    }
    return file.commit();
}

bool removeInstance(const QString& directory, qint64 pid)
{
    return QFile::remove(instancePath(directory, pid));
}

std::optional<InstanceRecord> parseInstance(const QByteArray& json)
{
    const QJsonObject object = QJsonDocument::fromJson(json).object();
    InstanceRecord record;
    record.pid = object.value("pid").toInteger();
    record.serverName = object.value("serverName").toString();
    record.applicationVersion = object.value("applicationVersion").toString();
    record.protocolVersion = object.value("protocolVersion").toInt();
    record.startedAt = object.value("startedAt").toString();
    if (record.pid <= 0 || record.serverName.isEmpty() || record.protocolVersion <= 0) {
        return std::nullopt;
    }
    return record;
}

std::vector<InstanceRecord> listInstances(const QString& directory, const std::function<bool(qint64)>& isAlive)
{
    std::vector<InstanceRecord> records;
    for (const QString& path : instanceFiles(directory)) {
        const auto record = readInstance(path);
        if (record && isAlive(record->pid)) {
            records.push_back(*record);
        }
    }
    std::sort(records.begin(), records.end(),
              [](const InstanceRecord& a, const InstanceRecord& b) { return a.pid < b.pid; });
    return records;
}

int sweepInstances(const QString& directory, const std::function<bool(qint64)>& isAlive)
{
    int removed = 0;
    for (const QString& path : instanceFiles(directory)) {
        const auto record = readInstance(path);
        if ((!record || !isAlive(record->pid)) && QFile::remove(path)) {
            ++removed;
        }
    }
    return removed;
}

bool processIsAlive(qint64 pid)
{
    // A pid outside the platform's range must not be truncated into a different one.
#ifdef Q_OS_WIN
    if (pid <= 0 || pid > static_cast<qint64>(std::numeric_limits<DWORD>::max())) {
        return false;
    }
    const HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
    if (process == nullptr) {
        return false;
    }
    DWORD exitCode = 0;
    const bool alive = GetExitCodeProcess(process, &exitCode) && exitCode == STILL_ACTIVE;
    CloseHandle(process);
    return alive;
#else
    if (pid <= 0 || pid > static_cast<qint64>(std::numeric_limits<pid_t>::max())) {
        return false;
    }
    return kill(static_cast<pid_t>(pid), 0) == 0 || errno == EPERM;
#endif
}

} // namespace slideio::viewer::app
