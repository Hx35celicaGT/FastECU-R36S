// Tune Manager - small zip writer / reader (zlib), for Send zip / Receive zip.
// Writes normal zip files (deflate, UTF-8 names) that phones, Windows, Mac and Linux open.
// Reads stored and deflated entries (what those make). No zip64: files under 4 GB.
#pragma once

#include <QString>
#include <QStringList>
#include <QList>
#include <QDateTime>
#include <functional>

struct TmZipEntry
{
    QString name;            // path inside the zip, '/' separated ("Forester/roms/x.bin")
    quint32 crc = 0;
    quint32 packedSize = 0, size = 0;
    quint16 method = 0;      // 0 = stored, 8 = deflate
    quint32 localOffset = 0;
    QDateTime modified;
    bool isDir() const { return name.endsWith('/'); }
};

// One folder's files for write(): baseDir + relFiles, stored in the zip as prefix + relative path
struct TmZipSource
{
    QString baseDir;
    QStringList relFiles;
    QString prefix;
    bool optional = false;   // R36S: only while the zip stays under TmZipOptions::maxBytes (Tune Report [Zip])
};

// R36S: options for write() (Build Tune Report)
struct TmZipOptions
{
    qint64 maxBytes = 0;                                     // 0 = no limit; optional sources stop fitting past it
    std::function<void(qint64 done, qint64 total)> progress; // bytes read so far / all bytes, after each file
    QStringList *skipped = nullptr;                          // zip names of optional files that did not fit
    QString tailName;                                        // one more entry at the end, made from the skipped list
                                                             // (tailData returns nothing = no entry)
    std::function<QByteArray(const QStringList &skipped)> tailData;
};

namespace TmZip
{
    // Same, from several folders (Send zip: the car + the device report)
    bool write(const QString &zipPath, const QList<TmZipSource> &sources, QString *err);
    // R36S: same, with a size limit for optional sources, progress and a closing entry
    bool write(const QString &zipPath, const QList<TmZipSource> &sources, const TmZipOptions &opt, QString *err);

    // Zip the files (paths relative to baseDir) into zipPath, each stored as prefix + relative path.
    // Keeps each file's date. false + *err on failure (a half-written zip is removed).
    bool write(const QString &zipPath, const QString &baseDir, const QStringList &relFiles,
               const QString &prefix, QString *err);

    // The zip's entries (central directory). false + *err if it isn't a zip this can read.
    bool list(const QString &zipPath, QList<TmZipEntry> &out, QString *err);

    // Unpack every file entry under destDir (names checked: nothing outside destDir).
    // stripPrefix is taken off the front of each name first ("" = keep).
    bool extractAll(const QString &zipPath, const QString &destDir, const QString &stripPrefix, QString *err);
}
