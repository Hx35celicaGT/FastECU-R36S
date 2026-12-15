#include "tm_usb.h"

#include <QFile>
#include <QFileInfo>
#include <QDir>
#include <QStorageInfo>
#include <QCryptographicHash>
#include <QProcess>
#include <QThread>
#include <fcntl.h>
#include <unistd.h>

// /proc/mounts writes a space in a folder name as \040
static QString tmUsbUnescape(QString s)
{
    return s.replace("\\040", " ").replace("\\011", "\t").replace("\\134", "\\");
}

QString TmUsb::mountPoint(QString *dev)
{
    QFile f("/proc/mounts");
    if (!f.open(QIODevice::ReadOnly))
        return QString();
    for (const QString &l : QString::fromUtf8(f.readAll()).split('\n'))
    {
        const QStringList p = l.split(' ');
        if (p.size() < 4 || !p[0].startsWith("/dev/sd"))
            continue;
        const QString mp = tmUsbUnescape(p[1]);
        if (!mp.startsWith("/var/media/") && !mp.startsWith("/media/"))
            continue;
        if (dev) *dev = p[0];
        return mp;
    }
    return QString();
}

QStringList TmUsb::zips(const QString &mp)
{
    QStringList out;
    QDir d(mp);
    d.setNameFilters(QStringList() << "*.zip");          // any case (no QDir::CaseSensitive)
    d.setFilter(QDir::Files);
    d.setSorting(QDir::Time);
    for (const QFileInfo &fi : d.entryInfoList())
        if (!fi.fileName().startsWith("._"))              // Mac side files
            out << fi.absoluteFilePath();
    return out;
}

// md5 of a file; dropCache = read it from the stick itself, not from memory
static QByteArray tmUsbMd5(const QString &path, bool dropCache)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return QByteArray();
    if (dropCache)
        posix_fadvise(f.handle(), 0, 0, POSIX_FADV_DONTNEED);
    QCryptographicHash h(QCryptographicHash::Md5);
    if (!h.addData(&f))
        return QByteArray();
    return h.result();
}

bool TmUsb::save(const QString &src, const QString &mp, const QString &name,
                 std::function<void(const QString &)> step, QString *err)
{
    auto fail = [err](const QString &e) { if (err) *err = e; return false; };
    const qint64 size = QFileInfo(src).size();
    QStorageInfo si(mp);
    if (si.isReadOnly())
        return fail("The stick is read-only (locked, or the R36S found an error on it). Check it on a PC.");
    if (si.bytesAvailable() < size + 1048576)
        return fail(QString("Not enough room on the stick: %1 MB needed, %2 MB free.")
                        .arg(size / 1048576 + 1).arg(si.bytesAvailable() / 1048576));
    const QString tmp = mp + "/" + name + ".tmp";
    const QString dest = mp + "/" + name;
    QFile::remove(tmp);
    if (step) step(QString("Copying to the stick (%1 MB)").arg(size / 1048576.0, 0, 'f', 1));
    QFile in(src), out(tmp);
    if (!in.open(QIODevice::ReadOnly))
        return fail("Could not read " + src);
    if (!out.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return fail("Could not write to the stick: " + out.errorString());
    QByteArray buf(1 << 16, Qt::Uninitialized);
    qint64 n;
    while ((n = in.read(buf.data(), buf.size())) > 0)
        if (out.write(buf.constData(), n) != n)
        {
            out.close();
            QFile::remove(tmp);
            return fail("Writing to the stick failed: " + out.errorString());
        }
    out.flush();
    const bool synced = fsync(out.handle()) == 0;
    out.close();
    if (!synced)
    {
        QFile::remove(tmp);
        return fail("Writing to the stick failed (sync).");
    }
    if (step) step("Checking the copy");
    const QByteArray a = tmUsbMd5(src, false), b = tmUsbMd5(tmp, true);
    if (a.isEmpty() || a != b)
    {
        QFile::remove(tmp);
        ::sync();
        return fail("The copy on the stick is not the same as the file. Try again, or use another stick.");
    }
    QFile::remove(dest);
    if (!QFile::rename(tmp, dest))
    {
        QFile::remove(tmp);
        ::sync();
        return fail("Could not rename the copy on the stick.");
    }
    ::sync();
    return true;
}

bool TmUsb::remove(const QString &path, QString *err)
{
    if (QFileInfo::exists(path) && !QFile::remove(path))
    {
        if (err) *err = "Could not delete " + QFileInfo(path).fileName() + " on the stick.";
        return false;
    }
    ::sync();
    return true;
}

bool TmUsb::unmount(const QString &mp, QString *err)
{
    ::sync();
    QString out;
    for (int i = 0; i < 3; i++)            // can be busy for a moment right after a copy
    {
        QProcess p;
        p.setProcessChannelMode(QProcess::MergedChannels);
        p.start("umount", QStringList() << mp);
        p.waitForFinished(10000);
        out = QString::fromLocal8Bit(p.readAll()).trimmed();
        if (mountPoint() != mp)
            return true;
        QThread::msleep(1000);
    }
    if (err) *err = "The stick could not be unmounted" + (out.isEmpty() ? QString(".") : ": " + out);
    return false;
}
