// rh_window.cpp - see rh_window.h
// Buttons (R36S standard): D-pad = move, Y (Enter) = choose / start / next, B (Esc) = back / stop,
// Select (Space) = skip an optional step. Select + Start held = emergency exit (gamepad helper).
#include "rh_window.h"
#include "rh_engine.h"
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QKeyEvent>
#include <QLabel>
#include <QListWidget>
#include <QPlainTextEdit>
#include <QProcess>
#include <QCoreApplication>
#include <QDirIterator>
#include <QProgressBar>
#include <QScrollBar>
#include <QSettings>
#include <QStackedWidget>
#include <QThread>
#include <QVBoxLayout>

static QLabel *label(const QString &t, int px, bool bold = false, bool wrap = true)
{
    QLabel *l = new QLabel(t);
    l->setWordWrap(wrap);
    QFont f = l->font();
    f.setPixelSize(px);
    f.setBold(bold);
    l->setFont(f);
    return l;
}

// ================================================================ RhAsk
RhAsk::RhAsk(QWidget *parent, const QString &title, const QString &text, const QString &yes, const QString &no)
    : QDialog(parent)
{
    setWindowTitle(title);
    QVBoxLayout *l = new QVBoxLayout(this);
    l->addWidget(label(title, 20, true));
    l->addWidget(label(text, 16));
    l->addSpacing(10);
    l->addWidget(label(yes + "      " + no, 15, true));
    setMinimumWidth(520);
}

void RhAsk::keyPressEvent(QKeyEvent *e)
{
    if (e->key() == Qt::Key_Return || e->key() == Qt::Key_Enter) accept();
    else if (e->key() == Qt::Key_Escape) reject();
}

bool RhAsk::ask(QWidget *parent, const QString &title, const QString &text, const QString &yes, const QString &no)
{
    RhAsk a(parent, title, text, yes, no);
    return a.exec() == QDialog::Accepted;
}

// ================================================================ window
RhWindow::RhWindow(const QString &filesDir, const QString &port, bool simulate, bool onR36s, const QString &xfer)
    : root(QDir(filesDir).absoluteFilePath("ramtest")), portName(port), transferScript(xfer), sim(simulate), r36s(onR36s)
{
    QDir().mkpath(root + "/setups");
    QDir().mkpath(root + "/runs");
    QDir().mkpath(root + "/results");
    setWindowTitle("RAM Hole Finder");
    setFocusPolicy(Qt::StrongFocus);
    QFont f = font();
    f.setPixelSize(16);
    setFont(f);
    stack = new QStackedWidget;
    QVBoxLayout *l = new QVBoxLayout(this);
    l->setContentsMargins(10, 8, 10, 8);
    l->addWidget(stack);
    buildHome();
    buildSetups();
    buildStep();
    buildResults();
    buildTransfer();
    collectIncoming();            // setup zips a power-off / crash left in Tune Manager's .incoming
    QString cur = QString::fromUtf8(rhReadFile(root + "/current.txt")).trimmed();
    QString err;
    if (!cur.isEmpty() && QFile::exists(cur))
        useSetup(cur, &err);
    refreshHome();
    showPage(Home);
}

RhWindow::~RhWindow() { stopEngine(); }

void RhWindow::showPage(Page p)
{
    stack->setCurrentIndex(int(p));
    if (p == Home) homeList->setFocus();
    else if (p == Setups) setupList->setFocus();
    else setFocus();
}

// ---------------------------------------------------------------- home
void RhWindow::buildHome()
{
    QWidget *w = new QWidget;
    QVBoxLayout *l = new QVBoxLayout(w);
    l->addWidget(label("RAM Hole Finder", 24, true));
    homeInfo = label("", 15);
    l->addWidget(homeInfo);
    homeList = new QListWidget;
    QFont f = homeList->font();
    f.setPixelSize(20);
    homeList->setFont(f);
    homeList->setFocusPolicy(Qt::StrongFocus);
    homeList->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    homeList->setTextElideMode(Qt::ElideRight);
    l->addWidget(homeList, 1);
    homeHint = label("D-pad = move    Y (Enter) = choose    B (Esc) = quit", 14, true);
    l->addWidget(homeHint);
    stack->addWidget(w);
    // Enter on the list is passed up to keyPressEvent (the list ignores it after "activated")
}

void RhWindow::refreshHome()
{
    int row = qMax(0, homeList->currentRow());
    homeList->clear();
    if (!haveSetup)
    {
        homeInfo->setText(transferScript.isEmpty()
                              ? QString("No setup loaded. Tune Manager > Data Transfer > Tuning files: copy the RAMTEST_...zip "
                                        "you were sent onto the FASTECU drive, then choose Load setup here.")
                              : QString("No setup loaded. Choose Receive setup zip, plug the R36S into the phone / PC and "
                                        "copy the RAMTEST_...zip you were sent onto the FASTECU drive."));
        if (!transferScript.isEmpty()) homeList->addItem("Receive setup zip (USB)");
        homeList->addItem("Load setup");
        homeList->addItem("Quit");
        homeList->setCurrentRow(0);
        return;
    }
    RhState st;
    st.load(runDir() + "/state.json");
    int fills = setup.fillZones().size(), bytes = 0;
    for (const RhZone &z : setup.fillZones()) bytes += z.size();
    QString info = QString("Setup %1   ROM %2   ECU %3\n%4 zones to test (%5 bytes)%6")
                       .arg(setup.setupId, setup.romId, setup.ecuIds.join(", ")).arg(fills).arg(bytes)
                       .arg(sim ? "   [SIMULATED ECU: practice, no car]" : "");
    if (st.o.value("fill").toObject().value("active").toBool())
        info += "\nTest pattern is in the ECU: do Key OFF + clear check (Run or Write).";
    homeInfo->setText(info);
    const char *names[3] = { "Run RAM Hole", "Read RAM Hole", "Write RAM Hole" };
    const char *what[3] = { "all steps", "only reads", "pattern + checks" };
    for (int m = 0; m < 3; m++)
    {
        QList<int> s = stepsFor(Mode(m));
        int n = nextStep(s);
        QString state = n < 0 ? "done" : QString("next %1/%2").arg(s.indexOf(n) + 1).arg(s.size());
        homeList->addItem(QString("%1   (%2, %3)").arg(names[m], what[m], state));
    }
    homeList->addItem("Results");
    if (!transferScript.isEmpty())
    {
        homeList->addItem("Send results zip (USB)");
        homeList->addItem("Receive setup zip (USB)");
    }
    homeList->addItem("Load setup");
    homeList->addItem("Quit");
    homeList->setCurrentRow(qMin(row, homeList->count() - 1));
}

// ---------------------------------------------------------------- setups
void RhWindow::buildSetups()
{
    QWidget *w = new QWidget;
    QVBoxLayout *l = new QVBoxLayout(w);
    l->addWidget(label("Load setup", 22, true));
    setupList = new QListWidget;
    setupList->setFocusPolicy(Qt::StrongFocus);
    setupList->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    setupList->setTextElideMode(Qt::ElideRight);
    l->addWidget(setupList, 1);
    setupInfo = label("", 15);
    l->addWidget(setupInfo);
    l->addWidget(label("D-pad = move    Y (Enter) = use this setup    B (Esc) = back", 14, true));
    stack->addWidget(w);
    connect(setupList, &QListWidget::currentRowChanged, this, [this](int r) { setupHighlighted(r); });
}

void RhWindow::refreshSetups()
{
    setupList->clear();
    setupPaths.clear();
    collectIncoming();
    // new zips: in ramtest/ and on the top level of FastECU-Files
    QStringList zips;
    QStringList where = QStringList() << root << filesDir();
    const QString car = carDir();
    if (!car.isEmpty())
        where << car << car + "/import";
    for (const QString &d : where)
        for (const QString &z : QDir(d).entryList(QStringList() << "RAMTEST_*.zip", QDir::Files, QDir::Time))
            zips << d + "/" + z;
    for (const QString &z : zips)
    {
        setupList->addItem("New: " + QFileInfo(z).fileName());
        setupPaths << z;
    }
    for (const QString &d : QDir(root + "/setups").entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Time))
    {
        QString sj = root + "/setups/" + d + "/setup.json";
        if (!QFile::exists(sj)) continue;
        setupList->addItem(d + (haveSetup && setup.setupId == d ? "   (in use)" : ""));
        setupPaths << sj;
    }
    if (setupPaths.isEmpty())
        setupInfo->setText("No setups found. Tune Manager > Data Transfer > Tuning files, copy the RAMTEST_...zip "
                           "onto the FASTECU drive (top or import folder), B to save it back, then come back here.");
    setupList->setCurrentRow(0);
    setupHighlighted(0);
}

void RhWindow::setupHighlighted(int row)
{
    if (row < 0 || row >= setupPaths.size()) return;
    const QString p = setupPaths.at(row);
    if (p.endsWith(".zip"))
    {
        setupInfo->setText("A setup zip that has not been loaded yet. Y loads it (it is checked first).");
        return;
    }
    RhSetup s;
    QString err;
    if (!s.load(p, &err)) { setupInfo->setText(err); return; }
    int bytes = 0;
    for (const RhZone &z : s.fillZones()) bytes += z.size();
    setupInfo->setText(QString("ROM %1   ECU %2   made %3\n%4 zones to test, %5 bytes, %6 steps")
                           .arg(s.romId, s.ecuIds.join(", "), s.created).arg(s.fillZones().size()).arg(bytes).arg(s.plan.size()));
}

bool RhWindow::importZip(const QString &zip, QString *err)
{
    QList<QPair<QString, QByteArray> > e;
    if (!RhZip::read(zip, &e, err)) return false;
    QByteArray sj, man, readme;
    for (const QPair<QString, QByteArray> &x : e)
    {
        if (x.first == "ramtest/setup.json") sj = x.second;
        else if (x.first == "ramtest/manifest.txt") man = x.second;
        else if (x.first == "ramtest/README-owner.txt") readme = x.second;
    }
    if (sj.isEmpty()) { *err = "Not a RAM test setup zip (no ramtest/setup.json)."; return false; }
    const QString sha = QString::fromLatin1(QCryptographicHash::hash(sj, QCryptographicHash::Sha256).toHex());
    if (!man.isEmpty() && !QString::fromUtf8(man).contains(sha)) { *err = "The setup in this zip was changed after it was made (sha256 does not match)."; return false; }
    const QString tmp = root + "/setups/.import/setup.json";
    rhWriteFile(tmp, sj);
    RhSetup s;
    if (!s.load(tmp, err)) return false;
    QStringList pr = s.problems();
    if (!pr.isEmpty()) { *err = "This setup is not safe to use:\n- " + pr.join("\n- "); return false; }
    const QString dir = root + "/setups/" + s.setupId;
    rhWriteFile(dir + "/setup.json", sj);
    if (!readme.isEmpty()) rhWriteFile(dir + "/README-owner.txt", readme);
    if (!man.isEmpty()) rhWriteFile(dir + "/manifest.txt", man);
    QDir(root + "/setups/.import").removeRecursively();
    QFile::remove(dir + "/" + QFileInfo(zip).fileName());
    QFile::rename(zip, dir + "/" + QFileInfo(zip).fileName());   // so it is not listed as new again
    return useSetup(dir + "/setup.json", err);
}

bool RhWindow::useSetup(const QString &setupJson, QString *err)
{
    RhSetup s;
    if (!s.load(setupJson, err)) return false;
    QStringList pr = s.problems();
    if (!pr.isEmpty()) { *err = "This setup is not safe to use:\n- " + pr.join("\n- "); return false; }
    setup = s;
    haveSetup = true;
    rhWriteFile(root + "/current.txt", setupJson.toUtf8());
    QDir().mkpath(runDir());
    startEngine();
    return true;
}

// ---------------------------------------------------------------- engine
// Tune Manager's active car: FastECU-Files/TuneManager/tunemanager.ini [General] active=<car>.
// Tune Manager > Data Transfer > Tuning files shows THAT car's folder on the FASTECU drive, so the
// setup zip arrives there (top level or import/) and the results zip must go to its export/.
QString RhWindow::filesDir() const { return QFileInfo(root).absolutePath(); }

QString RhWindow::carDir() const
{
    QSettings s(filesDir() + "/TuneManager/tunemanager.ini", QSettings::IniFormat);
    // Tune Manager writes "General/active" (Qt saves that as [%General]); a hand-made file with
    // [General] active=... reads back as plain "active"
    QString car = s.value("General/active").toString().trimmed();
    if (car.isEmpty())
        car = s.value("active").toString().trimmed();
    if (car.isEmpty() || car.contains('/') || car.contains(".."))
        return QString();
    const QString d = filesDir() + "/TuneManager/" + car;
    return QFile::exists(d + "/car.ini") ? d : QString();
}

QString RhWindow::runDir() const { return root + "/runs/" + setup.setupId + (sim ? "-practice" : ""); }

void RhWindow::startEngine()
{
    stopEngine();
    thread = new QThread;
    engine = new RhEngine(setup, runDir(), portName, sim);
    engine->moveToThread(thread);
    connect(thread, &QThread::finished, engine, &QObject::deleteLater);
    connect(engine, &RhEngine::log, this, [this](const QString &l) { logLine(l); });
    connect(engine, &RhEngine::progress, this, [this](int pm, const QString &t) {
        stepBar->setValue(pm);
        stepStatus->setText(t);
    });
    connect(engine, &RhEngine::phase, this, [this](const QString &now, const QString &next) {
        phaseNext = next;
        stepPhase->setText("Phase now: " + now.toUpper() + (next.isEmpty() ? QString() : "      next: " + next));
        stepHint->setText(next.isEmpty() ? "B (Esc) = stop the check"
                                         : QString("Y (Enter) = mark \"%1\"      B (Esc) = stop the check").arg(next));
    });
    connect(engine, &RhEngine::finished, this, [this](bool ok, const QString &s) { afterStep(ok, s); });
    connect(engine, &RhEngine::resultsMade, this, [this](bool ok, const QString &zip, const QString &txt) {
        running = false;
        showResults(ok ? zip : QString(), txt);
    });
    thread->start();
}

void RhWindow::stopEngine()
{
    if (!thread) return;
    if (engine) engine->stopFlag = true;
    thread->quit();
    thread->wait(15000);
    delete thread;
    thread = nullptr;
    engine = nullptr;
}

// Run = every step. Read = the reading part (check ECU, probe, sweeps and the key cycles between
// them). Write = check ECU, probe, fill + check, key OFF, clear check.
QList<int> RhWindow::stepsFor(Mode m) const
{
    QList<int> out;
    int fillAt = -1;
    for (const RhStep &s : setup.plan) if (s.step == "fill_check") { fillAt = s.index; break; }
    for (const RhStep &s : setup.plan)
    {
        bool beforeFill = fillAt < 0 || s.index < fillAt;
        if (m == Run) out << s.index;
        else if (m == Read)
        {
            if (!beforeFill) continue;
            if (s.step == "check_ecu" || s.step == "probe" || s.step == "sweep") out << s.index;
            else if (s.step == "key_cycle" && !s.cold) out << s.index;
        }
        else
        {
            if (s.step == "check_ecu" || s.step == "probe" || (!beforeFill && s.step != "sweep" && s.step != "key_cycle"))
                out << s.index;
        }
    }
    return out;
}

int RhWindow::nextStep(const QList<int> &steps) const
{
    RhState st;
    st.load(runDir() + "/state.json");
    bool fillActive = st.o.value("fill").toObject().value("active").toBool();
    if (fillActive)            // the pattern is in the ECU: the next thing is always key OFF + clear check
    {
        int fillAt = -1;
        for (const RhStep &s : setup.plan) if (s.step == "fill_check") fillAt = s.index;
        for (int i : steps)
            if (i > fillAt && !st.stepDone(i)) return i;
    }
    for (int i : steps)
        if (!st.stepDone(i)) return i;
    return -1;
}

QString RhWindow::stepTitle(const RhStep &s) const
{
    if (s.step == "check_ecu") return "Check the ECU";
    if (s.step == "probe") return "Find which RAM can be read";
    if (s.step == "sweep") return "Read RAM: " + s.label;
    if (s.step == "key_cycle") return s.cold ? "Key OFF until the engine is cold" : "Key cycle";
    if (s.step == "fill_check") return "Write test pattern + check";
    if (s.step == "finish") return "Key OFF";
    if (s.step == "clear_check") return "Clear check";
    return s.step;
}

// ---------------------------------------------------------------- step screen
void RhWindow::buildStep()
{
    QWidget *w = new QWidget;
    QVBoxLayout *l = new QVBoxLayout(w);
    l->setSpacing(4);
    stepHead = label("", 19, true);
    stepPrompt = label("", 17);
    stepPrompt->setMinimumHeight(80);
    stepPhase = label("", 18, true);
    stepBar = new QProgressBar;
    stepBar->setRange(0, 1000);
    stepBar->setTextVisible(false);
    stepBar->setMaximumHeight(16);
    stepStatus = label("", 14);
    stepLog = new QPlainTextEdit;
    stepLog->setReadOnly(true);
    stepLog->setFocusPolicy(Qt::NoFocus);
    stepLog->setMaximumBlockCount(400);
    QFont f = stepLog->font();
    f.setPixelSize(13);
    stepLog->setFont(f);
    stepHint = label("", 15, true);
    l->addWidget(stepHead);
    l->addWidget(stepPrompt);
    l->addWidget(stepPhase);
    l->addWidget(stepBar);
    l->addWidget(stepStatus);
    l->addWidget(stepLog, 1);
    l->addWidget(stepHint);
    stack->addWidget(w);
}

void RhWindow::logLine(const QString &l)
{
    stepLog->appendPlainText(QDateTime::currentDateTime().toString("hh:mm:ss  ") + l);
    stepLog->verticalScrollBar()->setValue(stepLog->verticalScrollBar()->maximum());
}

void RhWindow::startMode(Mode m)
{
    mode = m;
    modeSteps = stepsFor(m);
    int n = nextStep(modeSteps);
    if (n < 0)
    {
        if (!RhAsk::ask(this, "All steps done", "Every step of this part is done. Start it again? "
                        "(New readings are added; the old ones stay in the results.)"))
            return;
        RhState st;
        st.load(runDir() + "/state.json");
        st.resetSteps(modeSteps);
        st.save();
        n = modeSteps.first();
    }
    stepLog->clear();
    showPage(Step);
    showStep(n);
}

void RhWindow::showStep(int idx)
{
    cur = idx;
    sstate = Ready;
    const RhStep &s = setup.plan.at(idx);
    const char *mn[3] = { "Run", "Read", "Write" };
    stepHead->setText(QString("%1 - step %2 of %3: %4").arg(mn[mode]).arg(modeSteps.indexOf(idx) + 1)
                          .arg(modeSteps.size()).arg(stepTitle(s)));
    QString prompt = s.prompt;
    if (s.step == "fill_check")
    {
        int bytes = 0;
        for (const RhZone &z : setup.fillZones()) bytes += z.size();
        prompt += QString("\n(%1 zones, %2 bytes. Only RAM: key OFF 10 s clears it.)").arg(setup.fillZones().size()).arg(bytes);
    }
    stepPrompt->setText(prompt);
    stepPhase->clear();
    stepBar->setValue(0);
    stepStatus->clear();
    bool uiOnly = s.step == "key_cycle" || s.step == "finish";
    QString h = uiOnly ? QString("Y (Enter) = done      B (Esc) = back to the menu")
                       : QString("Y (Enter) = start      B (Esc) = back to the menu");
    if (s.optional) h += "      Select (Space) = skip";
    stepHint->setText(h);
    setFocus();
}

void RhWindow::runCurrent()
{
    const RhStep &s = setup.plan.at(cur);
    if (s.step == "fill_check")
    {
        int bytes = 0;
        for (const RhZone &z : setup.fillZones()) bytes += z.size();
        if (!RhAsk::ask(this, "Write to the ECU's RAM?",
                        QString("The R36S will write the test pattern into %1 bytes of the ECU's working memory "
                                "(RAM only, never the tune). Key must be ON, engine OFF%2.\n\n"
                                "Keep the key ON until the test is done.")
                            .arg(bytes).arg(s.cold ? QString() : QString(" and best cold")),
                        "Y (Enter) = write", "B (Esc) = not now"))
            return;
    }
    sstate = Running;
    running = true;
    stepBar->setValue(0);
    if (s.step == "fill_check")
        stepHint->setText("Y (Enter) = mark the next phase      B (Esc) = stop the check");
    else
        stepHint->setText("B (Esc) = stop");
    QMetaObject::invokeMethod(engine, "runStep", Qt::QueuedConnection, Q_ARG(int, cur));
}

void RhWindow::afterStep(bool ok, const QString &summary)
{
    running = false;
    sstate = ok ? Done : Failed;
    stepBar->setValue(ok ? 1000 : stepBar->value());
    stepStatus->setText(summary.left(200));
    int n = nextStep(modeSteps);
    if (ok)
        stepHint->setText(n < 0 ? QString("Y (Enter) = finish and save the results      B (Esc) = menu")
                                : QString("Y (Enter) = next step      B (Esc) = menu"));
    else
        stepHint->setText("Y (Enter) = try again      B (Esc) = menu");
    if (!ok)
        logLine("NOT DONE: " + summary);
}

void RhWindow::finishMode()
{
    running = true;
    stepHint->setText("Saving the results...");
    QMetaObject::invokeMethod(engine, "makeResults", Qt::QueuedConnection);
}

void RhWindow::stepKey(int key)
{
    const RhStep &s = setup.plan.at(cur);
    if (sstate == Running)
    {
        if (key == Qt::Key_Escape)
        {
            QString t = s.step == "fill_check"
                            ? "Stop checking? What was checked is saved. The pattern stays in the ECU until you turn the key OFF; then do the clear check."
                            : "Stop this step? What was read so far is saved.";
            if (RhAsk::ask(this, "Stop?", t, "Y (Enter) = stop", "B (Esc) = keep going"))
                engine->stopFlag = true;
        }
        else if ((key == Qt::Key_Return || key == Qt::Key_Enter) && s.step == "fill_check" && !phaseNext.isEmpty())
            engine->marks++;
        return;
    }
    if (key == Qt::Key_Escape)
    {
        refreshHome();
        showPage(Home);
        return;
    }
    if (key == Qt::Key_Space && sstate == Ready && s.optional)
    {
        RhState st;
        st.load(runDir() + "/state.json");
        st.setStep(cur, "skipped");
        st.save();
        logLine("Skipped: " + stepTitle(s));
        sstate = Done;
    }
    if (key != Qt::Key_Return && key != Qt::Key_Enter && key != Qt::Key_Space)
        return;
    if (sstate == Ready || sstate == Failed)
    {
        if (key == Qt::Key_Space) return;
        runCurrent();
        return;
    }
    int n = nextStep(modeSteps);           // Done: go on
    if (n < 0)
        finishMode();
    else
        showStep(n);
}

// ---------------------------------------------------------------- results
void RhWindow::buildResults()
{
    QWidget *w = new QWidget;
    QVBoxLayout *l = new QVBoxLayout(w);
    l->addWidget(label("Results", 22, true));
    resText = new QPlainTextEdit;
    resText->setReadOnly(true);
    QFont f = resText->font();
    f.setFamily("monospace");
    f.setPixelSize(12);
    resText->setFont(f);
    resText->setLineWrapMode(QPlainTextEdit::NoWrap);
    l->addWidget(resText, 1);
    resPath = label("", 14);
    l->addWidget(resPath);
    l->addWidget(label("D-pad = scroll    Y (Enter) = save the results again    B (Esc) = menu", 14, true));
    stack->addWidget(w);
}

void RhWindow::showResults(const QString &zip, const QString &text)
{
    resText->setPlainText(text);
    if (zip.isEmpty())
    {
        resPath->setText("Saving the zip FAILED (see run.log).");
    }
    else
    {
        // a copy where Tune Manager's Tuning files transfer shows it: the active car's export/
        const QString car = carDir();
        QString where = "FastECU-Files/ramtest/results/" + QFileInfo(zip).fileName();
        if (!car.isEmpty())
        {
            const QString dst = car + "/export/" + QFileInfo(zip).fileName();
            QDir().mkpath(car + "/export");
            QFile::remove(dst);
            if (QFile::copy(zip, dst))
                where = "Tune Manager > Data Transfer > Tuning files: export/" + QFileInfo(zip).fileName()
                        + "  (car " + QFileInfo(car).fileName() + ")";
        }
        if (!transferScript.isEmpty())
            where += "\nOr: B, then Send results zip (USB) puts only this zip on the FASTECU drive.";
        resPath->setText("Send this file to Victor: " + where);
    }
    showPage(Results);
}

// ---------------------------------------------------------------- keys
void RhWindow::keyPressEvent(QKeyEvent *e)
{
    const int k = e->key();
    const int page = stack->currentIndex();
    if (page == Step)
    {
        stepKey(k);
        return;
    }
    if (running) return;
    if (page == Home)
    {
        if (k == Qt::Key_Escape) { close(); return; }
        if (k != Qt::Key_Return && k != Qt::Key_Enter) return;
        const QString t = homeList->currentItem() ? homeList->currentItem()->text() : QString();
        if (t.startsWith("Run RAM")) startMode(Run);
        else if (t.startsWith("Read RAM")) startMode(Read);
        else if (t.startsWith("Write RAM")) startMode(Write);
        else if (t == "Results")
        {
            running = true;
            QMetaObject::invokeMethod(engine, "makeResults", Qt::QueuedConnection);
        }
        else if (t == "Load setup") { refreshSetups(); showPage(Setups); }
        else if (t.startsWith("Receive setup zip")) transferStart("receive");
        else if (t.startsWith("Send results zip")) transferStart("send");
        else if (t == "Quit") close();
        return;
    }
    if (page == Setups)
    {
        if (k == Qt::Key_Escape) { refreshHome(); showPage(Home); return; }
        if (k != Qt::Key_Return && k != Qt::Key_Enter) return;
        int r = setupList->currentRow();
        if (r < 0 || r >= setupPaths.size()) return;
        if (running) return;
        QString err;
        const QString p = setupPaths.at(r);
        bool ok = p.endsWith(".zip") ? importZip(p, &err) : useSetup(p, &err);
        if (!ok)
        {
            setupInfo->setText("Could not use it: " + err);
            return;
        }
        refreshHome();
        showPage(Home);
        return;
    }
    if (page == Transfer)
    {
        if (k == Qt::Key_Escape || k == Qt::Key_Return || k == Qt::Key_Enter)
            transferStop();
        return;
    }
    if (page == Results)
    {
        if (k == Qt::Key_Escape) { refreshHome(); showPage(Home); return; }
        if (k == Qt::Key_Return || k == Qt::Key_Enter)
        {
            running = true;
            QMetaObject::invokeMethod(engine, "makeResults", Qt::QueuedConnection);
        }
        else if (k == Qt::Key_Down || k == Qt::Key_Up)
        {
            QScrollBar *b = resText->verticalScrollBar();
            b->setValue(b->value() + (k == Qt::Key_Down ? 3 : -3));
        }
        else if (k == Qt::Key_Right || k == Qt::Key_Left)
        {
            QScrollBar *b = resText->horizontalScrollBar();
            b->setValue(b->value() + (k == Qt::Key_Right ? 60 : -60));
        }
    }
}

// ---------------------------------------------------------------- USB transfer (R36S)
// Uses Tune Manager's own script (FastECU-R36S/fastecu-transfer.sh), so the USB drive, saving back
// and the clean-up after a power-off are the same code as Tune Manager's Data Transfer:
//   on zip-receive        empty FASTECU drive; at off its .zip files go to FastECU-Files/TuneManager/.incoming/
//   on zip-send <zip>     FASTECU drive with only that zip on it
//   off                   turn it off, port back to the OBD cable (the Tactrix)
// The ECU port is only open while a step runs, and transfers start only from Home.
void RhWindow::buildTransfer()
{
    QWidget *w = new QWidget;
    QVBoxLayout *l = new QVBoxLayout(w);
    xferHead = label("", 22, true);
    xferText = label("", 17);
    xferText->setAlignment(Qt::AlignTop | Qt::AlignLeft);
    xferHint = label("", 15, true);
    l->addWidget(xferHead);
    l->addWidget(xferText, 1);
    l->addWidget(xferHint);
    stack->addWidget(w);
}

bool RhWindow::runTransfer(const QStringList &args, QString *last)
{
    QProcess p;
    p.setProcessChannelMode(QProcess::MergedChannels);
    p.start("sh", QStringList() << transferScript << args);
    if (!p.waitForStarted(5000)) { *last = "ERROR: could not start " + transferScript; return false; }
    while (!p.waitForFinished(100))                // keep the screen drawn while it works
        QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
    QString lastLine;                              // "OK: ..." or "ERROR: ..." (works on any Qt 5)
    for (const QString &x : QString::fromUtf8(p.readAll()).split('\n'))
        if (!x.trimmed().isEmpty()) lastLine = x.trimmed();
    *last = lastLine.isEmpty() ? QString("ERROR: no answer from the transfer script") : lastLine;
    return p.exitStatus() == QProcess::NormalExit && p.exitCode() == 0 && !last->startsWith("ERROR");
}

QString RhWindow::newestResult() const
{
    const QStringList z = QDir(root + "/results").entryList(QStringList() << "RAMRESULT_*.zip", QDir::Files, QDir::Time);
    return z.isEmpty() ? QString() : root + "/results/" + z.first();
}

void RhWindow::transferStart(const QString &what)
{
    QString zip;
    if (what == "send")
    {
        zip = newestResult();
        if (zip.isEmpty())
        {
            RhAsk::ask(this, "No results yet", "There is no RAMRESULT zip yet. Run the test (or choose Results) first.",
                       "Y (Enter) = OK", "");
            return;
        }
    }
    xferHead->setText(what == "send" ? "Send results zip" : "Receive setup zip");
    xferText->setText("Turning the USB transfer on...");
    xferHint->clear();
    showPage(Transfer);
    QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
    QString last;
    const QStringList args = what == "send" ? QStringList() << "on" << "zip-send" << zip
                                            : QStringList() << "on" << "zip-receive";
    if (!runTransfer(args, &last))
    {
        transferOn.clear();
        xferText->setText("The transfer did not turn on.\n\n" + last +
                          "\n\nUnplug any USB hub / OBD cable / adapter from the R36S and try again.");
        xferHint->setText("B (Esc) = back");
        return;
    }
    transferOn = what;
    if (what == "send")
        xferText->setText("1. Plug the R36S into the phone or PC.\n"
                          "2. Open the FASTECU drive: it holds only\n      " + QFileInfo(zip).fileName() + "\n"
                          "3. Copy it to the phone / PC and email it to Victor.\n"
                          "4. Eject the drive (PC), then press B here.");
    else
        xferText->setText("1. Plug the R36S into the phone or PC.\n"
                          "2. Open the FASTECU drive (it is empty).\n"
                          "3. Copy the RAMTEST_...zip you were sent onto it.\n"
                          "4. Eject the drive (PC), then press B here.\n\n"
                          "The zip is then checked and loaded.");
    xferHint->setText("B (Esc) = done: transfer OFF, port back to the OBD cable");
}

void RhWindow::transferStop()
{
    if (transferOn.isEmpty()) { refreshHome(); showPage(Home); return; }
    const QString what = transferOn;
    xferText->setText("Turning the USB transfer off...");
    xferHint->clear();
    QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
    QString last;
    bool ok = runTransfer(QStringList() << "off", &last);
    transferOn.clear();
    if (!ok)
    {
        xferText->setText("Turning it off went wrong:\n" + last + "\n\nQuit and start RAM Hole Finder again "
                          "(it finishes the transfer at start).");
        xferHint->setText("B (Esc) = back");
        return;
    }
    if (what == "receive")
    {
        const int n = collectIncoming();
        if (n == 0)
        {
            xferText->setText("No RAMTEST_...zip was on the drive.\n\nCopy the zip onto the FASTECU drive "
                              "before pressing B, then try again.");
            xferHint->setText("B (Esc) = back");
            return;
        }
        refreshSetups();
        // the newest new zip is at the top: load it straight away
        if (!setupPaths.isEmpty() && setupPaths.first().endsWith(".zip"))
        {
            QString err;
            if (importZip(setupPaths.first(), &err))
            {
                refreshHome();
                showPage(Home);
                homeInfo->setText("Setup loaded from the USB drive.\n" + homeInfo->text());
                return;
            }
            showPage(Setups);
            setupInfo->setText("Could not use it: " + err);
            return;
        }
        showPage(Setups);
        return;
    }
    refreshHome();
    showPage(Home);
}

// Receive puts every .zip from the drive into FastECU-Files/TuneManager/.incoming/ (Tune Manager loads
// car zips from there). Setup zips are ours: move them into ramtest/ (anything else is left for
// Tune Manager). Also picks up zips a power-off / crash left there. Returns how many were moved.
int RhWindow::collectIncoming()
{
    const QString inc = filesDir() + "/TuneManager/.incoming";
    if (!QFileInfo(inc).isDir()) return 0;
    int n = 0;
    QDirIterator it(inc, QStringList() << "RAMTEST_*.zip", QDir::Files, QDirIterator::Subdirectories);
    while (it.hasNext())
    {
        const QString f = it.next();
        const QString dst = root + "/" + QFileInfo(f).fileName();
        QFile::remove(dst);
        if (QFile::rename(f, dst) || (QFile::copy(f, dst) && QFile::remove(f)))
            n++;
    }
    return n;
}
