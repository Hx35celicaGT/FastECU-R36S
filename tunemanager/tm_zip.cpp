#include "tm_zip.h"

#include <QFile>
#include <QFileInfo>
#include <QDir>
#include <QByteArray>
#include <QtEndian>
#include <zlib.h>

namespace
{
const quint32 SIG_LOCAL = 0x04034b50, SIG_CENTRAL = 0x02014b50, SIG_END = 0x06054b50;

void put16(QByteArray &b, quint16 v) { char c[2]; qToLittleEndian(v, c); b.append(c, 2); }
void put32(QByteArray &b, quint32 v) { char c[4]; qToLittleEndian(v, c); b.append(c, 4); }
quint16 get16(const char *p) { return qFromLittleEndian<quint16>(p); }
quint32 get32(const char *p) { return qFromLittleEndian<quint32>(p); }

// DOS date / time (local time, 2 s steps, 1980+)
void dosTime(const QDateTime &dt, quint16 &time, quint16 &date)
{
    QDateTime t = dt.isValid() ? dt.toLocalTime() : QDateTime::currentDateTime();
    if (t.date().year() < 1980)
        t = QDateTime(QDate(1980, 1, 1), QTime(0, 0));
    time = quint16((t.time().hour() << 11) | (t.time().minute() << 5) | (t.time().second() / 2));
    date = quint16(((t.date().year() - 1980) << 9) | (t.date().month() << 5) | t.date().day());
}
QDateTime fromDos(quint16 time, quint16 date)
{
    QDate d(1980 + (date >> 9), (date >> 5) & 15, date & 31);
    QTime t(time >> 11, (time >> 5) & 63, (time & 31) * 2);
    return QDateTime(d.isValid() ? d : QDate(1980, 1, 1), t.isValid() ? t : QTime(0, 0));
}

bool deflateRaw(const QByteArray &in, QByteArray &out)
{
    z_stream z = {};
    if (deflateInit2(&z, 6, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY) != Z_OK)
        return false;
    out.resize(int(deflateBound(&z, uLong(in.size()))));
    z.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(in.constData()));
    z.avail_in = uInt(in.size());
    z.next_out = reinterpret_cast<Bytef *>(out.data());
    z.avail_out = uInt(out.size());
    int r = deflate(&z, Z_FINISH);
    out.resize(int(z.total_out));
    deflateEnd(&z);
    return r == Z_STREAM_END;
}

bool inflateRaw(const QByteArray &in, QByteArray &out, quint32 size)
{
    out.resize(int(size));
    if (size == 0)
        return true;
    z_stream z = {};
    if (inflateInit2(&z, -15) != Z_OK)
        return false;
    z.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(in.constData()));
    z.avail_in = uInt(in.size());
    z.next_out = reinterpret_cast<Bytef *>(out.data());
    z.avail_out = uInt(out.size());
    int r = inflate(&z, Z_FINISH);
    bool ok = (r == Z_STREAM_END) && z.total_out == size;
    inflateEnd(&z);
    return ok;
}

// A name from a zip, made safe: '/' separated, no "..", not absolute, no drive letter
QString cleanName(QString n)
{
    n.replace('\\', '/');
    while (n.startsWith('/'))
        n.remove(0, 1);
    if (n.size() > 1 && n.at(1) == ':')
        return QString();
    for (const QString &part : n.split('/'))
        if (part == "..")
            return QString();
    return n;
}
} // namespace

bool TmZip::write(const QString &zipPath, const QString &baseDir, const QStringList &relFiles,
                  const QString &prefix, QString *err)
{
    TmZipSource src;
    src.baseDir = baseDir;
    src.relFiles = relFiles;
    src.prefix = prefix;
    return write(zipPath, QList<TmZipSource>() << src, err);
}

bool TmZip::write(const QString &zipPath, const QList<TmZipSource> &sources, QString *err)
{
    return write(zipPath, sources, TmZipOptions(), err);
}

// R36S: the writer, with options (size limit for optional sources, progress, closing entry)
bool TmZip::write(const QString &zipPath, const QList<TmZipSource> &sources, const TmZipOptions &opt, QString *err)
{
    QFile out(zipPath);
    if (!out.open(QIODevice::WriteOnly | QIODevice::Truncate))
    {
        if (err) *err = "Could not write " + zipPath;
        return false;
    }
    auto fail = [&](const QString &why) {
        out.close();
        QFile::remove(zipPath);
        if (err) *err = why;
        return false;
    };
    qint64 total = 0, done = 0;
    for (const TmZipSource &src : sources)
        for (const QString &rel : src.relFiles)
            total += QFileInfo(QDir(src.baseDir).filePath(rel)).size();
    if (opt.skipped)
        opt.skipped->clear();
    QStringList skipped;
    QByteArray central;
    quint16 count = 0;
    // One entry: local header + data now, central record kept for the end.
    // limit > 0: only if the zip stays under it (false, nothing written, if not)
    auto addEntry = [&](const QByteArray &name, const QByteArray &data, const QDateTime &mod, qint64 limit,
                        bool *wrote) -> bool {
        *wrote = false;
        const quint32 crc = quint32(crc32(0L, reinterpret_cast<const Bytef *>(data.constData()), uInt(data.size())));
        QByteArray packed;
        quint16 method = 8;
        if (!deflateRaw(data, packed) || packed.size() >= data.size())
        {
            packed = data;               // doesn't get smaller: store it
            method = 0;
        }
        // local header 30 + central record 46 + the name twice; 22 end record + 64 KB kept for the closing entry
        if (limit > 0 && out.pos() + central.size() + 76 + 2 * name.size() + packed.size() + 22 + 65536 > limit)
            return true;
        quint16 t, d;
        dosTime(mod, t, d);
        const quint32 offset = quint32(out.pos());
        QByteArray h;
        put32(h, SIG_LOCAL); put16(h, 20); put16(h, 0x0800);   // version, flags: UTF-8 names
        put16(h, method); put16(h, t); put16(h, d);
        put32(h, crc); put32(h, quint32(packed.size())); put32(h, quint32(data.size()));
        put16(h, quint16(name.size())); put16(h, 0);
        h.append(name);
        if (out.write(h) != h.size() || out.write(packed) != packed.size())
            return fail("Could not write " + zipPath + " (disk full?)");
        put32(central, SIG_CENTRAL); put16(central, 0x031e); put16(central, 20); put16(central, 0x0800);
        put16(central, method); put16(central, t); put16(central, d);
        put32(central, crc); put32(central, quint32(packed.size())); put32(central, quint32(data.size()));
        put16(central, quint16(name.size())); put16(central, 0); put16(central, 0);
        put16(central, 0); put16(central, 0); put32(central, 0100644u << 16);
        put32(central, offset);
        central.append(name);
        count++;
        *wrote = true;
        if (out.pos() > 0xF0000000LL)
            return fail("Too big for a zip (over 4 GB)");
        return true;
    };
    for (const TmZipSource &src : sources)
    for (const QString &rel : src.relFiles)
    {
        QFile f(QDir(src.baseDir).filePath(rel));
        if (src.optional && !skipped.isEmpty())
        {
            // one did not fit: the rest (older) are left out too, newest first; not even read
            skipped << src.prefix + rel;
            done += f.size();
            if (opt.progress)
                opt.progress(done, total);
            continue;
        }
        if (!f.open(QIODevice::ReadOnly))
            return fail("Could not read " + f.fileName());
        const QByteArray data = f.readAll();
        const QDateTime mod = QFileInfo(f).lastModified();
        f.close();
        bool wrote = false;
        if (!addEntry((src.prefix + rel).toUtf8(), data, mod, src.optional ? opt.maxBytes : 0, &wrote))
            return false;
        if (!wrote)
            skipped << src.prefix + rel;
        done += data.size();
        if (opt.progress)
            opt.progress(done, total);
    }
    const QByteArray tail = (!opt.tailName.isEmpty() && opt.tailData) ? opt.tailData(skipped) : QByteArray();
    if (!tail.isEmpty())                 // empty = no closing entry
    {
        bool wrote = false;
        if (!addEntry(opt.tailName.toUtf8(), tail, QDateTime::currentDateTime(), 0, &wrote))
            return false;
    }
    if (opt.skipped)
        *opt.skipped = skipped;
    const quint32 cdOffset = quint32(out.pos());
    QByteArray end;
    put32(end, SIG_END); put16(end, 0); put16(end, 0); put16(end, count); put16(end, count);
    put32(end, quint32(central.size())); put32(end, cdOffset); put16(end, 0);
    if (out.write(central) != central.size() || out.write(end) != end.size())
        return fail("Could not write " + zipPath + " (disk full?)");
    if (!out.flush())
        return fail("Could not write " + zipPath);
    out.close();
    return true;
}

bool TmZip::list(const QString &zipPath, QList<TmZipEntry> &out, QString *err)
{
    out.clear();
    QFile f(zipPath);
    if (!f.open(QIODevice::ReadOnly))
    {
        if (err) *err = "Could not open " + zipPath;
        return false;
    }
    // End record: in the last 64 KB + 22 bytes
    const qint64 size = f.size();
    const qint64 tailSize = qMin<qint64>(size, 65557);
    f.seek(size - tailSize);
    const QByteArray tail = f.read(tailSize);
    int at = -1;
    for (int i = tail.size() - 22; i >= 0; i--)
        if (get32(tail.constData() + i) == SIG_END) { at = i; break; }
    if (at < 0)
    {
        if (err) *err = QFileInfo(zipPath).fileName() + " is not a zip file (or it is damaged).";
        return false;
    }
    const quint16 n = get16(tail.constData() + at + 10);
    const quint32 cdSize = get32(tail.constData() + at + 12), cdOffset = get32(tail.constData() + at + 16);
    if (cdOffset == 0xFFFFFFFFu || qint64(cdOffset) + cdSize > size)
    {
        if (err) *err = QFileInfo(zipPath).fileName() + ": this kind of zip (zip64 / split) can't be read here.";
        return false;
    }
    f.seek(cdOffset);
    const QByteArray cd = f.read(cdSize);
    int p = 0;
    for (int i = 0; i < n; i++)
    {
        if (p + 46 > cd.size() || get32(cd.constData() + p) != SIG_CENTRAL)
        {
            if (err) *err = QFileInfo(zipPath).fileName() + " is damaged.";
            return false;
        }
        const char *c = cd.constData() + p;
        TmZipEntry e;
        const quint16 flags = get16(c + 8);
        e.method = get16(c + 10);
        e.modified = fromDos(get16(c + 12), get16(c + 14));
        e.crc = get32(c + 16);
        e.packedSize = get32(c + 20);
        e.size = get32(c + 24);
        const quint16 nameLen = get16(c + 28), extraLen = get16(c + 30), commentLen = get16(c + 32);
        e.localOffset = get32(c + 42);
        const QByteArray rawName = cd.mid(p + 46, nameLen);
        e.name = (flags & 0x0800) ? QString::fromUtf8(rawName) : QString::fromLatin1(rawName);
        if (flags & 1)
        {
            if (err) *err = QFileInfo(zipPath).fileName() + " has a password: send it without one.";
            return false;
        }
        out << e;
        p += 46 + nameLen + extraLen + commentLen;
    }
    return true;
}

bool TmZip::extractAll(const QString &zipPath, const QString &destDir, const QString &stripPrefix, QString *err)
{
    QList<TmZipEntry> entries;
    if (!list(zipPath, entries, err))
        return false;
    QFile f(zipPath);
    if (!f.open(QIODevice::ReadOnly))
    {
        if (err) *err = "Could not open " + zipPath;
        return false;
    }
    for (const TmZipEntry &e : entries)
    {
        if (e.isDir())
            continue;
        QString name = e.name;
        if (!stripPrefix.isEmpty())
        {
            if (!name.startsWith(stripPrefix))
                continue;
            name = name.mid(stripPrefix.size());
        }
        name = cleanName(name);
        if (name.isEmpty())
            continue;
        if (e.method != 0 && e.method != 8)
        {
            if (err) *err = e.name + ": packed in a way this can't read (method " + QString::number(e.method) + ").";
            return false;
        }
        // Local header: its name / extra lengths can differ from the central one
        f.seek(e.localOffset);
        const QByteArray lh = f.read(30);
        if (lh.size() < 30 || get32(lh.constData()) != SIG_LOCAL)
        {
            if (err) *err = e.name + ": damaged in the zip.";
            return false;
        }
        f.seek(qint64(e.localOffset) + 30 + get16(lh.constData() + 26) + get16(lh.constData() + 28));
        const QByteArray packed = f.read(e.packedSize);
        QByteArray data;
        if (e.method == 0)
            data = packed;
        else if (!inflateRaw(packed, data, e.size))
        {
            if (err) *err = e.name + ": damaged in the zip.";
            return false;
        }
        if (quint32(crc32(0L, reinterpret_cast<const Bytef *>(data.constData()), uInt(data.size()))) != e.crc)
        {
            if (err) *err = e.name + ": damaged in the zip (check failed).";
            return false;
        }
        const QString path = QDir(destDir).filePath(name);
        QDir().mkpath(QFileInfo(path).absolutePath());
        QFile o(path);
        if (!o.open(QIODevice::WriteOnly | QIODevice::Truncate) || o.write(data) != data.size())
        {
            if (err) *err = "Could not write " + path;
            return false;
        }
        o.close();
#if QT_VERSION >= QT_VERSION_CHECK(5, 10, 0)
        if (o.open(QIODevice::ReadWrite))
        {
            o.setFileTime(e.modified, QFileDevice::FileModificationTime);   // keep the file's date
            o.close();
        }
#endif
    }
    return true;
}
