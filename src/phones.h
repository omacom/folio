#pragma once

#include <QHash>
#include <QList>
#include <QObject>
#include <QString>
#include <QStringList>

typedef struct _GVolumeMonitor GVolumeMonitor;

// Phones and cameras plugged in over USB, as GIO's volume monitor sees them.
// They talk MTP, PTP or (iPhones and iPads) AFC, not a filesystem, so UDisks (which lists the drives)
// never hears of them; GVfs does, and mounts them under its FUSE folder for
// every app to read. The monitor tells when one comes, goes, or is mounted,
// so nothing here polls. Only phones and cameras are taken from it: the
// drives it also lists come from UDisks, and would otherwise show twice.
class Phones : public QObject {
    Q_OBJECT

public:
    struct Device {
        QString name;
        // The address GVfs reaches it at (mtp://Xiaomi_Xiaomi_17T_Pro_.../),
        // which is what it's known by here.
        QString uri;
        // Its folder under GVfs's FUSE mount; empty while it isn't mounted.
        QString path;
        // GIO's themed icon names for it ("phone", "camera-photo").
        QStringList icons;
        bool canEject = false;
        bool canUnmount = false;
    };

    explicit Phones(QObject *parent = nullptr);
    ~Phones() override;

    // Every phone and camera plugged in, mounted or not.
    virtual QList<Device> devices() const;

    // Whether GVfs reaches `uri` over MTP or PTP (gphoto2), or it's the
    // documents of an iPhone or iPad: a phone or a camera, never a drive.
    // Apple's devices offer more over AFC than the documents their apps
    // share, but the rest is the system's own, and isn't listed.
    static bool isPhone(const QString &uri);
    // The sidebar's glyph for it: a camera for a camera talking PTP, a phone
    // for everything else.
    static QString glyph(const QString &uri, const QStringList &icons);

    // Whether `folder` is where GVfs mounts the documents of an iPhone or
    // iPad: a folder for each app that shares any, named by the app's
    // identifier (org.videolan.vlc-ios).
    static bool isDocuments(const QString &folder);
    // The apps' own names (VLC) by identifier, which only GIO tells; two
    // apps of one name are left out, to go by their identifiers. It asks
    // the device, so never on the UI thread.
    static QHash<QString, QString> readAppNames(const QString &documents);
    // Keeps `names` for appName(), in place of all that was kept for the same
    // device, and returns them without those two apps share.
    static QHash<QString, QString> keepAppNames(const QString &documents, QHash<QString, QString> names);
    // What an app's folder is called on screen, as last read; empty for any
    // other folder, or before its device's have been read.
    static QString appName(const QString &path);

    // Mounts the phone at `uri`; `mounted` says where it landed, or why it
    // couldn't (an empty folder and an empty error when it was called off).
    // The answer carries the caller's `request`, so one to an earlier
    // request can be told apart from one to a retry.
    virtual void mount(const QString &uri, quint64 request);
    // Ejects the phone at `uri` when GIO can, otherwise unmounts it;
    // `released` carries the request and the error, if any.
    virtual void release(const QString &uri, quint64 request);

signals:
    void changed();
    void mounted(quint64 request, const QString &uri, const QString &path, const QString &error);
    void released(quint64 request, const QString &uri, const QString &error);

protected:
    // A stand-in's (in tests), which watches nothing and reaches no GIO.
    struct Unwatched {};
    Phones(Unwatched, QObject *parent) : QObject(parent) {}

private:
    // GIO's C callbacks, in phones.cpp.
    friend struct PhonesCallbacks;
    GVolumeMonitor *m_monitor = nullptr;
};
