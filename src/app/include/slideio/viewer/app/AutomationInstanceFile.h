#pragma once

#include <QByteArray>
#include <QString>

#include <functional>
#include <optional>
#include <vector>

/// Each running viewer writes one `<pid>.json` file so automation clients can find it.
namespace slideio::viewer::app
{

struct InstanceRecord
{
    qint64 pid = 0;
    QString serverName; ///< the full name (QLocalServer::fullServerName()), usable by a client as is
    QString applicationVersion;
    int protocolVersion = 0;
    QString startedAt;
};

/// The folder holding the instance files, inside the application's local data folder.
QString instanceDirectory(const QString& appLocalDataDir);

/// Creates the directory and writes `<pid>.json` atomically.
bool writeInstance(const QString& directory, const InstanceRecord& record);

bool removeInstance(const QString& directory, qint64 pid);

/// Nullopt unless the pid and protocol version are positive and the server name is not empty.
std::optional<InstanceRecord> parseInstance(const QByteArray& json);

/// The parseable instances whose process is alive, sorted by pid.
std::vector<InstanceRecord> listInstances(const QString& directory, const std::function<bool(qint64)>& isAlive);

/// Deletes every `*.json` that is malformed or names a dead process; returns how many were deleted.
int sweepInstances(const QString& directory, const std::function<bool(qint64)>& isAlive);

bool processIsAlive(qint64 pid);

} // namespace slideio::viewer::app
