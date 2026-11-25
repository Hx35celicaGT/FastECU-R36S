#include "tm_transfer.h"

#include <QLabel>
#include <QListWidget>
#include <QPushButton>
#include <QBoxLayout>
#include <QProcess>
#include <QKeyEvent>
#include <QFileInfo>
#include <QApplication>
#include <QTimer>

// The rows of the menu: what it is, what the drive holds, who can use it
struct TmTransferKind { const char *id, *name, *about; };
static const TmTransferKind KINDS[] = {
    { "zip-send",    "Send zip",     "The whole car (every ROM, log, note and FastECU setup) as one zip on the "
                                     "FASTECU drive, to email or copy. Definitions are not in it." },
    { "zip-receive", "Receive zip",  "An empty FASTECU drive: put the zip you got on it. The car becomes exactly "
                                     "what is in the zip (the old one goes to the Recycle-Bin)." },
    { "tuning",      "Tuning files", "The FASTECU drive with the car's folder: ROMs, logs, notes, logging setup. "
                                     "Add, change or delete files; they are saved back when you finish." },
    { "defs",        "Definitions",  "The FASTECUDEFS drive: Shared/ (all definitions and logger files) and the "
                                     "car's own copy if it has one. Saved back when you finish." },
    { "card",        "Whole card",   "R36S Data Transfer: the whole card for a PC (Windows, Mac, Linux). "
                                     "Not for phones." },
};
static const int N_KINDS = int(sizeof(KINDS) / sizeof(KINDS[0]));

TmTransferDialog::TmTransferDialog(TmCore *c, const QString &s, std::function<void()> before, QWidget *parent)
    : QDialog(parent), core(c), script(s), beforeStart(before)
{
    setWindowTitle("Data Transfer");
    setFocusPolicy(Qt::StrongFocus);
    QVBoxLayout *lay = new QVBoxLayout(this);
    title = new QLabel;
    title->setStyleSheet("font-size: 24px; font-weight: bold;");   // px: same size on the PC and the R36S
    title->setWordWrap(true);
    lay->addWidget(title);
    list = new QListWidget;
    list->setStyleSheet("font-size: 22px;");
    for (int i = 0; i < N_KINDS; i++)
        list->addItem(KINDS[i].name);
    list->addItem("Back");
    lay->addWidget(list, 1);
    body = new QLabel;
    body->setWordWrap(true);
    body->setAlignment(Qt::AlignTop | Qt::AlignLeft);
    body->setStyleSheet("font-size: 18px;");
    lay->addWidget(body, 1);
    QHBoxLayout *row = new QHBoxLayout;
    keys = new QLabel;
    keys->setWordWrap(true);
    keys->setStyleSheet("font-size: 16px;");
    row->addWidget(keys, 1);
    finishBtn = new QPushButton("Finish (B)");
    backBtn = new QPushButton("Back (Y)");
    for (QPushButton *b : { finishBtn, backBtn })
    {
        b->setAutoDefault(false);
        b->setFocusPolicy(Qt::NoFocus);       // keys go to the list / the screen, A (click) still works
        b->setStyleSheet("font-size: 18px; padding: 6px 14px;");
        row->addWidget(b);
    }
    lay->addLayout(row);
    connect(list, &QListWidget::currentRowChanged, this, [this](int r) {
        if (state != Menu)
            return;
        body->setText(r >= 0 && r < N_KINDS ? QString(KINDS[r].about) : QString("Back to Tune Manager."));
    });
    connect(list, &QListWidget::itemActivated, this, [this]() { start(list->currentRow()); });
    connect(finishBtn, &QPushButton::clicked, this, [this]() { if (state == On) finish(); });
    connect(backBtn, &QPushButton::clicked, this, [this]() { if (state == Result) showMenu(); });
    car = core->activeCar();
    showMenu();
    list->setCurrentRow(0);
    setWindowState(Qt::WindowFullScreen);
}

void TmTransferDialog::showMenu()
{
    state = Menu;
    title->setText("Data Transfer   -   " + (car.isEmpty() ? QString("None (FastECU-Files)") : "Car: " + car));
    list->show();
    finishBtn->hide();
    backBtn->hide();
    keys->setText("D-pad: choose    Y: start    B: back to Tune Manager");
    const int r = list->currentRow();
    body->setText(r >= 0 && r < N_KINDS ? QString(KINDS[r].about) : QString("Back to Tune Manager."));
    list->setFocus();
}

void TmTransferDialog::showText(State s, const QString &t, const QString &b, const QString &k)
{
    state = s;
    list->hide();
    title->setText(t);
    body->setText(b);
    keys->setText(k);
    finishBtn->setVisible(s == On);
    backBtn->setVisible(s == Result);
    setFocus();
    repaint();
    QApplication::processEvents();
}

// Run the transfer script; done(ok, its last line without "OK: " / "ERROR: ")
void TmTransferDialog::run(const QStringList &args, std::function<void(bool, const QString &)> done)
{
    if (proc)
        proc->deleteLater();
    proc = new QProcess(this);
    proc->setProcessChannelMode(QProcess::MergedChannels);
    connect(proc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
            [this, done](int code, QProcess::ExitStatus st) {
        QString last;
        for (const QString &l : QString::fromLocal8Bit(proc->readAll()).split('\n'))
            if (l.startsWith("OK:") || l.startsWith("ERROR:"))
                last = l;
        const bool ok = st == QProcess::NormalExit && code == 0 && last.startsWith("OK:");
        last = last.section(':', 1).trimmed();
        if (!ok && last.isEmpty())
            last = "The transfer script did not finish (" + script + ").";
        done(ok, last);
    });
    connect(proc, &QProcess::errorOccurred, this, [this, done](QProcess::ProcessError e) {
        if (e == QProcess::FailedToStart)
            done(false, "Could not run " + script);
    });
    proc->start("/bin/sh", QStringList() << script << args);
}

void TmTransferDialog::start(int row)
{
    if (row < 0 || row >= N_KINDS)
    {
        accept();
        return;
    }
    if (!QFileInfo::exists(script))
    {
        showText(Result, "Data Transfer", "Not found: " + script, "Y / B: back");
        return;
    }
    mode = KINDS[row].id;
    const QString carText = car.isEmpty() ? QString("None (FastECU-Files)") : car;
    if (beforeStart)
        beforeStart();
    if (mode == "zip-send")
    {
        if (car.isEmpty())
        {
            showText(Result, "Send zip", "Pick a car in Tune Manager first (Use this car). None has no zip.", "Y / B: back");
            return;
        }
        showText(Busy, "Send zip", "Making the zip of " + car + "...", "");
        QString zip, err;
        if (!core->sendZip(car, &zip, &err))
        {
            showText(Result, "Send zip", "Could not make the zip:\n" + err, "Y / B: back");
            return;
        }
        const double mb = QFileInfo(zip).size() / 1048576.0;
        QString text = QString("The FASTECU drive holds only:\n\n    %1   (%2 MB)\n\n"
                               "1. On the phone / PC open the FASTECU drive and share / email the zip, or copy it off.\n"
                               "2. Eject the drive on the phone / PC.\n"
                               "3. Press B.").arg(QFileInfo(zip).fileName()).arg(mb, 0, 'f', 1);
        if (mb > 24)
            text += "\n\nOver about 25 MB is too big for most email: copy it to a PC, or use a share link.";
        turnOn(QStringList() << "on" << "zip-send" << zip, text);
        return;
    }
    if (mode == "zip-receive")
    {
        turnOn(QStringList() << "on" << "zip-receive",
               "The FASTECU drive is empty.\n\n"
               "1. On the phone / PC copy the zip you got onto the FASTECU drive.\n"
               "2. Eject the drive on the phone / PC.\n"
               "3. Press B: the zip is loaded (Tune Manager asks first).");
        return;
    }
    if (mode == "tuning")
    {
        turnOn(QStringList() << "on" << "tuning",
               "The FASTECU drive holds " + (car.isEmpty() ? QString("FastECU-Files (None)") : car + "'s folder")
               + ": ROMs, logs, notes, logging setup (not definitions).\n\n"
               "1. Copy, change or delete files on the phone / PC.\n"
               "2. Eject the drive on the phone / PC.\n"
               "3. Press B: the changes are saved back to the R36S.");
        return;
    }
    if (mode == "defs")
    {
        turnOn(QStringList() << "on" << "defs",
               "The FASTECUDEFS drive holds Shared/ (all definitions + logger files)"
               + (car.isEmpty() ? QString() : " and " + car + "/ if it has its own copy") + ".\n\n"
               "1. Copy, change or delete files on the phone / PC.\n"
               "2. Eject the drive on the phone / PC.\n"
               "3. Press B: the changes are saved back to the R36S.");
        return;
    }
    turnOn(QStringList() << "on" << "card",
           "The whole card is shared with a PC (it shows as the R36S's storage).\n\n"
           "1. Plug a USB-C data cable into the PC and copy files.\n"
           "2. Eject / close it on the PC.\n"
           "3. Press B.");
    Q_UNUSED(carText)
}

void TmTransferDialog::turnOn(const QStringList &args, const QString &onText)
{
    const QString name = list->currentItem() ? list->currentItem()->text() : QString("Data Transfer");
    showText(Busy, name, "Turning it on...", "");
    run(args, [this, name, onText](bool ok, const QString &msg) {
        if (!ok)
        {
            changedFiles = true;     // "on" turns anything else off first: that may have saved files
            showText(Result, name, "It did not turn on:\n" + msg, "Y / B: back");
            return;
        }
        showText(On, name + "   -   ON", onText,
                 "Nothing else runs while this is on.   B: finish (eject on the phone / PC first)");
    });
}

void TmTransferDialog::finish()
{
    const QString name = title->text().section("   -   ", 0, 0);
    showText(Busy, name, "Saving...   leave the cable alone for a moment.", "");
    run(QStringList() << "off", [this, name](bool ok, const QString &msg) {
        changedFiles = true;
        if (!ok)
        {
            showText(Result, name, "Something went wrong while finishing:\n" + msg +
                     "\n\nNothing is lost: the next time Tune Manager or FastECU starts, it finishes it.",
                     "Y / B: back");
            return;
        }
        QString text = msg;
        if (mode == "zip-receive")
            text = core->incomingZips().isEmpty() ? QString("No zip was found on the drive.")
                                                  : QString("Zip received. Back in Tune Manager it asks before loading it.");
        else if (mode == "tuning" || mode == "defs")
            text = "Saved back:  " + msg.section(':', 1).trimmed();
        else
            text = "Off.";
        showText(Result, name + "   -   done", text, "Y / B: back");
    });
}

void TmTransferDialog::keyPressEvent(QKeyEvent *e)
{
    const int k = e->key();
    const bool enter = k == Qt::Key_Return || k == Qt::Key_Enter;
    switch (state)
    {
    case Menu:
        if (enter) { start(list->currentRow()); return; }
        if (k == Qt::Key_Escape) { accept(); return; }
        break;
    case On:
        if (k == Qt::Key_Escape) { finish(); return; }
        return;                          // nothing else while it is on
    case Result:
        if (enter || k == Qt::Key_Escape)
        {
            if (mode == "zip-receive" && !core->incomingZips().isEmpty())
                accept();                // Tune Manager asks about the zip now
            else
                showMenu();
        }
        return;
    case Busy:
        return;
    }
    QDialog::keyPressEvent(e);
}

void TmTransferDialog::reject()
{
    if (state == Menu)
        QDialog::reject();
    // On / Busy / Result: never closed by itself (only B -> finish, then back)
}
