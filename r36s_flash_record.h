// R36S: the flash record. One line per ROM flash or ROM read in <car folder>/flash_history.txt
// (the folder above FastECU's ROM folder; with Tune Manager's "None" that is FastECU-Files).
// Both a flash and a read reset the ECU's learned values (the kernel runs in the ECU's RAM), so the
// Tune Report (ecuReader) uses the newest line: which ROM is on the car, and since when it learns.
// Part of FastECU-R36S (see CHANGES-R36S.md). Original FastECU: GPLv3.
#pragma once

#include <QObject>
#include <QString>
#include <QByteArray>

class QWidget;

// Watches one ECU operation (MainWindow::start_ecu_operations): the ECU ID the flash module logs
// ("ECU ID: ...") and its closing message box ("ECU operation was succesful" / "... failed").
class R36sFlashWatch : public QObject
{
public:
    explicit R36sFlashWatch(const QString &cmdType);
    ~R36sFlashWatch() override;
    void log(const QString &message);   // the module's LOG_I lines
    QString cmd;                        // read / test_write / write
    QString ecuId;                      // "" = the module did not report one
    QString result;                     // ok / failed / "" = no closing message seen
protected:
    bool eventFilter(QObject *obj, QEvent *ev) override;
};

extern R36sFlashWatch *r36sFlashWatchNow;   // set while an ECU operation runs

// Adds the line for a finished read / write (test_write and an operation cancelled before the ECU
// answered write nothing). romDir = FastECU's ROM folder; file = the ROM file flashed / saved
// ("" or not on disk = not saved); data = the bytes written / read. A different ECU ID than the
// record's last one (inside a Tune Manager car) shows a warning: the wrong car may be active.
void r36sFlashRecord(QWidget *parent, const QString &romDir, const R36sFlashWatch &watch,
                     const QString &file, const QByteArray &data, const QString &romId);
