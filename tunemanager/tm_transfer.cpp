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
#include <QDir>
#include <QDirIterator>
#include <QDateTime>
#include <QSysInfo>
#include <QRegularExpression>
#include "tm_zip.h"
#include "tm_report.h"
#include "tm_usb.h"

// The rows of the menu: what it is, what the drive holds, who can use it
struct TmTransferKind { const char *id, *name, *about; };
static const TmTransferKind KINDS[] = {
    { "zip-send",    "Build Tune Report", "Reads the ECU (learned values, codes, freeze frame; Skip = no read), then "
                                     "the car (ROMs, logs, notes, FastECU setup, its own definitions) as one zip, to "
                                     "the USB stick or the FASTECU drive (phone / PC). Zip = at most 15 MB, Full = everything." },
    { "zip-receive", "Receive zip",  "The car zip you got, from the USB stick or the FASTECU drive (phone / PC). The car "
                                     "becomes exactly what is in the zip (the old one goes to the Recycle-Bin)." },
    { "tuning",      "Tuning files", "The FASTECU drive with the car's folder: ROMs, logs, notes, logging setup. "
                                     "Add, change or delete files; they are saved back when you finish." },
    { "defs",        "Definitions",  "USB stick: a definitions zip replaces all the common definitions (a backup of "
                                     "the old ones goes on the stick first). Phone / PC: the FASTECUDEFS drive, Shared/ "
                                     "and the car's own copy if it has one, saved back when you finish." },
    { "card",        "Whole card",   "R36S Data Transfer: the whole card for a PC (Windows, Mac, Linux). "
                                     "Not for phones." },
    { "report",      "Send report",  "A device report as one zip, to the USB stick or the FASTECU drive, to email for troubleshooting: "
                                     "the apps' logs, the usage history and a device summary. No ROMs, car logs, "
                                     "notes or pictures. Works with None too." },
    { "report-in-zip", "Device report in zip", "Y: switch on / off. On: every Tune Report zip also has a device report "
                                     "(app logs and usage history for troubleshooting, no personal files)." },
};
static const char *REPORT_SENTENCE = "Includes a device report (app logs and usage history for troubleshooting, "
                                     "no personal files).";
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
    list->setStyleSheet("font-size: 20px;");     // 8 rows fit with the description under them
    lay->addWidget(list, 3);
    body = new QLabel;
    body->setWordWrap(true);
    body->setAlignment(Qt::AlignTop | Qt::AlignLeft);
    body->setStyleSheet("font-size: 18px;");
    lay->addWidget(body, 2);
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
        body->setText(aboutRow(r));
    });
    connect(list, &QListWidget::itemActivated, this, [this]() {
        if (state == Pick)
            pickChoose();
        else
            start(list->currentRow());
    });
    connect(finishBtn, &QPushButton::clicked, this, [this]() { if (state == On) finish(); });
    connect(backBtn, &QPushButton::clicked, this, [this]() { if (state == Result) showMenu(); });
    car = core->activeCar();
    fillMenu();
    showMenu();
    list->setCurrentRow(0);
    setWindowState(Qt::WindowFullScreen);
}

// ---------------------------------------------------------------- device report (R36S)

QString TmTransferDialog::pkgDir() const
{
    return QFileInfo(script).absolutePath();
}

bool TmTransferDialog::reportInZip() const
{
    QFile f(pkgDir() + "/r36s-settings.txt");
    QString v;
    if (f.open(QIODevice::ReadOnly))
        for (const QString &l : QString::fromUtf8(f.readAll()).split('\n'))
            if (l.trimmed().startsWith("report_in_zip="))
                v = l.trimmed().section('=', 1);    // the last one wins
    return v != "off";
}

void TmTransferDialog::setReportInZip(bool on)
{
    QProcess::execute("/bin/sh", QStringList() << pkgDir() + "/r36s-settings.sh" << "set" << "report_in_zip"
                                               << (on ? "on" : "off"));
    refreshToggle();
}

void TmTransferDialog::refreshToggle()
{
    for (int i = 0; i < N_KINDS; i++)
        if (QString(KINDS[i].id) == "report-in-zip" && list->item(i))
            list->item(i)->setText(QString(KINDS[i].name) + ":   " + (reportInZip() ? "On" : "Off"));
}

QString TmTransferDialog::aboutRow(int r) const
{
    if (r < 0 || r >= N_KINDS)
        return "Back to Tune Manager.";
    QString t = KINDS[r].about;
    if (QString(KINDS[r].id) == "zip-send")
        t += reportInZip() ? QString(" ") + REPORT_SENTENCE : QString(" No device report in it (switched off below).");
    return t;
}

QString TmTransferDialog::makeReport(QString *err)
{
    const QString rs = pkgDir() + "/r36s-report.sh";
    if (!QFileInfo::exists(rs))
    {
        if (err) *err = "Not found: " + rs;
        return QString();
    }
    const QString out = pkgDir() + "/R36S-report/out";
    QDir().mkpath(out);
    QProcess p;
    p.setProcessChannelMode(QProcess::MergedChannels);
    p.start("/bin/sh", QStringList() << rs << "make" << out);
    if (!p.waitForFinished(60000) || p.exitCode() != 0)
    {
        p.kill();
        if (err) *err = "The report could not be made: " + QString::fromLocal8Bit(p.readAll()).trimmed();
        return QString();
    }
    const QString dir = out + "/R36S-report";
    if (!QFileInfo(dir).isDir())
    {
        if (err) *err = "The report could not be made: " + QString::fromLocal8Bit(p.readAll()).trimmed();
        return QString();
    }
    return dir;
}

void TmTransferDialog::showMenu()
{
    if (stickTimer)
        stickTimer->stop();
    if (!listIsMenu)
    {
        fillMenu();
        list->setCurrentRow(menuRow);
    }
    state = Menu;
    title->setText("Data Transfer   -   " + (car.isEmpty() ? QString("None (FastECU-Files)") : "Car: " + TmCore::shownName(car)));
    list->show();
    finishBtn->hide();
    backBtn->hide();
    keys->setText("D-pad: choose    Y: start    B: back to Tune Manager");
    body->setText(aboutRow(list->currentRow()));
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
    // One Y press reaches the list (activated) and then this screen (keyPressEvent): once only
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    if (nowMs - lastStartMs < 400)
        return;
    lastStartMs = nowMs;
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
    menuRow = row;
    if (mode == "report-in-zip")
    {
        setReportInZip(!reportInZip());              // Y switches it; stays in the menu
        body->setText(aboutRow(row));
        return;
    }
    const QString carText = car.isEmpty() ? QString("None (FastECU-Files)") : car;
    if (beforeStart)
        beforeStart();
    if (mode == "zip-send")
    {
        if (car.isEmpty())
        {
            showText(Result, "Build Tune Report", "Pick a car in Tune Manager first (Use this car). None has no zip.", "Y / B: back");
            return;
        }
        // R36S: Build Tune Report (black screen: ECU read, [Zip] / [Full], the zip), then the drive
        showText(Busy, "Build Tune Report", "", "");   // no menu list flashing up when it closes
        TmReportDialog build(core, car, true, this, TmReportDialog::BuildReport);
        if (reportInZip())
            build.setDeviceReport([this](QString *e) { return makeReport(e); });   // none: the zip is made without it
        build.exec();
        lastStartMs = QDateTime::currentMSecsSinceEpoch();   // the Y that closed it is not a new press
        const QString zip = build.zipPath();
        if (zip.isEmpty())
        {
            showMenu();                                      // cancelled
            return;
        }
        const double mb = QFileInfo(zip).size() / 1048576.0;
        QString notes;                                       // shown on both ways out
        if (!build.hasTuneReport())
            notes += "\n\nNo ECU read in it (Skip).";
        if (!build.skippedLogs().isEmpty())
            notes += QString("\n\nNot in it: %1 older logs (listed in the zip). Use Full or Tuning files for those.")
                         .arg(build.skippedLogs().size());
        if (build.deviceReportNote() == "ok")
            notes += QString("\n\n") + REPORT_SENTENCE;
        else if (!build.deviceReportNote().isEmpty())
            notes += "\n\n" + build.deviceReportNote();
        if (mb > 24)
            notes += "\n\nOver about 25 MB is too big for most email: copy it to a PC, or use a share link.";
        const QString text = QString("The FASTECU drive holds only:\n\n    %1   (%2 MB)\n\n"
                               "1. Plug the USB-C cable into the phone / PC (the OBD cable unplugged).\n"
                               "2. On the phone / PC open the FASTECU drive and share / email the zip, or copy it off.\n"
                               "3. Eject the drive on the phone / PC.\n"
                               "4. Press B.").arg(QFileInfo(zip).fileName()).arg(mb, 0, 'f', 1) + notes;
        const QString carNow = car;
        showPick("Build Tune Report", QString("%1   (%2 MB) is ready. Where to?").arg(QFileInfo(zip).fileName())
                     .arg(mb, 0, 'f', 1) + notes,
                 QStringList() << "USB stick" << "Phone / PC (FASTECU drive)" << "Not now (the zip stays on the R36S)",
                 [this, zip, text, carNow](int r) {
            if (r == 0)
                usbSave(zip, "tune:" + carNow, "Build Tune Report");
            else if (r == 1)
                turnOn(QStringList() << "on" << "zip-send" << zip, text);
            else
                showMenu();
        });
        return;
    }
    if (mode == "report")
    {
        showText(Busy, "Send report", "Making the device report...", "");
        QString err;
        const QString dir = makeReport(&err);
        if (dir.isEmpty())
        {
            showText(Result, "Send report", err, "Y / B: back");
            return;
        }
        // One zip: R36S-report_<unit>_<date>.zip (older ones are removed)
        const QString out = QFileInfo(dir).absolutePath();
        for (const QFileInfo &old : QDir(out).entryInfoList(QStringList() << "R36S-report_*.zip", QDir::Files))
            QFile::remove(old.absoluteFilePath());
        QString host = QSysInfo::machineHostName();
        host.replace(QRegularExpression("[^A-Za-z0-9_-]"), "");
        const QString zip = out + "/R36S-report_" + (host.isEmpty() ? QString("R36S") : host) + "_"
                            + QDateTime::currentDateTime().toString("yyyy-MM-dd_HH'h'mm") + ".zip";
        QStringList files;
        QDirIterator it(dir, QDir::Files, QDirIterator::Subdirectories);
        while (it.hasNext())
            files << QDir(out).relativeFilePath(it.next());   // "R36S-report/..."
        files.sort();
        if (!TmZip::write(zip, out, files, QString(), &err))
        {
            showText(Result, "Send report", "Could not make the zip:\n" + err, "Y / B: back");
            return;
        }
        const QString text = QString("The FASTECU drive holds only:\n\n    %1   (%2 KB)\n\n"
                       "App logs, usage history and a device summary, for troubleshooting. No ROMs, car logs, "
                       "notes or pictures.\n\n"
                       "1. On the phone / PC share / email the zip, or copy it off.\n"
                       "2. Eject the drive on the phone / PC.\n"
                       "3. Press B.").arg(QFileInfo(zip).fileName()).arg(QFileInfo(zip).size() / 1024);
        showPick("Send report", QFileInfo(zip).fileName() + " is ready. Where to?",
                 QStringList() << "USB stick" << "Phone / PC (FASTECU drive)" << "Back",
                 [this, zip, text](int r) {
            if (r == 0)
                usbSave(zip, "device-report", "Send report");
            else if (r == 1)
                turnOn(QStringList() << "on" << "zip-send" << zip, text);
            else
                showMenu();
        });
        return;
    }
    if (mode == "zip-receive")
    {
        showPick("Receive zip", "Where is the zip you got?",
                 QStringList() << "USB stick" << "Phone / PC (FASTECU drive)" << "Back",
                 [this](int r) {
            if (r == 0)
                usbLoad();
            else if (r == 1)
                turnOn(QStringList() << "on" << "zip-receive",
                       "The FASTECU drive is empty.\n\n"
                       "1. On the phone / PC copy the zip you got onto the FASTECU drive.\n"
                       "2. Eject the drive on the phone / PC.\n"
                       "3. Press B: the zip is loaded (Tune Manager asks first).");
            else
                showMenu();
        });
        return;
    }
    if (mode == "tuning")
    {
        turnOn(QStringList() << "on" << "tuning",
               "The FASTECU drive holds " + (car.isEmpty() ? QString("FastECU-Files (None)") : TmCore::shownName(car) + "'s folder")
               + ": ROMs, logs, notes, logging setup (not definitions).\n\n"
               "1. Copy, change or delete files on the phone / PC.\n"
               "2. Eject the drive on the phone / PC.\n"
               "3. Press B: the changes are saved back to the R36S.");
        return;
    }
    if (mode == "defs")
    {
        const QString drive = "The FASTECUDEFS drive holds Shared/ (all definitions + logger files)"
               + (car.isEmpty() ? QString() : " and " + car + "/ if it has its own copy") + ".\n\n"
               "1. Copy, change or delete files on the phone / PC.\n"
               "2. Eject the drive on the phone / PC.\n"
               "3. Press B: the changes are saved back to the R36S.";
        showPick("Definitions", "USB stick: a definitions zip replaces all the common definitions.\n"
                 "Phone / PC: the FASTECUDEFS drive, to look at or change files.",
                 QStringList() << "USB stick (definitions zip, full replace)" << "Phone / PC (FASTECUDEFS drive)" << "Back",
                 [this, drive](int r) {
            if (r == 0)
                usbDefinitions();
            else if (r == 1)
                turnOn(QStringList() << "on" << "defs", drive);
            else
                showMenu();
        });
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
        if (enter && QDateTime::currentMSecsSinceEpoch() - lastStartMs < 400)
            return;                      // the Y that started it, not a new press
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
    case Pick:
        if (enter) { pickChoose(); return; }
        if (k == Qt::Key_Escape) { pickDone = nullptr; showMenu(); return; }
        break;                           // D-pad moves in the list
    case WaitStick:
        if (k == Qt::Key_Escape) { stickFound = nullptr; showMenu(); return; }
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

// ---------------------------------------------------------------- USB stick (R36S)

void TmTransferDialog::fillMenu()
{
    list->blockSignals(true);
    list->clear();
    for (int i = 0; i < N_KINDS; i++)
        list->addItem(KINDS[i].name);
    list->addItem("Back");
    list->blockSignals(false);
    listIsMenu = true;
    refreshToggle();
}

void TmTransferDialog::showPick(const QString &t, const QString &b, const QStringList &rows,
                                std::function<void(int)> done)
{
    state = Pick;
    pickDone = done;
    list->blockSignals(true);
    list->clear();
    list->addItems(rows);
    list->blockSignals(false);
    listIsMenu = false;
    list->setCurrentRow(0);
    list->show();
    title->setText(t);
    body->setText(b);
    keys->setText("D-pad: choose    Y: OK    B: back");
    finishBtn->hide();
    backBtn->hide();
    list->setFocus();
    lastStartMs = QDateTime::currentMSecsSinceEpoch();   // the Y that led here is not a pick
}

void TmTransferDialog::pickChoose()
{
    // One Y press reaches the list (activated) and then this screen (keyPressEvent): once only
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    if (nowMs - lastStartMs < 400)
        return;
    lastStartMs = nowMs;
    const int r = list->currentRow();
    auto done = pickDone;
    pickDone = nullptr;
    fillMenu();                          // the menu back in the (hidden) list: turnOn names the screen from it
    list->setCurrentRow(menuRow);
    if (done)
        done(r);
    else
        showMenu();
}

void TmTransferDialog::waitStick(const QString &t, const QString &why, std::function<void(const QString &)> found)
{
    const QString mp = TmUsb::mountPoint();
    if (!mp.isEmpty())
    {
        found(mp);
        return;
    }
    showText(WaitStick, t + "   -   USB stick",
             why + "\n\nPlug in the USB stick (the OBD cable unplugged).\n\nWaiting for the stick...", "B: cancel");
    stickFound = found;
    if (!stickTimer)
    {
        stickTimer = new QTimer(this);
        stickTimer->setInterval(1000);
        connect(stickTimer, &QTimer::timeout, this, [this]() {
            if (state != WaitStick)
            {
                stickTimer->stop();
                return;
            }
            const QString m = TmUsb::mountPoint();
            if (m.isEmpty())
                return;
            stickTimer->stop();
            auto f = stickFound;
            stickFound = nullptr;
            if (f)
                f(m);
        });
    }
    stickTimer->start();
}

void TmTransferDialog::stepLine(const QString &l)
{
    body->setText(body->text() + "\n    " + l);
    repaint();
    QApplication::processEvents();
}

void TmTransferDialog::usbSave(const QString &zip, const QString &key, const QString &t)
{
    const QString name = QFileInfo(zip).fileName();
    waitStick(t, name + " goes on the USB stick.", [this, zip, key, t, name](const QString &mp) {
        showText(Busy, t + "   -   USB stick", "Saving " + name + " to the USB stick...", "");
        // The zip of this kind that this R36S wrote last time: replaced, so the stick stays short.
        // Other files on the stick (the zips you get, anything else) are never touched.
        stickReplaceOlder(mp, key, name, QString());
        QString err;
        if (!TmUsb::save(zip, mp, name, [this](const QString &l) { stepLine(l); }, &err))
        {
            QString e2;
            const bool off = TmUsb::unmount(mp, &e2);
            showText(Result, t + "   -   USB stick", "Not saved:\n" + err + "\n\nThe zip is still on the R36S."
                     + (off ? QString("\n\nSafe to remove the stick.") : "\n\n" + e2), "Y / B: back");
            return;
        }
        stickRemember(key, name);
        stepLine("Unmounting the stick");
        if (!TmUsb::unmount(mp, &err))
        {
            showText(Result, t + "   -   USB stick", body->text() + "\n\nSaved, but " + err
                     + "\nWait 10 seconds before you unplug the stick.", "Y / B: back");
            return;
        }
        showText(Result, t + "   -   done", body->text() + "\n\nDone. Safe to remove the stick.\n\n"
                 "On the phone: open the stick in Files, then share / email " + name + ".", "Y / B: back");
    });
}

void TmTransferDialog::usbLoad()
{
    const QString t = "Receive zip";
    waitStick(t, "The car zip you got is loaded from the USB stick.", [this, t](const QString &mp) {
        showText(Busy, t + "   -   USB stick", "Looking at the zips on the stick...", "");
        // Only car zips are listed; anything else on the stick is left alone
        QStringList found, rows;
        for (const QString &z : TmUsb::zips(mp))
        {
            QString c, e;
            int n = 0;
            QDateTime newest;
            if (!core->peekZip(z, &c, &n, &newest, &e))
                continue;
            found << z;
            rows << QFileInfo(z).fileName() + "   (" + TmCore::shownName(c) + ", " + newest.toString("yyyy-MM-dd") + ")";
        }
        if (found.isEmpty())
        {
            QString e;
            const bool off = TmUsb::unmount(mp, &e);
            showText(Result, t + "   -   USB stick", "No car zip on the stick.\n\nPut the zip you got on the stick "
                     "itself (not in a folder), then try again." + (off ? QString("\n\nSafe to remove the stick.")
                                                                        : "\n\n" + e), "Y / B: back");
            return;
        }
        auto loadOne = [this, t, mp](const QString &z) {
            const QString name = QFileInfo(z).fileName();
            const bool ok = loader && loader(z, this);    // asks first (Y / B), then the car becomes the zip
            lastStartMs = QDateTime::currentMSecsSinceEpoch();   // the Y that closed the message is not a new press
            changedFiles = true;
            QString text, err;
            if (ok)
                text = TmUsb::remove(z, &err) ? name + " loaded, and removed from the stick." : name + " loaded. " + err;
            else
                text = name + " was not loaded: it stays on the stick.";
            text += TmUsb::unmount(mp, &err) ? QString("\n\nSafe to remove the stick.")
                                             : "\n\n" + err + "\nWait 10 seconds before you unplug the stick.";
            showText(Result, t + "   -   done", text, "Y / B: back");
        };
        if (found.size() == 1)
        {
            loadOne(found.first());
            return;
        }
        showPick(t + "   -   USB stick", "There are several car zips on the stick. Pick the one to load.",
                 rows << "Back", [this, found, loadOne, mp](int r) {
            if (r < 0 || r >= found.size())
            {
                QString e;
                TmUsb::unmount(mp, &e);
                showMenu();
                return;
            }
            loadOne(found[r]);
        });
    });
}

void TmTransferDialog::stickReplaceOlder(const QString &mp, const QString &key, const QString &name, const QString &keepName)
{
    QFile lf(core->tmDir() + "/.usb-written.txt");
    if (!lf.open(QIODevice::ReadOnly))
        return;
    for (const QString &r : QString::fromUtf8(lf.readAll()).split('\n', Qt::SkipEmptyParts))
    {
        if (r.section('\t', 0, 0) != key)
            continue;
        const QString old = r.section('\t', 1);
        if (!old.isEmpty() && old != name && old != keepName && QFileInfo::exists(mp + "/" + old))
        {
            stepLine("Removing the older " + old);
            QFile::remove(mp + "/" + old);
        }
    }
}

void TmTransferDialog::stickRemember(const QString &key, const QString &name)
{
    QFile lf(core->tmDir() + "/.usb-written.txt");
    QStringList keep;
    if (lf.open(QIODevice::ReadOnly))
    {
        for (const QString &r : QString::fromUtf8(lf.readAll()).split('\n', Qt::SkipEmptyParts))
            if (r.section('\t', 0, 0) != key)
                keep << r;
        lf.close();
    }
    keep << key + "\t" + name;
    if (lf.open(QIODevice::WriteOnly | QIODevice::Truncate))
    {
        lf.write((keep.join('\n') + "\n").toUtf8());
        lf.close();
    }
}

void TmTransferDialog::usbDefinitions()
{
    const QString t = "Definitions";
    waitStick(t, "A definitions zip from the USB stick replaces all the common definitions.", [this, t](const QString &mp) {
        showText(Busy, t + "   -   USB stick", "Looking at the zips on the stick...", "");
        QStringList found, rows;
        for (const QString &z : TmUsb::zips(mp))
        {
            int xml = 0;
            QString e;
            if (!core->isDefinitionsZip(z, &xml, &e))
                continue;
            found << z;
            rows << QFileInfo(z).fileName() + QString("   (%1 .xml)").arg(xml);
        }
        if (found.isEmpty())
        {
            QString e;
            const bool off = TmUsb::unmount(mp, &e);
            showText(Result, t + "   -   USB stick", "No definitions zip on the stick.\n\nPut the definitions zip on the "
                     "stick itself (not in a folder), then try again." + (off ? QString("\n\nSafe to remove the stick.")
                                                                             : "\n\n" + e), "Y / B: back");
            return;
        }
        auto confirm = [this, t, mp](const QString &z) {
            showPick(t + "   -   USB stick", QFileInfo(z).fileName() + "\n\nAll the common definitions "
                     "(FastECU-Files/definitions) become what is in this zip. The ones on the R36S now are saved to the "
                     "stick first as a backup zip: load that one the same way to go back.\n"
                     "Cars' own (Custom) definitions are not touched.",
                     QStringList() << "Replace the definitions" << "Back", [this, z, mp](int r) {
                if (r != 0)
                {
                    QString e;
                    TmUsb::unmount(mp, &e);
                    showMenu();
                    return;
                }
                usbDefsReplace(z, mp);
            });
        };
        if (found.size() == 1)
        {
            confirm(found.first());
            return;
        }
        showPick(t + "   -   USB stick", "There are several definitions zips on the stick (newest first). Pick one.",
                 rows << "Back", [this, found, confirm, mp](int r) {
            if (r < 0 || r >= found.size())
            {
                QString e;
                TmUsb::unmount(mp, &e);
                showMenu();
                return;
            }
            confirm(found[r]);
        });
    });
}

void TmTransferDialog::usbDefsReplace(const QString &zip, const QString &mp)
{
    const QString t = "Definitions";
    const QString name = QFileInfo(zip).fileName();
    showText(Busy, t + "   -   USB stick", "Replacing the definitions with " + name + "...", "");
    // 1. A backup of the definitions on the R36S now, on the stick (only the newest backup is kept there)
    const QString defs = core->filesRoot() + "/definitions";
    QStringList files;
    QDirIterator it(defs, QDir::Files, QDirIterator::Subdirectories);
    while (it.hasNext())
        files << QDir(defs).relativeFilePath(it.next());
    files.sort();
    QString err, backupNote;
    if (!files.isEmpty())
    {
        stepLine(QString("Making the backup zip (%1 files)").arg(files.size()));
        QString host = QSysInfo::machineHostName();
        host.replace(QRegularExpression("[^A-Za-z0-9_-]"), "");
        QString bname = "Definitions-backup_" + (host.isEmpty() ? QString("R36S") : host) + "_"
                        + QDateTime::currentDateTime().toString("yyyy-MM-dd_HH'h'mm") + ".zip";
        if (bname == name)                                // going back to a backup made this minute
            bname.replace(".zip", "_2.zip");
        const QString tmpZip = core->tmDir() + "/.definitions-backup.zip";
        QFile::remove(tmpZip);
        if (!TmZip::write(tmpZip, defs, files, "definitions/", &err))
            backupNote = "No backup zip could be made (" + err + ").";
        else
        {
            stickReplaceOlder(mp, "definitions-backup", bname, name);   // never the zip being loaded
            if (TmUsb::save(tmpZip, mp, bname, [this](const QString &l) { stepLine(l); }, &err))
            {
                stickRemember("definitions-backup", bname);
                backupNote = "Backup of the old ones on the stick: " + bname;
            }
            else
                backupNote = "No backup on the stick (" + err + ").";
        }
        QFile::remove(tmpZip);
    }
    // 2. The new definitions (the old folder goes to the R36S's Recycle-Bin in one piece)
    stepLine("Putting the new definitions in place");
    int n = 0;
    if (!core->receiveDefinitions(zip, &n, &err))
    {
        QString e2;
        const bool off = TmUsb::unmount(mp, &e2);
        showText(Result, t + "   -   USB stick", body->text() + "\n\nNot replaced:\n" + err
                 + (off ? QString("\n\nSafe to remove the stick.") : "\n\n" + e2), "Y / B: back");
        return;
    }
    changedFiles = true;
    // 3. The zip is used: off the stick
    stepLine("Removing " + name + " from the stick");
    QString e2;
    const bool removed = TmUsb::remove(zip, &e2);
    stepLine("Unmounting the stick");
    QString e3;
    const bool off = TmUsb::unmount(mp, &e3);
    showText(Result, t + "   -   done", body->text()
             + QString("\n\nDone: %1 definition files in place. The old ones are also in the R36S's Recycle-Bin.").arg(n)
             + (backupNote.isEmpty() ? QString() : "\n" + backupNote)
             + (removed ? QString() : "\n" + e2)
             + (off ? QString("\n\nSafe to remove the stick.") : "\n\n" + e3 + "\nWait 10 seconds before you unplug the stick."),
             "Y / B: back");
}
