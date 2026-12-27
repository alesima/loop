#pragma once

#include <QList>
#include <QObject>
#include <QUrl>

// The file chooser Loop needs, narrowed from Omacut's picker
// (https://github.com/omacom/omacut) to opening media files. The portal
// implementation lives in portalfilepicker.{h,cpp}; tests inject a fake.
class FilePicker : public QObject {
    Q_OBJECT

public:
    explicit FilePicker(QObject *parent = nullptr) : QObject(parent) {}
    ~FilePicker() override = default;

    virtual void openMedia() = 0;

signals:
    void mediaSelected(const QList<QUrl> &urls);
    void failed(const QString &message);
};
