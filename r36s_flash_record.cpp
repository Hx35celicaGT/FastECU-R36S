// R36S: the flash record (see r36s_flash_record.h).
// Part of FastECU-R36S (see CHANGES-R36S.md). Original FastECU: GPLv3.
#include "r36s_flash_record.h"

#include <QApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QEvent>
#include <QFile>
#include <QFileInfo>
#include <QMessageBox>
#include <QRegularExpression>
#include <QStringList>
#include <QTextStream>

R36sFlashWatch *r36sFlashWatchNow = nullptr;

R36sFlashWatch::R36sFlashWatch(const QString &cmdType) : cmd(cmdType)
{
    r36sFlashWatchNow = this;
    qApp->installEventFilter(this);
}

R36sFlashWatch::~R36sFlashWatch()
{
    qApp->removeEventFilter(this);
    if (r36sFlashWatchNow == this)
        r36sFlashWatchNow = nullptr;
}

void R36sFlashWatch::log(const QString &message)
{
    // "ECU ID: 4E12047007" (every Subaru ECU module logs it this way)
    static const QRegularExpression re("ECU ID:\\s*([0-9A-Fa-f]{6,})");
    const QRegularExpressionMatch m = re.match(message);
    if (m.hasMatch() && ecuId.isEmpty())
        ecuId = m.captured(1).toUpper();
}

bool R36sFlashWatch::eventFilter(QObject *obj, QEvent *ev)
{
    // The module's last message box says how it went (same words in every ECU flash module)
    if (ev->type() == QEvent::Show)
        if (QMessageBox *box = qobject_cast<QMessageBox *>(obj))
        {
            const QString t = box->text();
            if (t.contains("ECU operation was succesful", Qt::CaseInsensitive)
                || t.contains("ECU operation was successful", Qt::CaseInsensitive))
                result = "ok";
            else if (t.contains("ECU operation failed", Qt::CaseInsensitive))
                result = "failed";
        }
    return false;
}

// The ECU ID of the record's newest line ("" = none yet)
static QString r36sLastEcuId(const QString &path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text))
        return QString();
    QString last;
    while (!f.atEnd())
    {
        const QString line = QString::fromUtf8(f.readLine()).trimmed();
        if (line.isEmpty() || line.startsWith('#'))
            continue;
        const QStringList p = line.split('\t');
        if (p.size() > 3 && p.at(3).startsWith("ECU ") && p.at(3).size() > 4)
            last = p.at(3).mid(4).trimmed();
    }
    return last;
}

void r36sFlashRecord(QWidget *parent, const QString &romDir, const R36sFlashWatch &watch,
                     const QString &file, const QByteArray &data, const QString &romId)
{
    if (watch.cmd != "read" && watch.cmd != "write")
        return;                                       // test_write: nothing was flashed
    if (watch.ecuId.isEmpty() && watch.result.isEmpty())
        return;                                       // cancelled before the ECU answered
    // The car folder = the folder above roms/
    const QString carDir = QFileInfo(QDir::cleanPath(romDir)).absolutePath();
    const QString path = carDir + "/flash_history.txt";
    const QString lastId = r36sLastEcuId(path);
    const bool inCar = QDir::cleanPath(carDir).contains("/TuneManager/");
    const bool otherEcu = inCar && !lastId.isEmpty() && !watch.ecuId.isEmpty() && lastId != watch.ecuId;

    const bool saved = !file.isEmpty() && QFileInfo::exists(file);
    QStringList cols;
    cols << QDateTime::currentDateTime().toString("yyyy-MM-dd hh:mm:ss")
         << (watch.cmd == "write" ? "flash" : "read")
         << (watch.result.isEmpty() ? QString("unknown") : watch.result)
         << "ECU " + (watch.ecuId.isEmpty() ? QString("?") : watch.ecuId)
         << (saved ? QFileInfo(file).fileName() : QString(watch.cmd == "read" ? "(not saved)" : "(no file)"))
         << "md5 " + (data.isEmpty() ? QString("-")
                                     : QString(QCryptographicHash::hash(data, QCryptographicHash::Md5).toHex()))
         << QString::number(data.size()) + " bytes"
         << "ROM ID " + (romId.trimmed().isEmpty() ? QString("?") : romId.trimmed());
    if (otherEcu)
        cols << "DIFFERENT ECU (record had " + lastId + ")";

    QFile f(path);
    const bool isNew = !QFileInfo::exists(path);
    if (f.open(QIODevice::WriteOnly | QIODevice::Append | QIODevice::Text))
    {
        QTextStream t(&f);
        if (isNew)
            t << "# FastECU flash record (newest last). A flash or a ROM read resets the ECU's learned values.\n"
                 "# date\twhat\tresult\tECU ID\tfile\tmd5 of the bytes\tsize\tROM ID\n";
        t << cols.join('\t') << "\n";
        t.flush();
        f.close();
    }
    if (otherEcu)
        QMessageBox::warning(parent, "Flash record",
                             QString("This ECU (%1) is not the one this car's flash record knows (%2).\n\n"
                                     "Is the right car active in Tune Manager? The record notes it.")
                                 .arg(watch.ecuId, lastId));
}
