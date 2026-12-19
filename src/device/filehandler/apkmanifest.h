#pragma once

#include <QByteArray>
#include <QString>

// Returns an empty string when the binary Android manifest cannot be identified safely.
QString apkManifestPackage(const QByteArray &manifest);
