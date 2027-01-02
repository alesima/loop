#include "package.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QMap>
#include <QVector>
#include <functional>

namespace {

void put16(QByteArray &bytes, quint32 value) {
    bytes.append(char(value & 0xFF));
    bytes.append(char((value >> 8) & 0xFF));
}
void put32(QByteArray &bytes, quint32 value) {
    put16(bytes, value & 0xFFFF);
    put16(bytes, (value >> 16) & 0xFFFF);
}
quint16 get16(const QByteArray &bytes, qsizetype at) {
    return quint16(uchar(bytes.at(at))) | quint16(uchar(bytes.at(at + 1)) << 8);
}
quint32 get32(const QByteArray &bytes, qsizetype at) {
    return quint32(get16(bytes, at)) | quint32(get16(bytes, at + 2)) << 16;
}

struct Crc32 {
    quint32 value = 0xFFFFFFFF;
    void add(const QByteArray &chunk) {
        static const QVector<quint32> table = [] {
            QVector<quint32> result(256);
            for (quint32 i = 0; i < 256; ++i) {
                quint32 crc = i;
                for (int bit = 0; bit < 8; ++bit)
                    crc = crc & 1 ? 0xEDB88320 ^ (crc >> 1) : crc >> 1;
                result[int(i)] = crc;
            }
            return result;
        }();
        for (uchar byte : chunk)
            value = table[int((value ^ byte) & 0xFF)] ^ (value >> 8);
    }
    quint32 finish() const { return value ^ 0xFFFFFFFF; }
};

struct ZipEntry {
    QString name, source; // source empty = use data
    QByteArray data;
    quint32 crc = 0, size = 0, offset = 0, dataOffset = 0;
    quint16 method = 0;
};

// 1980-01-01, the earliest zip date: package bytes never depend on the clock.
constexpr quint32 localSig = 0x04034b50, centralSig = 0x02014b50, endSig = 0x06054b50;
constexpr quint16 dosDate = 0x21, utf8Flag = 0x0800;

bool writeZip(const QString &zipPath, const QList<ZipEntry> &entries) {
    QDir().mkpath(QFileInfo(zipPath).absolutePath());
    QFile out(zipPath);
    if (!out.open(QIODevice::WriteOnly))
        return false;
    if (entries.size() > 0xFFFF)
        return false; // the end record's entry count is 16-bit
    QList<ZipEntry> written;
    for (ZipEntry entry : entries) {
        QFile source;
        qint64 sizeBytes = entry.data.size();
        if (!entry.source.isEmpty()) {
            source.setFileName(entry.source);
            if (!source.open(QIODevice::ReadOnly))
                return false;
            sizeBytes = source.size();
        }
        if (sizeBytes > 0xFFFFFF00)
            return false; // no zip64: no single entry this large
        entry.size = quint32(sizeBytes);
        Crc32 crc;
        if (!entry.source.isEmpty()) {
            while (!source.atEnd()) {
                const QByteArray chunk = source.read(65536);
                if (chunk.isEmpty())
                    return false;
                crc.add(chunk);
            }
            if (!source.seek(0))
                return false;
        } else {
            crc.add(entry.data);
        }
        entry.crc = crc.finish();
        entry.offset = quint32(out.pos());
        const QByteArray name = entry.name.toUtf8();
        QByteArray header;
        put32(header, localSig); put16(header, 20); put16(header, utf8Flag);
        put16(header, 0); put16(header, 0); put16(header, dosDate);
        put32(header, entry.crc); put32(header, entry.size); put32(header, entry.size);
        put16(header, quint32(name.size())); put16(header, 0);
        header += name;
        if (out.write(header) < 0)
            return false;
        if (!entry.source.isEmpty()) {
            while (!source.atEnd()) {
                const QByteArray chunk = source.read(65536);
                if (chunk.isEmpty() || out.write(chunk) != chunk.size())
                    return false;
            }
        } else if (out.write(entry.data) != entry.data.size()) {
            return false;
        }
        written.append(entry);
    }
    const quint32 centralStart = quint32(out.pos());
    for (const ZipEntry &entry : written) {
        const QByteArray name = entry.name.toUtf8();
        QByteArray header;
        put32(header, centralSig); put16(header, 20); put16(header, 20);
        put16(header, utf8Flag); put16(header, 0); put16(header, 0); put16(header, dosDate);
        put32(header, entry.crc); put32(header, entry.size); put32(header, entry.size);
        put16(header, quint32(name.size())); put16(header, 0); put16(header, 0);
        put16(header, 0); put16(header, 0); put32(header, 0); put32(header, entry.offset);
        header += name;
        if (out.write(header) < 0)
            return false;
    }
    QByteArray end;
    put32(end, endSig); put16(end, 0); put16(end, 0);
    put16(end, quint32(written.size())); put16(end, quint32(written.size()));
    put32(end, quint32(out.pos()) - centralStart); put32(end, centralStart); put16(end, 0);
    return out.write(end) == end.size() && out.flush();
}

// Sequential local headers, validated into a list before anything is
// written: stored entries only, no data descriptors. That is what
// writeZip produces, and all a package importer here must read.
bool listEntries(QFile &zip, QList<ZipEntry> *entries) {
    while (zip.pos() < zip.size()) {
        const QByteArray header = zip.read(30);
        if (header.size() != 30)
            return false;
        // The central directory (and then the end record) follow the last
        // entry: reaching either is a clean end, not a corrupt header.
        if (get32(header, 0) == centralSig || get32(header, 0) == endSig)
            return !entries->isEmpty();
        if (get32(header, 0) != localSig)
            return false;
        ZipEntry entry;
        entry.method = get16(header, 8);
        entry.crc = get32(header, 14);
        entry.size = get32(header, 18);
        if (entry.method != 0 || (get16(header, 6) & 0x08))
            return false;
        const quint16 nameLength = get16(header, 26);
        entry.name = QString::fromUtf8(zip.read(nameLength));
        if (entry.name.isEmpty() || zip.read(get16(header, 28)).size() != get16(header, 28))
            return false;
        entry.dataOffset = quint32(zip.pos());
        entries->append(entry);
        if (!zip.seek(qint64(entry.dataOffset) + entry.size))
            return false;
    }
    return !entries->isEmpty();
}

bool extractEntry(QFile &zip, const ZipEntry &entry, const QString &destPath) {
    if (!zip.seek(entry.dataOffset))
        return false;
    QDir().mkpath(QFileInfo(destPath).absolutePath());
    QFile out(destPath);
    if (!out.open(QIODevice::WriteOnly))
        return false;
    Crc32 crc;
    quint32 remaining = entry.size;
    while (remaining > 0) {
        const QByteArray chunk = zip.read(qMin<quint32>(remaining, 65536));
        if (chunk.isEmpty() || out.write(chunk) != chunk.size()) {
            out.close();
            QFile::remove(destPath);
            return false;
        }
        crc.add(chunk);
        remaining -= quint32(chunk.size());
    }
    const bool ok = crc.finish() == entry.crc && out.flush();
    out.close();
    if (!ok)
        QFile::remove(destPath);
    return ok;
}

bool safeRelativePath(const QString &path) {
    const QString cleaned = QDir::cleanPath(path);
    return !cleaned.isEmpty() && cleaned != QStringLiteral(".") && !QDir::isAbsolutePath(cleaned)
           && cleaned != QStringLiteral("..") && !cleaned.startsWith(QStringLiteral("../"));
}

// Rewrite every media path in a playlist root through map(), and drop the
// machine-specific watch folder: imported media are plain playlist items.
QJsonObject mapMediaPaths(const QJsonObject &root, const std::function<QString(const QString &)> &map) {
    QJsonArray profiles;
    for (const QJsonValue &value : root.value(QStringLiteral("profiles")).toArray()) {
        QJsonObject profile = value.toObject();
        QJsonArray items;
        for (const QJsonValue &itemValue : profile.value(QStringLiteral("items")).toArray()) {
            QJsonObject item = itemValue.toObject();
            if (const QString path = item.value(QStringLiteral("path")).toString(); !path.isEmpty())
                item.insert(QStringLiteral("path"), map(path));
            item.insert(QStringLiteral("watch"), false);
            items.append(item);
        }
        profile.insert(QStringLiteral("items"), items);
        if (const QString track = profile.value(QStringLiteral("backgroundTrack")).toString(); !track.isEmpty())
            profile.insert(QStringLiteral("backgroundTrack"), map(track));
        profile.insert(QStringLiteral("watchFolder"), QString());
        profile.insert(QStringLiteral("watchFolderEnabled"), false);
        profiles.append(profile);
    }
    return QJsonObject{{QStringLiteral("profiles"), profiles},
                       {QStringLiteral("currentProfile"),
                        root.value(QStringLiteral("currentProfile")).toString()}};
}

void noteMissing(QStringList *missing, const QString &path) {
    if (missing && !missing->contains(path))
        missing->append(path);
}

} // namespace

namespace Package {

bool exportPackage(const QJsonObject &root, const QString &zipPath, QStringList *missing) {
    if (missing)
        missing->clear();
    if (root.value(QStringLiteral("profiles")).toArray().isEmpty())
        return false;
    QMap<QString, QString> relativeBySource;
    QList<ZipEntry> media;
    int counter = 0;
    auto relativeFor = [&](const QString &source) {
        const QString cleaned = QDir::cleanPath(QFileInfo(source).absoluteFilePath());
        if (relativeBySource.contains(cleaned))
            return relativeBySource.value(cleaned);
        const QString base = QFileInfo(cleaned).fileName().isEmpty() ? QStringLiteral("file")
                                                                     : QFileInfo(cleaned).fileName();
        const QString relative = QStringLiteral("media/%1-%2").arg(++counter, 4, 10, QChar('0')).arg(base);
        relativeBySource.insert(cleaned, relative);
        if (QFileInfo::exists(cleaned)) {
            ZipEntry entry;
            entry.name = relative;
            entry.source = cleaned;
            media.append(entry);
        } else {
            noteMissing(missing, cleaned);
        }
        return relative;
    };
    ZipEntry manifest;
    manifest.name = QStringLiteral("playlist.json");
    manifest.data = QJsonDocument(mapMediaPaths(root, relativeFor)).toJson(QJsonDocument::Indented);
    QList<ZipEntry> entries{manifest};
    entries += media;
    return writeZip(zipPath, entries);
}

bool importPackage(const QString &zipPath, const QString &destDir, QJsonObject *root, QStringList *missing) {
    if (missing)
        missing->clear();
    if (!root || destDir.isEmpty())
        return false;
    QFile zip(zipPath);
    if (!zip.open(QIODevice::ReadOnly))
        return false;
    QList<ZipEntry> entries;
    if (!listEntries(zip, &entries))
        return false;
    const QString cleanDest = QDir::cleanPath(QFileInfo(destDir).absoluteFilePath());
    QStringList present;
    for (const ZipEntry &entry : entries) {
        if (!safeRelativePath(entry.name))
            return false; // one escaping entry rejects the whole package
        present.append(QDir::cleanPath(entry.name));
    }
    for (const ZipEntry &entry : entries) {
        if (!extractEntry(zip, entry, QDir(cleanDest).filePath(QDir::cleanPath(entry.name))))
            return false;
    }
    QFile manifestFile(QDir(cleanDest).filePath(QStringLiteral("playlist.json")));
    if (!manifestFile.open(QIODevice::ReadOnly))
        return false;
    const QJsonObject manifest = QJsonDocument::fromJson(manifestFile.readAll()).object();
    if (manifest.value(QStringLiteral("profiles")).toArray().isEmpty())
        return false;
    auto resolve = [&](const QString &value) {
        const QString cleaned = QDir::cleanPath(value);
        const QString target = safeRelativePath(value) ? cleaned
                                                        : QStringLiteral("media/") + QFileInfo(cleaned).fileName();
        if (!safeRelativePath(value) || !present.contains(target))
            noteMissing(missing, target);
        return QDir(cleanDest).filePath(target);
    };
    *root = mapMediaPaths(manifest, resolve);
    return true;
}

} // namespace Package
