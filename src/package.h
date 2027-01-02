#pragma once

#include <QJsonObject>
#include <QString>
#include <QStringList>

// A shareable playlist package: a stored (uncompressed) zip holding a
// playlist.json rewritten with relative media paths (media/NNNN-name) plus
// the media files themselves. Text and clock slides travel in the JSON
// only. The root object is playlist.json's shape ({profiles, ...});
// machine-specific parts (watch folder, TV assignments, volumes) never
// leave the machine. `missing` lists, never silently drops: on export the
// source files that were not on disk, on import the package entries that
// were not in the zip. Only stored entries are read back, which is what
// exportPackage writes; a package another tool compressed is rejected.
namespace Package {

bool exportPackage(const QJsonObject &root, const QString &zipPath, QStringList *missing);
bool importPackage(const QString &zipPath, const QString &destDir, QJsonObject *root, QStringList *missing);

} // namespace Package
