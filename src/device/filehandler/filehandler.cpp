#include "filehandler.h"
#include "apkmanifest.h"

#include <QDebug>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QSharedPointer>
#include <QTemporaryDir>
#include <QTimer>
#include <QUuid>

namespace {
bool isApkArchive(const QString &file)
{
    const QString suffix = QFileInfo(file).suffix().toLower();
    return suffix == "apkm" || suffix == "apks" || suffix == "xapk";
}

// Inspect locally, before sending any APK bytes. Every split must identify the same package.
// If metadata is unavailable, leave validation to the normal Android installer.
void probeApkPackages(QObject *parent, const QStringList &files, int index, const QString &package,
                      std::function<void(const QString &)> callback)
{
    if (index == files.size()) {
        callback(package);
        return;
    }
    auto probe = new QProcess(parent);
    auto timer = new QTimer(probe);
    timer->setSingleShot(true);
    QObject::connect(timer, &QTimer::timeout, probe, &QProcess::kill);
    auto manifest = QSharedPointer<QByteArray>::create();
    static constexpr int maxManifestSize = 4 * 1024 * 1024;
    QObject::connect(probe, &QProcess::readyReadStandardOutput, probe, [probe, manifest]() {
        if (manifest->size() > maxManifestSize) {
            probe->readAllStandardOutput();
            return;
        }
        manifest->append(probe->readAllStandardOutput());
        if (manifest->size() > maxManifestSize) probe->kill();
    });
    QObject::connect(probe, &QProcess::errorOccurred, parent, [probe, callback](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart) {
            probe->deleteLater();
            callback({});
        }
    });
    QObject::connect(probe, static_cast<void (QProcess::*)(int, QProcess::ExitStatus)>(&QProcess::finished), parent,
                     [parent, probe, timer, manifest, files, index, package, callback](int code, QProcess::ExitStatus status) {
        timer->stop();
        probe->deleteLater();
        const QString found = code == 0 && status == QProcess::NormalExit && manifest->size() <= maxManifestSize
                ? apkManifestPackage(*manifest) : QString();
        if (found.isEmpty() || (!package.isEmpty() && found != package)) {
            callback({});
            return;
        }
        probeApkPackages(parent, files, index + 1, found, callback);
    });
#ifdef Q_OS_WIN32
    auto environment = QProcessEnvironment::systemEnvironment();
    environment.insert("QTSCRCPY_APK_ARCHIVE", QFileInfo(files.at(index)).absoluteFilePath());
    probe->setProcessEnvironment(environment);
    probe->start("powershell.exe", QStringList() << "-NoProfile" << "-NonInteractive" << "-Command"
                 << "$ErrorActionPreference = 'Stop'; Add-Type -AssemblyName System.IO.Compression.FileSystem; "
                    "$zip = [System.IO.Compression.ZipFile]::OpenRead($env:QTSCRCPY_APK_ARCHIVE); "
                    "try { $entry = $zip.GetEntry('AndroidManifest.xml'); $stream = $entry.Open(); "
                    "try { $stream.CopyTo([Console]::OpenStandardOutput()) } finally { $stream.Dispose() } "
                    "} finally { $zip.Dispose() }");
#else
    probe->start("unzip", QStringList() << "-p" << QFileInfo(files.at(index)).absoluteFilePath() << "AndroidManifest.xml");
#endif
    probe->closeWriteChannel();
    timer->start(10000);
}
}

FileHandler::FileHandler(QObject *parent) : QObject(parent)
{
}

FileHandler::~FileHandler() {}

void FileHandler::classifyDroppedFile(const QString &file, std::function<void(bool)> callback)
{
    const QFileInfo info(file);
    if (!info.isFile()) {
        callback(false);
        return;
    }
    if (info.suffix().compare("apk", Qt::CaseInsensitive) == 0 || isApkArchive(file)) {
        callback(true);
        return;
    }

    // APK bundles are ZIP containers, including files with an unfamiliar extension.
    QFile archive(file);
    if (!archive.open(QIODevice::ReadOnly) || archive.read(4) != QByteArray("PK\x03\x04", 4)) {
        callback(false);
        return;
    }

    // Inspect the directory without extracting the archive or blocking the UI thread.
    auto probe = new QProcess(this);
    auto timeout = new QTimer(probe);
    timeout->setSingleShot(true);
    connect(timeout, &QTimer::timeout, probe, &QProcess::kill);
    connect(probe, &QProcess::errorOccurred, this, [probe, callback](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart) {
            probe->deleteLater();
            callback(false);
        }
    });
    connect(probe, static_cast<void (QProcess::*)(int, QProcess::ExitStatus)>(&QProcess::finished), this,
            [probe, callback](int exitCode, QProcess::ExitStatus status) {
        bool containsApks = false;
        if (status == QProcess::NormalExit && exitCode == 0) {
            const auto entries = QString::fromUtf8(probe->readAllStandardOutput()).split('\n');
            for (const auto &entry : entries) {
                if (entry.trimmed().endsWith(".apk", Qt::CaseInsensitive)) {
                    containsApks = true;
                    break;
                }
            }
        }
        probe->deleteLater();
        callback(containsApks);
    });
#ifdef Q_OS_WIN32
    auto environment = QProcessEnvironment::systemEnvironment();
    environment.insert("QTSCRCPY_APK_ARCHIVE", info.absoluteFilePath());
    probe->setProcessEnvironment(environment);
    probe->start("powershell.exe", QStringList() << "-NoProfile" << "-NonInteractive" << "-Command"
                 << "$ErrorActionPreference = 'Stop'; Add-Type -AssemblyName System.IO.Compression.FileSystem; "
                    "$zip = [System.IO.Compression.ZipFile]::OpenRead($env:QTSCRCPY_APK_ARCHIVE); "
                    "try { $zip.Entries | ForEach-Object { $_.FullName } } finally { $zip.Dispose() }");
#else
    probe->start("unzip", QStringList() << "-Z1" << info.absoluteFilePath());
#endif
    probe->closeWriteChannel();
    timeout->start(15000);
}

void FileHandler::onPushFileRequest(const QString &serial, const QString &file, const QString &devicePath)
{
    const QString id = QUuid::createUuid().toString();
    const QString description = tr("%1: Copy %2 → %3").arg(serial, QFileInfo(file).fileName(), devicePath);
    emit operationUpdated(id, description, 0);
    qsc::AdbProcess* adb = new qsc::AdbProcess(this);
    bool isApk = false;
    connect(adb, &qsc::AdbProcess::adbProcessResult, this, [this, adb, isApk, id, description](qsc::AdbProcess::ADB_EXEC_RESULT processResult) {
        onAdbProcessResult(adb, isApk, processResult, id, description);
    });

    adb->push(serial, file, devicePath);
}

void FileHandler::onInstallApkRequest(const QString &serial, const QString &apkFile)
{
    const QString id = QUuid::createUuid().toString();
    const QString description = tr("%1: Install %2").arg(serial, QFileInfo(apkFile).fileName());
    emit operationUpdated(id, description, 0);
    if (serial.isEmpty()) {
        emit operationUpdated(id, description + tr(" — no target device selected."), 2);
        emit fileHandlerResult(FAR_ERROR_EXEC, true);
        return;
    }
    executeAdb(serial, {"shell", "am", "get-current-user"},
               [this, serial, apkFile, id, description](bool success, const QString &out, const QString &error) {
        bool valid = false;
        const QString value = out.trimmed();
        const int userId = value.toInt(&valid);
        static const QRegularExpression userNumber("^[0-9]+$");
        if (!success || !valid || userId < 0 || !userNumber.match(value).hasMatch()) {
            emit operationUpdated(id, description + tr(" — cannot determine current Android user. %1").arg(error), 2);
            emit fileHandlerResult(FAR_ERROR_EXEC, true);
            return;
        }
        const QString scopedDescription = description + tr(" (Android user %1)").arg(userId);
        emit operationUpdated(id, scopedDescription, 0);
        if (QFileInfo(apkFile).suffix().compare("apk", Qt::CaseInsensitive) == 0) {
            installApkFiles(serial, {apkFile}, userId, id, scopedDescription);
        } else {
            onInstallArchiveRequest(serial, apkFile, userId, id, scopedDescription);
        }
    });
}

void FileHandler::executeAdb(const QString &serial, const QStringList &args, AdbCallback callback, int timeoutMs)
{
    auto adb = new qsc::AdbProcess(this);
    auto timer = new QTimer(adb);
    timer->setSingleShot(true);
    connect(timer, &QTimer::timeout, this, [this, adb, callback]() {
        disconnect(adb, nullptr, this, nullptr);
        adb->kill();
        adb->deleteLater();
        callback(false, {}, tr("ADB command timed out."));
    });
    connect(adb, &qsc::AdbProcess::adbProcessResult, this, [this, adb, timer, callback](qsc::AdbProcess::ADB_EXEC_RESULT result) {
        if (result == qsc::AdbProcess::AER_SUCCESS_START) return;
        timer->stop();
        disconnect(adb, nullptr, this, nullptr);
        adb->deleteLater();
        callback(result == qsc::AdbProcess::AER_SUCCESS_EXEC, adb->getStdOut().trimmed(), adb->getErrorOut().trimmed());
    });
    timer->start(timeoutMs);
    adb->execute(serial, args);
}

void FileHandler::installApkFiles(const QString &serial, const QStringList &apkFiles, int userId, const QString &id,
                                 const QString &description, QSharedPointer<QTemporaryDir> tempDir)
{
    // Keep extracted splits alive through metadata probes, package queries and installation.
    const auto finish = [this, id, description, tempDir](bool success, const QString &detail) {
        Q_UNUSED(tempDir);
        emit operationUpdated(id, detail.isEmpty() ? description : description + tr(" — %1").arg(detail), success ? 1 : 2);
        emit fileHandlerResult(success ? FAR_SUCCESS_EXEC : FAR_ERROR_EXEC, true);
    };
    const auto installFromFiles = [this, serial, apkFiles, userId, finish]() {
        QStringList args{apkFiles.size() == 1 ? "install" : "install-multiple", "-r", "--user", QString::number(userId)};
        args << apkFiles;
        executeAdb(serial, args, [finish](bool success, const QString &out, const QString &error) {
            finish(success, success ? QString() : (error.isEmpty() ? out : error).left(500));
        }, 120000);
    };
    probeApkPackages(this, apkFiles, 0, {}, [this, serial, userId, finish, installFromFiles](const QString &package) {
        if (package.isEmpty()) {
            installFromFiles();
            return;
        }
        executeAdb(serial, {"shell", "pm", "list", "packages", "-u", "--user", "all", package},
                   [this, serial, userId, package, finish, installFromFiles](bool success, const QString &out, const QString &error) {
            if (!success) {
                finish(false, tr("Cannot check existing package. %1").arg(error).left(500));
                return;
            }
            bool exists = false;
            for (const QString &line : out.split('\n')) {
                const QString entry = line.trimmed();
                if (entry.isEmpty()) continue;
                if (!entry.startsWith("package:")) {
                    finish(false, tr("Cannot check existing package: unexpected package manager response."));
                    return;
                }
                if (entry == "package:" + package) exists = true;
            }
            if (!exists) {
                installFromFiles();
                return;
            }
            executeAdb(serial, {"shell", "pm", "install-existing", "--user", QString::number(userId), package},
                       [package, userId, finish](bool installed, const QString &output, const QString &installError) {
                const QString expected = QString("Package %1 installed for user: %2").arg(package).arg(userId);
                const bool success = installed && output == expected;
                finish(success, success ? tr("Using version already on device.")
                                        : tr("Cannot install existing package. %1").arg(installError.isEmpty() ? output : installError).left(500));
            });
        });
    });
}

void FileHandler::onInstallArchiveRequest(const QString &serial, const QString &archiveFile, int userId, const QString &id, const QString &description)
{
    auto tempDir = QSharedPointer<QTemporaryDir>::create(QDir::tempPath() + "/qtscrcpy-apks-XXXXXX");
    if (!tempDir->isValid()) {
        qWarning() << "Cannot create temporary directory for APK archive:" << archiveFile;
        emit operationUpdated(id, description + tr(" — archive extraction failed; check the archive and extraction tool."), 2);
        emit fileHandlerResult(FAR_ERROR_EXEC, true);
        return;
    }

    auto extractor = new QProcess(this);
    // Retain the directory through process destruction, including device disconnects.
    connect(extractor, &QObject::destroyed, [tempDir]() { Q_UNUSED(tempDir); });
    extractor->setProcessChannelMode(QProcess::MergedChannels);
    connect(extractor, &QProcess::errorOccurred, this, [this, extractor, id, description](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart) {
            qWarning() << "Cannot start APK archive extractor:" << extractor->errorString();
            emit operationUpdated(id, description + tr(" — archive extraction failed; check the archive and extraction tool."), 2);
            emit fileHandlerResult(FAR_ERROR_EXEC, true);
            extractor->deleteLater();
        }
    });
    connect(extractor, static_cast<void (QProcess::*)(int, QProcess::ExitStatus)>(&QProcess::finished), this,
            [this, extractor, tempDir, serial, archiveFile, userId, id, description](int exitCode, QProcess::ExitStatus exitStatus) {
        extractor->deleteLater();
        if (exitStatus != QProcess::NormalExit || exitCode != 0) {
            qWarning() << "Cannot extract APK archive:" << archiveFile << extractor->readAllStandardOutput();
            emit operationUpdated(id, description + tr(" — archive extraction failed; check the archive and extraction tool."), 2);
            emit fileHandlerResult(FAR_ERROR_EXEC, true);
            return;
        }

        QStringList apkFiles;
        QDirIterator files(tempDir->path(), QDir::Files | QDir::Hidden | QDir::NoSymLinks, QDirIterator::Subdirectories);
        while (files.hasNext()) {
            const QString file = files.next();
            if (QFileInfo(file).suffix().compare("apk", Qt::CaseInsensitive) == 0) {
                apkFiles << file;
            }
        }
        apkFiles.sort();
        if (apkFiles.isEmpty()) {
            qWarning() << "No APK files found in archive:" << archiveFile;
            emit operationUpdated(id, description + tr(" — no APK files found in archive."), 2);
            emit fileHandlerResult(FAR_ERROR_EXEC, true);
            return;
        }

        qInfo() << "Installing" << apkFiles.size() << "APKs from" << archiveFile << "on" << serial << "user" << userId;
        installApkFiles(serial, apkFiles, userId, id, description, tempDir);
    });

#ifdef Q_OS_WIN32
    // Pass paths through the environment so PowerShell never interprets file names as code.
    QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
    environment.insert("QTSCRCPY_APK_ARCHIVE", QFileInfo(archiveFile).absoluteFilePath());
    environment.insert("QTSCRCPY_APK_DIRECTORY", tempDir->path());
    extractor->setProcessEnvironment(environment);
    extractor->start("powershell.exe", QStringList() << "-NoProfile" << "-NonInteractive" << "-Command"
                     << "$ErrorActionPreference = 'Stop'; Add-Type -AssemblyName System.IO.Compression.FileSystem; "
                        "[System.IO.Compression.ZipFile]::ExtractToDirectory($env:QTSCRCPY_APK_ARCHIVE, $env:QTSCRCPY_APK_DIRECTORY)");
#else
    extractor->start("unzip", QStringList() << "-q" << "-o" << QFileInfo(archiveFile).absoluteFilePath()
                     << "-d" << tempDir->path());
#endif
    extractor->closeWriteChannel();
}

void FileHandler::onAdbProcessResult(qsc::AdbProcess *adb, bool isApk, qsc::AdbProcess::ADB_EXEC_RESULT processResult, const QString &id, const QString &description)
{
    switch (processResult) {
    case qsc::AdbProcess::AER_ERROR_START:
    case qsc::AdbProcess::AER_ERROR_EXEC:
    case qsc::AdbProcess::AER_ERROR_MISSING_BINARY:
        emit operationUpdated(id, description + tr(" — %1").arg(adb->getErrorOut().trimmed().isEmpty() ? tr("Check ADB, device connection and file permissions.") : adb->getErrorOut().trimmed().left(500)), 2);
        emit fileHandlerResult(FAR_ERROR_EXEC, isApk);
        adb->deleteLater();
        break;
    case qsc::AdbProcess::AER_SUCCESS_EXEC:
        emit operationUpdated(id, description, 1);
        emit fileHandlerResult(FAR_SUCCESS_EXEC, isApk);
        adb->deleteLater();
        break;
    default:
        break;
    }
}
