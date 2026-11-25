// Tune Manager - Data Transfer (R36S): Send zip, Receive zip, Tuning files, Definitions,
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
    void showText(State s, const QString &t, const QString &b, const QString &k);
    void start(int row);
    void turnOn(const QStringList &args, const QString &onText);
    void finish();
    void run(const QStringList &args, std::function<void(bool, const QString &)> done);
};
