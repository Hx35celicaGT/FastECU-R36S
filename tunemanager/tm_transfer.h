// Tune Manager - Data Transfer (R36S): Build Tune Report, Receive zip, Tuning files, Definitions,
// Whole card. Runs FastECU-R36S/fastecu-transfer.sh and stays on its screen until B is
// pressed, so nothing else (FastECU, the menu) can run while the USB port is shared.
#pragma once

#include <QDialog>
#include <functional>
#include "tm_core.h"

class QLabel;
class QListWidget;
class QPushButton;
class QProcess;

class TmTransferDialog : public QDialog
{
    Q_OBJECT
public:
    // script = fastecu-transfer.sh; beforeStart is called before anything goes on the drive
    // (Tune Manager saves the notes there)
    TmTransferDialog(TmCore *core, const QString &script, std::function<void()> beforeStart,
                     QWidget *parent = nullptr);
    bool changedFiles = false;      // something may have come back: Tune Manager reloads the car
protected:
    void keyPressEvent(QKeyEvent *e) override;
    void reject() override;
private:
    enum State { Menu, Busy, On, Result };
    State state = Menu;
    qint64 lastStartMs = 0;         // Y reaches the list and the screen: act on it once
    TmCore *core;
    QString script;
    std::function<void()> beforeStart;
    QLabel *title, *body, *keys;
    QListWidget *list;
    QPushButton *finishBtn, *backBtn;
    QProcess *proc = nullptr;
    QString mode;                   // what is on: zip-send | zip-receive | tuning | defs | card
    QString car;                    // active car when it started ("" = None)

    void showMenu();
    // R36S device report (FastECU-R36S/r36s-report.sh, next to the transfer script)
    QString pkgDir() const;
    bool reportInZip() const;                    // r36s-settings.txt report_in_zip (default on)
    void setReportInZip(bool on);
    QString makeReport(QString *err);            // -> FastECU-R36S/R36S-report/out/R36S-report ("" = failed)
    QString aboutRow(int row) const;
    void refreshToggle();
    void showText(State s, const QString &t, const QString &b, const QString &k);
    void start(int row);
    void turnOn(const QStringList &args, const QString &onText);
    void finish();
    void run(const QStringList &args, std::function<void(bool, const QString &)> done);
};
