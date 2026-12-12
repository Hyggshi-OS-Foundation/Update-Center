#include "aptmanager.h"

#include <QProcess>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QFileInfo>
#include <QFile>
#include <QTextStream>
#include <memory>

namespace {
// apt's output is localized (e.g. Vietnamese), which breaks our regex-based
// parsing. Force the C locale for commands whose output we parse, so it's
// always in English no matter what language the desktop is set to. This
// only affects these child processes, not the app's own UI language.
QProcessEnvironment cLocaleEnvironment()
{
    auto env = QProcessEnvironment::systemEnvironment();
    env.insert("LANG", "C");
    env.insert("LC_ALL", "C");
    env.insert("LANGUAGE", "C");
    return env;
}

const char* const kHyggshiOtaUrl =
    "https://raw.githubusercontent.com/Hyggshi-OS-Research-Technology/"
    "Hyggshi-OS-Releases/main/hyggshi-os-ota/client/install.sh";

// Reads the ID= field of os-release (per os-release(5): /etc first, then
// /usr/lib). Values may be quoted. Returns an empty string if not found.
QString readOsReleaseId()
{
    for (const char* path : { "/etc/os-release", "/usr/lib/os-release" }) {
        QFile f(QString::fromLatin1(path));
        if (!f.open(QIODevice::ReadOnly | QIODevice::Text))
            continue;
        QTextStream in(&f);
        while (!in.atEnd()) {
            const QString line = in.readLine().trimmed();
            if (!line.startsWith(QLatin1String("ID=")))
                continue; // note: ID_LIKE= does not match "ID="
            QString v = line.mid(3).trimmed();
            if (v.size() >= 2 && ((v.startsWith('"') && v.endsWith('"')) ||
                                  (v.startsWith('\'') && v.endsWith('\''))))
                v = v.mid(1, v.size() - 2);
            return v;
        }
        return QString();
    }
    return QString();
}

// hyggshi-ota prints ANSI colors unconditionally; remove them for display/parsing.
QString stripAnsi(QString text)
{
    static const QRegularExpression re(QStringLiteral("\\x1B\\[[0-9;?]*[A-Za-z]"));
    return text.remove(re);
}
} // namespace

bool AptManager::isHyggshiOS()
{
    return readOsReleaseId() == QLatin1String("hyggshios");
}

AptManager::AptManager(QObject* parent)
    : QObject(parent)
{
}

void AptManager::cancelCurrent()
{
    if (m_currentProcess && m_currentProcess->state() != QProcess::NotRunning) {
        m_currentProcess->kill();
    }
}

// ------------------------------------------------------------
// Step 1: apt-get update (via pkexec — needs root)
// ------------------------------------------------------------
void AptManager::refreshIndex()
{
    auto* proc = new QProcess(this);
    m_currentProcess = proc;
    m_refreshOutputBuffer.clear();
    proc->setProgram("pkexec");
    proc->setArguments({ "apt-get", "update" });
    proc->setProcessChannelMode(QProcess::MergedChannels);

    connect(proc, &QProcess::readyReadStandardOutput, this, [this, proc]() {
        const QString chunk = QString::fromUtf8(proc->readAllStandardOutput());
        m_refreshOutputBuffer += chunk;
        const auto lines = chunk.split('\n', Qt::SkipEmptyParts);
        for (const QString& l : lines)
            emit refreshOutput(l.trimmed());
    });

    connect(proc, &QProcess::finished, this,
            [this, proc](int exitCode, QProcess::ExitStatus status) {
        const bool ok = (status == QProcess::NormalExit && exitCode == 0);
        QString err;
        if (!ok) {
            if (exitCode == 126 || exitCode == 127) {
                err = QStringLiteral("Authentication was cancelled or pkexec is unavailable.");
            } else {
                err = QStringLiteral("apt-get update exited with code %1.").arg(exitCode);
                // Extract Err: / E: lines from the buffered output so the user
                // can see which repository failed without reading the full log.
                QStringList errLines;
                for (const QString& line : m_refreshOutputBuffer.split('\n', Qt::SkipEmptyParts)) {
                    const QString t = line.trimmed();
                    if (t.startsWith(QLatin1String("Err:")) || t.startsWith(QLatin1String("E:")))
                        errLines.append(t);
                }
                if (!errLines.isEmpty())
                    err += QStringLiteral("\n\n") + errLines.join('\n');
            }
        }
        emit refreshFinished(ok, err);
        if (m_currentProcess == proc)
            m_currentProcess = nullptr;
        proc->deleteLater();
    });

    connect(proc, &QProcess::errorOccurred, this, [this, proc](QProcess::ProcessError) {
        emit refreshFinished(false, proc->errorString());
        if (m_currentProcess == proc)
            m_currentProcess = nullptr;
    });

    proc->start();
}

// ------------------------------------------------------------
// Hyggshi OS OTA: curl -fsSL <install.sh> | bash (via pkexec, so already root)
// Only ever runs when os-release says ID=hyggshios.
// ------------------------------------------------------------
void AptManager::runHyggshiOta()
{
    if (!isHyggshiOS()) {
        emit otaFinished(true, true, QString());
        return;
    }

    auto* proc = new QProcess(this);
    m_currentProcess = proc;
    m_otaOutputBuffer.clear();

    // pipefail so a failed curl is not hidden by bash reading an empty script.
    const QString cmd = QStringLiteral("set -o pipefail; curl -fsSL %1 | bash")
                            .arg(QLatin1String(kHyggshiOtaUrl));
    proc->setProgram("pkexec");
    proc->setArguments({ "bash", "-c", cmd });
    proc->setProcessChannelMode(QProcess::MergedChannels);

    connect(proc, &QProcess::readyReadStandardOutput, this, [this, proc]() {
        const QString chunk = QString::fromUtf8(proc->readAllStandardOutput());
        m_otaOutputBuffer += chunk;
        const auto lines = chunk.split('\n', Qt::SkipEmptyParts);
        for (const QString& l : lines)
            emit otaOutput(l.trimmed());
    });

    connect(proc, &QProcess::finished, this,
            [this, proc](int exitCode, QProcess::ExitStatus status) {
        const bool ok = (status == QProcess::NormalExit && exitCode == 0);
        QString err;
        if (!ok) {
            err = exitCode == 126 || exitCode == 127
                ? QStringLiteral("Authentication was cancelled or pkexec is unavailable.")
                : QStringLiteral("Hyggshi OS OTA installer exited with code %1.").arg(exitCode);
        }
        emit otaFinished(ok, false, err);
        if (m_currentProcess == proc)
            m_currentProcess = nullptr;
        proc->deleteLater();
    });

    connect(proc, &QProcess::errorOccurred, this, [this, proc](QProcess::ProcessError e) {
        if (e != QProcess::FailedToStart)
            return; // other errors are followed by finished()
        emit otaFinished(false, false, proc->errorString());
        if (m_currentProcess == proc)
            m_currentProcess = nullptr;
    });

    proc->start();
}

// ------------------------------------------------------------
// Hyggshi OS OTA client (hyggshi-ota): status / check / upgrade
// ------------------------------------------------------------
QString AptManager::otaClientPath()
{
    for (const char* p : { "/usr/local/bin/hyggshi-ota", "/usr/bin/hyggshi-ota" }) {
        if (QFileInfo::exists(QString::fromLatin1(p)))
            return QString::fromLatin1(p);
    }
    return QString();
}

bool AptManager::otaClientInstalled()
{
    return !otaClientPath().isEmpty();
}

void AptManager::startOtaProcess(const QString& program, const QStringList& args, bool streamLines,
                                 std::function<void(bool, int, const QString&, const QString&)> done)
{
    auto* proc = new QProcess(this);
    m_currentProcess = proc;
    auto buffer = std::make_shared<QString>();
    auto finishedOnce = std::make_shared<bool>(false);

    proc->setProgram(program);
    proc->setArguments(args);
    proc->setProcessChannelMode(QProcess::MergedChannels);

    connect(proc, &QProcess::readyReadStandardOutput, this, [this, proc, buffer, streamLines]() {
        const QString chunk = stripAnsi(QString::fromUtf8(proc->readAllStandardOutput()));
        *buffer += chunk;
        if (!streamLines)
            return;
        const auto lines = chunk.split('\n', Qt::SkipEmptyParts);
        for (const QString& l : lines)
            emit otaOutput(l.trimmed());
    });

    connect(proc, &QProcess::finished, this,
            [this, proc, buffer, finishedOnce, done](int exitCode, QProcess::ExitStatus status) {
        if (*finishedOnce)
            return;
        *finishedOnce = true;
        done(status == QProcess::NormalExit, exitCode, *buffer, QString());
        if (m_currentProcess == proc)
            m_currentProcess = nullptr;
        proc->deleteLater();
    });

    connect(proc, &QProcess::errorOccurred, this,
            [this, proc, buffer, finishedOnce, done](QProcess::ProcessError e) {
        if (e != QProcess::FailedToStart || *finishedOnce)
            return;
        *finishedOnce = true;
        done(false, -1, *buffer, proc->errorString());
        if (m_currentProcess == proc)
            m_currentProcess = nullptr;
    });

    proc->start();
}

void AptManager::otaStatus(bool streamToLog)
{
    if (!isHyggshiOS() || !otaClientInstalled()) {
        emit otaStatusReady({}, QStringLiteral("hyggshi-ota is not installed."));
        return;
    }
    startOtaProcess(otaClientPath(), { QStringLiteral("status") }, streamToLog,
        [this](bool normal, int code, const QString& out, const QString& startErr) {
            QMap<QString, QString> fields;
            const bool ok = normal && code == 0;
            if (ok) {
                // Lines look like "  • Current Version : 1.2 (codename)".
                for (QString line : out.split('\n', Qt::SkipEmptyParts)) {
                    line = line.trimmed();
                    if (line.startsWith(QChar(0x2022)))
                        line = line.mid(1).trimmed();
                    const int colon = line.indexOf(':');
                    if (colon <= 0)
                        continue;
                    fields.insert(line.left(colon).trimmed(), line.mid(colon + 1).trimmed());
                }
            }
            QString err;
            if (!ok)
                err = !startErr.isEmpty() ? startErr
                    : QStringLiteral("hyggshi-ota status exited with code %1.").arg(code);
            emit otaStatusReady(fields, err);
        });
}

void AptManager::otaCheck()
{
    if (!isHyggshiOS() || !otaClientInstalled()) {
        emit otaCheckFinished(false, false, QString(), QString(),
                              QStringLiteral("hyggshi-ota is not installed."));
        return;
    }
    startOtaProcess(otaClientPath(), { QStringLiteral("check") }, true,
        [this](bool normal, int code, const QString& out, const QString& startErr) {
            const bool ok = normal && code == 0;
            if (!ok) {
                QString err = startErr;
                if (err.isEmpty()) {
                    // Surface the CLI's own failure line, if any.
                    for (const QString& l : out.split('\n', Qt::SkipEmptyParts)) {
                        if (l.contains(QStringLiteral("Failed")) || l.contains(QStringLiteral("Invalid")) ||
                            l.contains(QStringLiteral("Detail")))
                            err += l.trimmed() + '\n';
                    }
                    if (err.isEmpty())
                        err = QStringLiteral("hyggshi-ota check exited with code %1.").arg(code);
                }
                emit otaCheckFinished(false, false, QString(), QString(), err.trimmed());
                return;
            }
            static const QRegularExpression curRe(QStringLiteral(R"(Current Version\s*:\s*(\S+))"));
            static const QRegularExpression latRe(QStringLiteral(R"(Latest Version\s*:\s*(\S+))"));
            const auto cur = curRe.match(out);
            const auto lat = latRe.match(out);
            const bool update = out.contains(QStringLiteral("New update available"));
            emit otaCheckFinished(true, update,
                                  cur.hasMatch() ? cur.captured(1) : QString(),
                                  lat.hasMatch() ? lat.captured(1) : QString(), QString());
        });
}

void AptManager::otaUpgrade()
{
    if (!isHyggshiOS() || !otaClientInstalled()) {
        emit otaUpgradeFinished(false, QStringLiteral("hyggshi-ota is not installed."));
        return;
    }
    startOtaProcess(QStringLiteral("pkexec"),
                    { otaClientPath(), QStringLiteral("upgrade"), QStringLiteral("-y") }, true,
        [this](bool normal, int code, const QString&, const QString& startErr) {
            const bool ok = normal && code == 0;
            QString err;
            if (!ok) {
                if (!startErr.isEmpty())
                    err = startErr;
                else if (code == 126 || code == 127)
                    err = QStringLiteral("Authentication was cancelled or pkexec is unavailable.");
                else
                    err = QStringLiteral("hyggshi-ota upgrade exited with code %1.").arg(code);
            }
            emit otaUpgradeFinished(ok, err);
        });
}

// ------------------------------------------------------------
// Step 2: apt list --upgradable (no root needed)
// ------------------------------------------------------------
void AptManager::listUpgradable()
{
    auto* proc = new QProcess(this);
    proc->setProgram("apt");
    proc->setArguments({ "list", "--upgradable" });
    proc->setProcessEnvironment(cLocaleEnvironment());

    connect(proc, &QProcess::finished, this,
            [this, proc](int exitCode, QProcess::ExitStatus status) {
        QVector<UpdateItem> items;
        QString err;

        if (status == QProcess::NormalExit && exitCode == 0) {
            const QString output = QString::fromUtf8(proc->readAllStandardOutput());
            const auto lines = output.split('\n', Qt::SkipEmptyParts);

            // Example line:
            // firefox/jammy-updates 128.0+build2-0ubuntu1 amd64 [upgradable from: 127.0+build1-0ubuntu1]
            static const QRegularExpression re(
                R"(^(\S+)/\S+\s+(\S+)\s+\S+\s+\[upgradable from:\s*([^\]]+)\])");

            for (const QString& line : lines) {
                if (line.startsWith(QStringLiteral("Listing...")))
                    continue;
                const auto match = re.match(line);
                if (!match.hasMatch())
                    continue;

                UpdateItem item;
                item.name = match.captured(1);
                item.newVersion = match.captured(2);
                item.currentVersion = match.captured(3).trimmed();
                item.selected = true;
                item.sizeBytes = fetchDownloadSize(item.name);
                items.append(item);
            }
        } else {
            err = QString::fromUtf8(proc->readAllStandardError());
            if (err.isEmpty())
                err = QStringLiteral("apt list --upgradable exited with code %1.").arg(exitCode);
        }

        emit listFinished(items, err);
        proc->deleteLater();
    });

    connect(proc, &QProcess::errorOccurred, this, [this, proc](QProcess::ProcessError) {
        emit listFinished({}, proc->errorString());
    });

    proc->start();
}

// Blocking helper: ask apt-cache for the download size of one package.
// Kept short-timeout so a slow/missing entry can't hang the UI for long.
qint64 AptManager::fetchDownloadSize(const QString& packageName) const
{
    QProcess proc;
    proc.setProcessEnvironment(cLocaleEnvironment());
    proc.start(QStringLiteral("apt-cache"), { QStringLiteral("show"), packageName });
    if (!proc.waitForFinished(3000))
        return 0;

    const QString output = QString::fromUtf8(proc.readAllStandardOutput());
    static const QRegularExpression re(R"(^Size:\s*(\d+))", QRegularExpression::MultilineOption);
    const auto match = re.match(output);
    return match.hasMatch() ? match.captured(1).toLongLong() : 0;
}

// ------------------------------------------------------------
// Step 3: apt-get install --only-upgrade -y <packages> (via pkexec)
// ------------------------------------------------------------
void AptManager::installPackages(const QStringList& packageNames)
{
    if (packageNames.isEmpty()) {
        emit installFinished(false, QStringLiteral("No packages selected."));
        return;
    }

    auto* proc = new QProcess(this);
    m_currentProcess = proc;
    m_installOutputBuffer.clear();

    QStringList args = { "apt-get", "install", "--only-upgrade", "-y" };
    args << packageNames;

    proc->setProgram("pkexec");
    proc->setArguments(args);
    proc->setProcessChannelMode(QProcess::MergedChannels);
    proc->setProcessEnvironment(cLocaleEnvironment());

    connect(proc, &QProcess::readyReadStandardOutput, this, [this, proc]() {
        const QString chunk = QString::fromUtf8(proc->readAllStandardOutput());
        m_installOutputBuffer += chunk;
        const auto lines = chunk.split('\n', Qt::SkipEmptyParts);
        for (const QString& l : lines)
            emit installOutput(l.trimmed());
    });

    connect(proc, &QProcess::finished, this,
            [this, proc](int exitCode, QProcess::ExitStatus status) {
        const bool ok = (status == QProcess::NormalExit && exitCode == 0);
        QString err;
        if (!ok) {
            err = exitCode == 126 || exitCode == 127
                ? QStringLiteral("Authentication was cancelled or pkexec is unavailable.")
                : QStringLiteral("apt-get install exited with code %1.").arg(exitCode);
        }

        if (ok) {
            // Example: "3 upgraded, 0 newly installed, 0 to remove and 15 not upgraded."
            static const QRegularExpression summaryRe(
                R"((\d+)\s+upgraded,\s+\d+\s+newly installed,\s+\d+\s+to remove and\s+(\d+)\s+not upgraded)");
            const auto match = summaryRe.match(m_installOutputBuffer);
            const int upgraded = match.hasMatch() ? match.captured(1).toInt() : 0;
            const int notUpgraded = match.hasMatch() ? match.captured(2).toInt() : 0;
            const bool restartRequired = QFileInfo::exists(QStringLiteral("/var/run/reboot-required"));
            emit installSummaryReady(upgraded, notUpgraded, restartRequired);
        }

        emit installFinished(ok, err);
        if (m_currentProcess == proc)
            m_currentProcess = nullptr;
        proc->deleteLater();
    });

    connect(proc, &QProcess::errorOccurred, this, [this, proc](QProcess::ProcessError) {
        emit installFinished(false, proc->errorString());
        if (m_currentProcess == proc)
            m_currentProcess = nullptr;
    });

    proc->start();
}
