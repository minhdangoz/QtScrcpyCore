#include "apkmanifest.h"

#include <QRegularExpression>
#include <QtEndian>

QString apkManifestPackage(const QByteArray &manifest)
{
    const auto size = quint32(manifest.size());
    const auto u16 = [&manifest](quint32 offset) {
        return qFromLittleEndian<quint16>(reinterpret_cast<const uchar *>(manifest.constData() + offset));
    };
    const auto u32 = [&manifest](quint32 offset) {
        return qFromLittleEndian<quint32>(reinterpret_cast<const uchar *>(manifest.constData() + offset));
    };
    if (size < 8 || u16(0) != 0x0003 || u16(2) < 8 || u32(4) != size) return {};

    quint32 pool = 0, poolSize = 0, poolHeader = 0, stringCount = 0, stringsStart = 0, stringsEnd = 0;
    bool utf8 = false;
    const auto stringAt = [&](quint32 index) -> QString {
        if (!pool || index >= stringCount) return {};
        const quint32 relative = u32(pool + poolHeader + 4 * index);
        if (relative >= stringsEnd - stringsStart) return {};
        quint32 position = pool + stringsStart + relative;
        const quint32 end = pool + stringsEnd;
        const auto length = [&]() -> qint64 {
            if (utf8) {
                if (position >= end) return -1;
                quint32 value = uchar(manifest.at(position++));
                if (value & 0x80) {
                    if (position >= end) return -1;
                    value = ((value & 0x7f) << 8) | uchar(manifest.at(position++));
                }
                return value;
            }
            if (end - position < 2) return -1;
            quint32 value = u16(position);
            position += 2;
            if (value & 0x8000) {
                if (end - position < 2) return -1;
                value = ((value & 0x7fff) << 16) | u16(position);
                position += 2;
            }
            return value;
        };
        qint64 count = length();
        if (utf8 && count >= 0) count = length(); // UTF-16 length precedes UTF-8 byte length.
        if (count < 0 || (count + 1) * (utf8 ? 1 : 2) > qint64(end - position)) return {};
        if (utf8) {
            if (manifest.at(position + count) != '\0') return {};
            return QString::fromUtf8(manifest.constData() + position, int(count));
        }
        if (u16(position + quint32(count) * 2) != 0) return {};
        QString value;
        for (qint64 i = 0; i < count; ++i) value.append(QChar(u16(position + quint32(i) * 2)));
        return value;
    };

    for (quint32 chunk = u16(2); chunk < size;) {
        if (size - chunk < 8) return {};
        const quint32 header = u16(chunk + 2), bytes = u32(chunk + 4);
        if (header < 8 || bytes < header || bytes > size - chunk) return {};
        if (u16(chunk) == 0x0001) { // ResStringPool_header
            if (pool || header < 28) return {};
            pool = chunk;
            poolSize = bytes;
            poolHeader = header;
            stringCount = u32(chunk + 8);
            stringsStart = u32(chunk + 20);
            stringsEnd = u32(chunk + 24);
            if (!stringsEnd) stringsEnd = poolSize;
            if (stringCount > (bytes - header) / 4 || stringsStart < header + 4 * stringCount
                    || stringsStart > stringsEnd || stringsEnd > poolSize) return {};
            utf8 = (u32(chunk + 16) & 0x100) != 0;
        } else if (u16(chunk) == 0x0102) { // ResXMLTree_attrExt, first element must be manifest.
            if (header < 16 || bytes - header < 20) return {};
            const quint32 extension = chunk + header;
            if (stringAt(u32(extension + 4)) != "manifest") return {};
            const quint32 attributes = u16(extension + 8), stride = u16(extension + 10);
            const quint32 count = u16(extension + 12);
            if (attributes < 20 || attributes > bytes - header || stride < 20
                    || count > (bytes - header - attributes) / stride) return {};
            for (quint32 i = 0; i < count; ++i) {
                const quint32 attribute = extension + attributes + i * stride;
                if (u32(attribute) != 0xffffffff || stringAt(u32(attribute + 4)) != "package") continue;
                if (u16(attribute + 12) != 8 || uchar(manifest.at(attribute + 15)) != 0x03) return {};
                const QString package = stringAt(u32(attribute + 16));
                if (u32(attribute + 8) != 0xffffffff && stringAt(u32(attribute + 8)) != package) return {};
                static const QRegularExpression validPackage("\\A[A-Za-z_][A-Za-z0-9_]*(\\.[A-Za-z_][A-Za-z0-9_]*)+\\z");
                return validPackage.match(package).hasMatch() ? package : QString();
            }
            return {};
        }
        chunk += bytes;
    }
    return {};
}
