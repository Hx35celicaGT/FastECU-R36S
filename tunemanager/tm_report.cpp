// Tune Manager - ECU screens (black terminal view): Read ECU and Build Tune Report. See tm_report.h.
#include "tm_report.h"

#include <QApplication>
#include <QCursor>
#include <QBoxLayout>
#include <QCoreApplication>
#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFontDatabase>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QLabel>
#include <QPlainTextEdit>
#include <QProcess>
#include <QScrollBar>
#include <QTextCursor>
#include <QUrl>

// ---------------------------------------------------------------- finding ecuReader

bool TmReportDialog::findEcuReader(QString *program, QStringList *preArgs, QString *err)
{
    preArgs->clear();
    const QString env = qEnvironmentVariable("TM_ECUREADER");
    if (!env.isEmpty())
    {
        if (QFileInfo(env).isExecutable()) { *program = env; return true; }
        if (err) *err = "TM_ECUREADER is set but not a program: " + env;
        return false;
    }
    // R36S: Tune Manager runs as app/lib/ld-linux-aarch64.so.1 ... app/tunemanager, so this process's
    // program is the loader. ecuReader is app/ecureader and goes through the same loader + libraries.
    const QString self = QFile::symLinkTarget("/proc/self/exe");
    if (QFileInfo(self).fileName().startsWith("ld-linux"))
    {
        const QString app = QFileInfo(QFileInfo(self).absolutePath()).absolutePath();
        const QString er = app + "/ecureader";
        if (!QFileInfo::exists(er))
        {
            if (err) *err = "ecuReader not found: " + er;
            return false;
        }
        *program = self;
        *preArgs << "--library-path" << app + "/lib" << er;
        return true;
    }
    // PC: next to tunemanager, or the build folder in the source tree
    const QString here = QCoreApplication::applicationDirPath();
    const QStringList tries = QStringList()
        << here + "/ecureader"
        << QDir::cleanPath(here + "/../../ecureader/build/ecureader")
        << QDir::homePath() + "/FastECU-pc/ecureader/build/ecureader";
    for (const QString &t : tries)
        if (QFileInfo(t).isExecutable())
        {
            *program = t;
            return true;
        }
    if (err) *err = "ecuReader not found. Looked in:\n  " + tries.join("\n  ");
    return false;
}

// ---------------------------------------------------------------- screen

TmReportDialog::TmReportDialog(TmCore *c, const QString &carName, bool r36s, QWidget *parent, Mode m)
    : QDialog(parent), core(c), car(carName), mode(m)
{
    setWindowTitle(m == BuildReport ? "Build Tune Report" : "Read ECU");
    setStyleSheet("QDialog { background: black; }");
    QVBoxLayout *lay = new QVBoxLayout(this);
    lay->setContentsMargins(8, 6, 8, 6);
    QFont mono = QFontDatabase::systemFont(QFontDatabase::FixedFont);
    mono.setPixelSize(r36s ? 11 : 15);           // px: R36S 640 px wide shows about 100 characters (knock table)
    title = new QLabel;
    title->setStyleSheet("color: white; background: black;");
    QFont tf = mono;
    tf.setBold(true);
    title->setFont(tf);
    lay->addWidget(title);
    screen = new QPlainTextEdit;
    screen->setReadOnly(true);
    screen->setLineWrapMode(QPlainTextEdit::NoWrap);
    screen->setFocusPolicy(Qt::NoFocus);          // keys come to the dialog
    screen->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);   // Left / Right choose, not scroll
    screen->setFont(mono);
    screen->setStyleSheet("QPlainTextEdit { color: white; background: black; border: none; }");
    lay->addWidget(screen, 1);
    choiceBar = new QLabel;
    choiceBar->setFont(mono);
    choiceBar->setTextFormat(Qt::RichText);
    choiceBar->setStyleSheet("color: white; background: black;");
    lay->addWidget(choiceBar);
    QLabel *keys = new QLabel(r36s ? "Left / Right: choose    Y / A: OK    B: back    Up / Down: scroll"
                                   : "Left / Right: choose    Enter: OK    Esc: back    Up / Down: scroll");
    keys->setFont(mono);
    keys->setStyleSheet("color: gray; background: black;");
    lay->addWidget(keys);
    setFocusPolicy(Qt::StrongFocus);
    onR36s = r36s;
    quietUntilMs = QDateTime::currentMSecsSinceEpoch() + 400;
    screen->viewport()->installEventFilter(this);
    choiceBar->installEventFilter(this);
    title->installEventFilter(this);
    if (r36s)
    {
        // R36S: no mouse pointer on this screen (A still works as OK). For the whole app while it is
        // open, put back in the destructor: a per-window hidden pointer stayed hidden after closing.
        QApplication::setOverrideCursor(Qt::BlankCursor);
        hidPointer = true;
    }
    if (mode == BuildReport)
        showBuildStart();
    else
        showMenu();
    if (r36s)
        setWindowState(Qt::WindowFullScreen);
    else
        resize(820, 560);
}

TmReportDialog::~TmReportDialog()
{
    if (hidPointer)
    {
        QApplication::restoreOverrideCursor();      // R36S: the pointer comes back
        QCursor::setPos(QCursor::pos());             // and is drawn again where it was
    }
    if (proc && proc->state() != QProcess::NotRunning)
    {
        proc->kill();
        proc->waitForFinished(2000);
    }
}

void TmReportDialog::showMenu()
{
    title->setText("Read ECU   -   " + TmCore::shownName(car));
    lines.clear();
    lines << "" << "Plug the OBD cable (Tactrix) into the car and turn the key ON."
          << "FastECU must be closed: only one program can use the Tactrix."
          << ""
          << "Codes      trouble codes: Subaru (current + memorized) and OBD2, freeze frame"
          << "Learning   learned values: IAM, A/F learning A-D, fine knock table, warm runs"
          << ""
          << "Read only: nothing in the ECU is changed or cleared.";
    stepLine = -1;
    atMenu = true;
    redraw();
    setChoices(QStringList() << "Codes" << "Learning" << "Back");
}

QString TmReportDialog::tuneReportDir() const
{
    return core->carDir(car) + "/export/tune_report";
}

bool TmReportDialog::busy() const
{
    return busyZip || (proc && proc->state() != QProcess::NotRunning);
}

// Build Tune Report: first screen
void TmReportDialog::showBuildStart()
{
    title->setText("Build Tune Report   -   " + TmCore::shownName(car));
    lines.clear();
    lines << "" << "Please connect OBD device: the Tactrix in the car, key ON, FastECU closed."
          << ""
          << "Ready    read the ECU (learned values, codes, freeze frame), then the zip"
          << "Skip     no ECU read: the zip with the car's files only (as Send zip)"
          << "Cancel   back"
          << ""
          << "Read only: nothing in the ECU is changed or cleared.";
    stepLine = -1;
    atMenu = true;
    redraw();
    setChoices(QStringList() << "Ready" << "Skip" << "Cancel");
}

// Build Tune Report: after the read (or Skip)
void TmReportDialog::askZipKind()
{
    lines << "";
    if (tuneReportOk && onR36s)
        lines << "ECU read done. Unplug the OBD cable now: the USB-C port is needed for the USB stick or the phone.";
    lines << QString("Send zip:  Zip = at most %1 MB for email (all ROMs, then the newest logs; the rest listed)")
                 .arg(ZIP_LIMIT / 1048576)
          << "           Full = everything";
    redraw();
    quietUntilMs = QDateTime::currentMSecsSinceEpoch() + 400;
    setChoices(QStringList() << "Zip" << "Full" << "Cancel");
}

// Build Tune Report: the zip (the car + tune_report/ + device report)
void TmReportDialog::buildZip(bool full)
{
    busyZip = true;
    setChoices(QStringList() << "Working...");
    lines << "";
    TmCore::SendOptions opt;
    if (deviceReport)
    {
        lines << stepText("Building>device report", 0);
        stepLine = lines.size() - 1;
        redraw();
        QApplication::processEvents();
        QString err;
        opt.reportDir = deviceReport(&err);
        lines[stepLine] = opt.reportDir.isEmpty() ? stepText("Building>device report", -1, "FAILED  " + err)
                                                  : stepText("Building>device report", 100, "OK");
        devNote = opt.reportDir.isEmpty() ? "No device report in it: " + err : QString("ok");
    }
    lines << stepText("Loading>project files", 0);
    stepLine = lines.size() - 1;
    redraw();
    QApplication::processEvents();
    const int nFiles = core->zipFilesOf(car).size();
    lines[stepLine] = stepText("Loading>project files", 100, QString("OK  %1 files").arg(nFiles));
    if (tuneReportOk)
        opt.tuneReportDir = tuneReportDir();
    opt.maxBytes = full ? 0 : ZIP_LIMIT;
    lines << stepText("Building>tune report", 0);
    stepLine = lines.size() - 1;
    redraw();
    QApplication::processEvents();
    int lastPct = -1;
    opt.progress = [this, &lastPct](qint64 done, qint64 total) {
        const int pct = total > 0 ? int(done * 100 / total) : 100;
        if (pct == lastPct)
            return;
        lastPct = pct;
        lines[stepLine] = stepText("Building>tune report", pct);
        redraw();
        QApplication::processEvents();     // the screen moves; keys are ignored while busyZip
    };
    QString path, err;
    const bool ok = core->sendZip(car, &path, &err, opt, &skipped);
    busyZip = false;
    if (!ok)
    {
        lines[stepLine] = stepText("Building>tune report", -1, "FAILED  " + err);
        redraw();
        quietUntilMs = QDateTime::currentMSecsSinceEpoch() + 400;
        setChoices(QStringList() << "Try again" << "Cancel");
        lastArgs = QStringList() << (full ? "zip-full" : "zip-small");
        return;
    }
    zip = path;
    const double mb = QFileInfo(zip).size() / 1048576.0;
    lines[stepLine] = stepText("Building>tune report", 100, QString("OK  %1 MB").arg(mb, 0, 'f', 1));
    lines << "" << "Zip ready:  " + QFileInfo(zip).fileName();
    if (!skipped.isEmpty())
        lines << QString("Not in it:  %1 older logs (listed in tune_report/not_in_this_zip.txt in the zip)")
                     .arg(skipped.size());
    if (!tuneReportOk)
        lines << "No ECU read in it (Skip).";
    if (mb > 24 && !onR36s)
        lines << "Over about 25 MB is too big for most email: use a share link, or Zip.";
    redraw();
    quietUntilMs = QDateTime::currentMSecsSinceEpoch() + 400;
    if (onR36s)
    {
        // R36S: straight on to the FASTECU drive (Data Transfer shows the steps)
        QApplication::processEvents();
        QDialog::accept();
        return;
    }
    setChoices(QStringList() << "Open folder" << "Done", 1);
}

void TmReportDialog::setChoices(const QStringList &c, int sel)
{
    choices = c;
    choice = qBound(0, sel, qMax(0, c.size() - 1));
    drawChoices();
}

void TmReportDialog::drawChoices()
{
    QString h;
    for (int i = 0; i < choices.size(); i++)
    {
        const QString t = "[" + choices.at(i).toHtmlEscaped() + "]";
        h += i == choice ? "<span style='background:white; color:black;'>&nbsp;" + t + "&nbsp;</span>"
                         : "&nbsp;" + t + "&nbsp;";
        h += "&nbsp;&nbsp;&nbsp;";
    }
    choiceBar->setText(h);
}

void TmReportDialog::redraw()
{
    screen->setPlainText(lines.join("\n"));
    screen->moveCursor(QTextCursor::End);          // always show the newest line
    screen->ensureCursorVisible();
    screen->horizontalScrollBar()->setValue(0);    // lines always from their start
}

QString TmReportDialog::stepText(const QString &name, int pct, const QString &tail)
{
    const QString p = pct < 0 ? QString("    ") : QString("%1%").arg(pct, 3);
    return QString("%1 [%2] %3").arg(name, -26).arg(p).arg(tail).trimmed();
}

// ---------------------------------------------------------------- actions

void TmReportDialog::act(const QString &what)
{
    if (busy())
        return;                           // busy: wait (B stops ecuReader, see keyPressEvent)
    if (mode == BuildReport)
    {
        if (what == "Ready")
        {
            QDir(tuneReportDir()).removeRecursively();      // a new one each time
            runEcuReader(QStringList() << "--report" << tuneReportDir());
        }
        else if (what == "Skip")
        {
            tuneReportOk = false;
            atMenu = false;
            askZipKind();
        }
        else if (what == "Zip" || what == "Full")
            buildZip(what == "Full");
        else if (what == "Try again")
        {
            if (lastArgs.value(0) == "zip-full" || lastArgs.value(0) == "zip-small")
                buildZip(lastArgs.value(0) == "zip-full");
            else
                runEcuReader(lastArgs);
        }
        else if (what == "Open folder")
            QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo(zip).absolutePath()));
        else if (what == "Done")
            QDialog::accept();
        else                              // Cancel / Back (B)
        {
            if (!zip.isEmpty())
                QDialog::accept();        // the zip is made: B = done
            else
                QDialog::reject();
        }
        return;
    }
    if (what == "Back" || what == "Cancel")
    {
        if (!atMenu)
        {
            showMenu();                   // from a result: back to the menu
            return;
        }
        QDialog::accept();
        return;
    }
    if (what == "Codes")
        runEcuReader(QStringList() << "--dtc");
    else if (what == "Learning")
        runEcuReader(QStringList() << "--learned");
    else if (what == "Again" || what == "Try again")
        runEcuReader(lastArgs);
}

void TmReportDialog::runEcuReader(const QStringList &modeArgs)
{
    QString program, err;
    QStringList args;
    lastArgs = modeArgs;
    anyFail = false;
    atMenu = false;
    lines.clear();
    lines << "";
    stepLine = -1;
    if (mode == BuildReport)
        title->setText("Build Tune Report   -   " + TmCore::shownName(car));
    else
        title->setText(QString("Read ECU   -   %1   -   %2").arg(TmCore::shownName(car))
                       .arg(modeArgs.value(0) == "--dtc" ? "Codes" : "Learning"));
    if (!findEcuReader(&program, &args, &err))
    {
        lines << err;
        redraw();
        setChoices(mode == BuildReport ? QStringList() << "Skip" << "Cancel" : QStringList() << "Back");
        return;
    }
    args << "--car" << core->carDir(car) << modeArgs << "--progress-lines";
    if (proc)
        proc->deleteLater();
    proc = new QProcess(this);
    proc->setProcessChannelMode(QProcess::MergedChannels);
    outBuf.clear();
    connect(proc, &QProcess::readyReadStandardOutput, this, [this]() {
        outBuf += proc->readAllStandardOutput();
        int k;
        while ((k = outBuf.indexOf('\n')) >= 0)
        {
            onLine(QString::fromUtf8(outBuf.left(k)).remove('\r'));
            outBuf.remove(0, k + 1);
        }
    });
    connect(proc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
            [this](int code, QProcess::ExitStatus st) {
        if (!outBuf.isEmpty())
            onLine(QString::fromUtf8(outBuf).remove('\r'));
        outBuf.clear();
        finished(st == QProcess::NormalExit ? code : -1);
    });
    connect(proc, &QProcess::errorOccurred, this, [this, program](QProcess::ProcessError e) {
        if (e == QProcess::FailedToStart)
        {
            lines << "Could not start " + program;
            redraw();
            setChoices(mode == BuildReport ? QStringList() << "Skip" << "Cancel" : QStringList() << "Back");
        }
    });
    setChoices(QStringList() << "Working...");
    redraw();
    proc->start(program, args);
}

// One line from ecuReader: @step / @pct / @ok / @fail draw the step line, anything else is result text
void TmReportDialog::onLine(const QString &line)
{
    if (line.startsWith("@step "))
    {
        stepName = line.mid(6).trimmed();
        lines << stepText(stepName, 0);
        stepLine = lines.size() - 1;
    }
    else if (line.startsWith("@pct ") && stepLine >= 0)
        lines[stepLine] = stepText(stepName, line.mid(5).trimmed().toInt());
    else if (line.startsWith("@ok") && stepLine >= 0)
    {
        lines[stepLine] = stepText(stepName, 100, "OK  " + line.mid(3).trimmed());
        stepLine = -1;
    }
    else if (line.startsWith("@fail") && stepLine >= 0)
    {
        lines[stepLine] = stepText(stepName, -1, "FAILED  " + line.mid(5).trimmed());
        stepLine = -1;
        anyFail = true;
    }
    else if (!line.startsWith("@"))
        lines << line;
    redraw();
}

void TmReportDialog::finished(int code)
{
    if (code == 1)
        lines << "" << "No Tactrix: plug the OBD cable into the R36S / PC, then Try again.";
    else if (code == 2)
        lines << "" << "The ECU did not answer: key ON? FastECU closed? Then Try again.";
    else if (code < 0)
        lines << "" << "ecuReader stopped.";
    redraw();
    quietUntilMs = QDateTime::currentMSecsSinceEpoch() + 400;
    if (mode == BuildReport)
    {
        // 0 = all read, 3 = something not read (the report says what): both go in the zip
        if (code == 0 || code == 3)
        {
            tuneReportOk = true;
            askZipKind();
        }
        else
            setChoices(QStringList() << "Try again" << "Skip" << "Cancel");
        return;
    }
    if (code == 0 || code == 3)
        setChoices(QStringList() << "Again" << "Back", 1);
    else
        setChoices(QStringList() << "Try again" << "Back");
}

// ---------------------------------------------------------------- keys

void TmReportDialog::keyPressEvent(QKeyEvent *e)
{
    const int k = e->key();
    const bool isBusy = busy();
    const bool readerRuns = proc && proc->state() != QProcess::NotRunning;
    if (k == Qt::Key_Left || k == Qt::Key_Right)
    {
        if (!isBusy && !choices.isEmpty())
        {
            choice = (choice + (k == Qt::Key_Right ? 1 : choices.size() - 1)) % choices.size();
            drawChoices();
        }
        return;
    }
    if (k == Qt::Key_Up || k == Qt::Key_Down || k == Qt::Key_PageUp || k == Qt::Key_PageDown)
    {
        QScrollBar *v = screen->verticalScrollBar();
        const int step = (k == Qt::Key_PageUp || k == Qt::Key_PageDown) ? v->pageStep() : 3 * v->singleStep();
        v->setValue(v->value() + ((k == Qt::Key_Up || k == Qt::Key_PageUp) ? -step : step));
        return;
    }
    if (k == Qt::Key_Return || k == Qt::Key_Enter)
    {
        if (QDateTime::currentMSecsSinceEpoch() - quietUntilMs < 0)
            return;                       // the Y that opened the screen / ended the read, not a new press
        if (!isBusy && !choices.isEmpty())
            act(choices.at(choice));
        return;
    }
    if (k == Qt::Key_Escape)
    {
        if (readerRuns)
        {
            proc->kill();                 // read only: stopping it changes nothing in the ECU
            return;
        }
        if (isBusy)
            return;                       // the zip is being written: wait
        act("Back");
        return;
    }
    QDialog::keyPressEvent(e);
}

void TmReportDialog::mousePressEvent(QMouseEvent *e)
{
    // R36S: A is a mouse click wherever the pointer is: OK on the chosen item
    Q_UNUSED(e)
    if (!onR36s)
        return;                           // PC: a click (or the touch pad) never moves it on
    if (!busy() && !choices.isEmpty() && QDateTime::currentMSecsSinceEpoch() - quietUntilMs >= 0)
        act(choices.at(choice));
}

bool TmReportDialog::eventFilter(QObject *obj, QEvent *ev)
{
    if (ev->type() == QEvent::MouseButtonPress)
    {
        mousePressEvent(static_cast<QMouseEvent *>(ev));
        return true;
    }
    return QDialog::eventFilter(obj, ev);
}

void TmReportDialog::reject()
{
    if (busy())
        return;                           // never closed while ecuReader runs or the zip is written
    QDialog::reject();
}
