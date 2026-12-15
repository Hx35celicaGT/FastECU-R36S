// Tune Manager - USB stick (R36S). Arch R mounts a stick by itself (udevil, under /var/media,
// tested on Purple 2026-12-14); Tune Manager only finds it, copies, checks, syncs and unmounts.
#pragma once

#include <QString>
#include <QStringList>
#include <functional>

namespace TmUsb
{
    // Where the plugged-in stick is mounted ("" = no stick). *dev = e.g. /dev/sda1
    QString mountPoint(QString *dev = nullptr);
    // .zip files on the stick's top level, newest first (full paths)
    QStringList zips(const QString &mp);
    // Copy src onto the stick as name: written as name.tmp, synced, read back from the stick and
    // compared, then renamed (an older file with that name is replaced). step = a line for the screen.
    bool save(const QString &src, const QString &mp, const QString &name,
              std::function<void(const QString &)> step, QString *err);
    bool remove(const QString &path, QString *err);     // delete on the stick + sync
    bool unmount(const QString &mp, QString *err);      // sync + unmount: true = safe to remove
}
