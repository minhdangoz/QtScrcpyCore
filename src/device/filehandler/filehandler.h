#ifndef FILEHANDLER_H
#define FILEHANDLER_H
#include <QObject>
#include <QSharedPointer>
#include <functional>

#include "adbprocess.h"

class QTemporaryDir;

class FileHandler : public QObject
{
    Q_OBJECT
public:
    enum FILE_HANDLER_RESULT
    {
        FAR_IS_RUNNING,   // 正在执行
        FAR_SUCCESS_EXEC, // 执行成功
        FAR_ERROR_EXEC,   // 执行失败
    };

    FileHandler(QObject *parent = nullptr);
    virtual ~FileHandler();

    const QString &getDevicePath();
    void classifyDroppedFile(const QString &file, std::function<void(bool)> callback);

public slots:
    void onPushFileRequest(const QString &serial, const QString &file, const QString &devicePath = "");
    void onInstallApkRequest(const QString &serial, const QString &apkFile);

protected:
    using AdbCallback = std::function<void(bool, const QString &, const QString &)>;
    void executeAdb(const QString &serial, const QStringList &args, AdbCallback callback, int timeoutMs = 10000);
    void installApkFiles(const QString &serial, const QStringList &apkFiles, int userId, const QString &id,
                         const QString &description, QSharedPointer<QTemporaryDir> tempDir = {});
    void onInstallArchiveRequest(const QString &serial, const QString &archiveFile, int userId, const QString &id, const QString &description);
    void onAdbProcessResult(qsc::AdbProcess* adb, bool isApk, qsc::AdbProcess::ADB_EXEC_RESULT processResult, const QString &id, const QString &description);

signals:
    void operationUpdated(const QString &id, const QString &message, int state);
    void fileHandlerResult(FILE_HANDLER_RESULT processResult, bool isApk = false);
};

#endif // FILEHANDLER_H
