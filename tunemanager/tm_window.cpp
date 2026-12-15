#include "tm_window.h"
#include "tm_transfer.h"
#include "tm_report.h"

#include <QApplication>
#include <QLabel>
#include <QListWidget>
#include <QPushButton>
#include <QLineEdit>
#include <QComboBox>
#include <QRadioButton>
#include <QCheckBox>
#include <QButtonGroup>
#include <QGroupBox>
#include <QBoxLayout>
#include <QFormLayout>
#include <QDialogButtonBox>
#include <QFileDialog>
#include <QMessageBox>
#include <QDesktopServices>
#include <QUrl>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QDateTime>
#include <QImage>
#include <QPixmap>
#include <QScrollArea>
#include <QTabWidget>
#include <QTreeWidget>
#include <QHeaderView>
#include <QLocale>
#include <QPlainTextEdit>
#include <QTextBlock>
#include <QShortcut>
#include <QCloseEvent>
#include <QRegularExpression>
#include <QProcess>
#include <QTextStream>
#include <QSaveFile>
#include <QFontDatabase>
#include <QKeyEvent>
#include <QAbstractButton>
#include <QAbstractItemView>
#include <QFrame>
#include <QDirIterator>
#include <algorithm>
#include <QSlider>
#include <QPainter>
#include <QMouseEvent>
#include <QWheelEvent>
#include <QKeyEvent>
#include <QAbstractButton>
#include <QAbstractItemView>
#include <QFrame>

static const char *NONE_TEXT = "None - use FastECU-Files";

// Owner name lines in the car list: Qt::UserRole + 1 = the owner (cars: empty)
static const int TM_OWNER_ROLE = Qt::UserRole + 1;

// R36S mode (set by TmWindow::setR36s): dialogs full screen, D-pad friendly
static bool g_tmR36s = false;

// Y (Enter) presses the focused button / ticks the focused box, and never closes a dialog by
// itself (only OK does). B (Esc) still cancels.
class TmR36sKeys : public QObject
{
public:
    using QObject::QObject;
protected:
    bool eventFilter(QObject *obj, QEvent *ev) override
    {
        if (ev->type() != QEvent::KeyPress)
            return false;
        int k = static_cast<QKeyEvent *>(ev)->key();
        if (k != Qt::Key_Return && k != Qt::Key_Enter)
            return false;
        if (QAbstractButton *b = qobject_cast<QAbstractButton *>(obj))
        {
            b->click();
            return true;
        }
        if (qobject_cast<QComboBox *>(obj) || qobject_cast<QAbstractItemView *>(obj))
            return false;                     // lists / drop-downs handle Enter themselves
        return true;                          // line edits, the dialog itself: ignore
    }
};

static void tmR36sDialog(QDialog *d)
{
    if (!g_tmR36s)
        return;
    TmR36sKeys *keys = new TmR36sKeys(d);
    d->installEventFilter(keys);
    for (QWidget *w : d->findChildren<QWidget *>())
        w->installEventFilter(keys);
    for (QPushButton *b : d->findChildren<QPushButton *>())
    {
        b->setAutoDefault(false);
        b->setDefault(false);
    }
    d->setWindowState(Qt::WindowFullScreen);
}

// File pickers: on the R36S a full-screen Qt file window (D-pad: R1 moves between parts,
// arrows + Y pick, B cancels); on the PC the normal one.
static QStringList tmPickFiles(QWidget *parent, const QString &title, const QString &dir,
                               const QString &filter, bool many)
{
    if (!g_tmR36s)
    {
        if (many)
            return QFileDialog::getOpenFileNames(parent, title, dir, filter);
        QString f = QFileDialog::getOpenFileName(parent, title, dir, filter);
        return f.isEmpty() ? QStringList() : QStringList(f);
    }
    QFileDialog dlg(parent, title, dir, filter);
    dlg.setOption(QFileDialog::DontUseNativeDialog);
    dlg.setFileMode(many ? QFileDialog::ExistingFiles : QFileDialog::ExistingFile);
    dlg.setWindowState(Qt::WindowFullScreen);
    if (dlg.exec() != QDialog::Accepted)
        return QStringList();
    return dlg.selectedFiles();
}

// One line of text with the on-screen keyboard (or the PC keyboard). false = cancelled.
static bool tmKeyboardText(QWidget *parent, const QString &title, const QString &label, QString &text)
{
    QDialog dlg(parent);
    dlg.setWindowTitle(title);
    QVBoxLayout *lay = new QVBoxLayout(&dlg);
    lay->addWidget(new QLabel(label));
    QLineEdit *edit = new QLineEdit(text);
    lay->addWidget(edit);
    TmKeyboard *kb = new TmKeyboard;
    lay->addWidget(kb);
    QLabel *hint = new QLabel("D-pad moves, Y presses a key, Done = OK, B = cancel. A PC keyboard types too.");
    hint->setWordWrap(true);
    lay->addWidget(hint);
    kb->onKey = [&](const QString &k) {
        if (k == "Done" || k == "Enter") { dlg.accept(); return; }
        QString t = edit->text();
        if (k == "Del") t.chop(1);
        else if (k == "Space") t += ' ';
        else t += k;
        edit->setText(t);
    };
    QObject::connect(edit, &QLineEdit::returnPressed, &dlg, &QDialog::accept);
    if (g_tmR36s)
        kb->setFocus();
    else
        edit->setFocus();
    dlg.resize(620, 330);
    if (dlg.exec() != QDialog::Accepted)
        return false;
    text = edit->text();
    return true;
}

// Move a file into FastECU-Files/Recycle-Bin/<date>/<same path>, like the transfer scripts do
static bool tmRecycle(const QString &root, const QString &file)
{
    QString rel = QDir(root).relativeFilePath(file);
    QString dest = root + "/Recycle-Bin/" + QDateTime::currentDateTime().toString("yyyy-MM-dd_HHmmss") + "/" + rel;
    QDir().mkpath(QFileInfo(dest).absolutePath());
    return QFile::rename(file, dest);
}

// Copy, adding _2, _3 ... if the name is taken. Returns the new path or "".
static QString tmCopyIn(const QString &src, const QString &dir)
{
    QFileInfo fi(src);
    QString dest = dir + "/" + fi.fileName();
    for (int n = 2; QFileInfo::exists(dest); n++)
        dest = dir + "/" + fi.completeBaseName() + "_" + QString::number(n) + (fi.suffix().isEmpty() ? "" : "." + fi.suffix());
    return QFile::copy(src, dest) ? dest : QString();
}

// ================================================================= main window

TmWindow::TmWindow(TmCore *c, QWidget *parent) : QWidget(parent), core(c)
{
    setWindowTitle("Tune Manager");
    QVBoxLayout *lay = new QVBoxLayout(this);

    activeLabel = new QLabel;
    QFont f = activeLabel->font();
    f.setBold(true);
    f.setPointSize(f.pointSize() + 2);
    activeLabel->setFont(f);
    lay->addWidget(activeLabel);

    QHBoxLayout *mid = new QHBoxLayout;
    carList = new QListWidget;
    carList->setMinimumWidth(220);
    mid->addWidget(carList, 1);
    details = new QLabel;
    details->setAlignment(Qt::AlignTop | Qt::AlignLeft);
    details->setWordWrap(true);
    details->setTextInteractionFlags(Qt::TextSelectableByMouse);
    QScrollArea *sa = new QScrollArea;
    sa->setWidget(details);
    sa->setWidgetResizable(true);
    tabs = new QTabWidget;
    tabs->addTab(sa, "Car");
    tabs->addTab(makeFileTab(tunesList, "roms", "*.bin *.BIN *.hex *.HEX"), "Tunes");
    tabs->addTab(makeFileTab(logsList, "datalogs", "*.csv *.CSV"), "Logs");
    tabs->addTab(makeNotesTab(), "Notes");
    mid->addWidget(tabs, 2);

    // Lists update by themselves when FastECU saves a tune / writes a log
    watcher = new QFileSystemWatcher(this);
    refreshTimer = new QTimer(this);
    refreshTimer->setSingleShot(true);
    refreshTimer->setInterval(500);
    connect(watcher, &QFileSystemWatcher::directoryChanged, refreshTimer, QOverload<>::of(&QTimer::start));
    connect(refreshTimer, &QTimer::timeout, this, [this]() { refreshFileLists(); addRevisionHeadings(); });
    lay->addLayout(mid, 1);

    QHBoxLayout *btns = btnRow = new QHBoxLayout;
    newBtn = new QPushButton("New car...");
    editBtn = new QPushButton("Edit car...");
    useBtn = new QPushButton("Use this car");
    folderBtn = new QPushButton("Open folder");
    sendZipBtn = new QPushButton("Build Tune Report...");
    sendZipBtn->setToolTip("Reads the ECU (learned values, codes, freeze frame; Skip = no read), then the whole car as one zip, to email");
    recvZipBtn = new QPushButton("Receive zip...");
    recvZipBtn->setToolTip("A car zip from Send zip: the car becomes exactly what is in it (old one to the Recycle-Bin)");
    transferBtn = new QPushButton("Data Transfer");
    transferBtn->hide();                  // R36S only (setTransferScript)
    readEcuBtn = new QPushButton("Read ECU...");
    readEcuBtn->setToolTip("Trouble codes and learned values from the car's ECU (read only; Tactrix, key ON, FastECU closed)");
    btns->addWidget(newBtn);
    btns->addWidget(editBtn);
    btns->addWidget(sendZipBtn);
    btns->addWidget(recvZipBtn);
    btns->addWidget(transferBtn);
    btns->addWidget(readEcuBtn);
    btns->addStretch();
    btns->addWidget(folderBtn);
    btns->addWidget(useBtn);
    lay->addLayout(btns);

    hintLabel = new QLabel("FastECU reads these settings when it starts: close FastECU before switching, start it after.");
    hintLabel->setWordWrap(true);
    lay->addWidget(hintLabel);

    connect(carList, &QListWidget::currentRowChanged, this, [this]() { showDetails(); });
    connect(carList, &QListWidget::itemDoubleClicked, this, [this]() { useCar(); });
    carList->installEventFilter(this);      // Left / Right fold / open an owner
    connect(newBtn, &QPushButton::clicked, this, [this]() { newCar(); });
    connect(editBtn, &QPushButton::clicked, this, [this]() { editCar(); });
    connect(useBtn, &QPushButton::clicked, this, [this]() { useCar(); });
    connect(folderBtn, &QPushButton::clicked, this, [this]() { openFolder(); });
    connect(sendZipBtn, &QPushButton::clicked, this, [this]() { sendZip(); });
    connect(recvZipBtn, &QPushButton::clicked, this, [this]() { receiveZip(); });
    connect(transferBtn, &QPushButton::clicked, this, [this]() { dataTransfer(); });
    connect(readEcuBtn, &QPushButton::clicked, this, [this]() { readEcu(); });

    resize(780, 480);
     // Start: the active car's owner is open and the active car is picked; every other owner folded
    refresh(core->activeCar());
}

QString TmWindow::selectedCar() const
{
    QListWidgetItem *it = carList->currentItem();
    return it ? it->data(Qt::UserRole).toString() : QString();
}

QString TmWindow::selectedOwner() const
{
    QListWidgetItem *it = carList->currentItem();
    return it ? it->data(TM_OWNER_ROLE).toString() : QString();
}

// "▾ Victor" open, "▸ Victor (3)" folded; "  ▶" = the active car is in it
QString TmWindow::ownerLineText(const QString &owner, bool folded) const
{
    int n = 0;
    bool active = false;
    for (const QString &c : core->cars())
        if (TmCore::ownerOf(c) == owner)
        {
            n++;
            if (c == core->activeCar())
                active = true;
        }
    QString t = QString(folded ? "▸ " : "▾ ") + owner;
    if (folded)
        t += QString("  (%1)").arg(n) + (active ? "  ▶" : "");
    return t;
}

// Fold / open an owner: its cars are hidden / shown (remembered in tunemanager.ini)
void TmWindow::toggleOwner(QListWidgetItem *header, int open)
{
    if (!header)
        return;
    const QString owner = header->data(TM_OWNER_ROLE).toString();
    if (owner.isEmpty())
        return;
    const bool wasFolded = !openOwners.contains(owner);
    const bool fold = (open < 0) ? !wasFolded : (open == 0);
    if (fold == wasFolded)
        return;
    if (fold)
        openOwners.removeAll(owner);
    else
        openOwners << owner;
    for (int r = carList->row(header) + 1; r < carList->count(); r++)
    {
        QListWidgetItem *it = carList->item(r);
        if (!it->data(TM_OWNER_ROLE).toString().isEmpty())
            break;                                   // the next owner
        if (TmCore::ownerOf(it->data(Qt::UserRole).toString()) != owner)
            break;
        it->setHidden(fold);
    }
    header->setText(ownerLineText(owner, fold));
}

void TmWindow::refresh(const QString &select)
{
    const QString active = core->activeCar();
    activeLabel->setText("Active: " + (active.isEmpty() ? QString(NONE_TEXT) : TmCore::shownName(active)));

    carList->clear();
    // None, cars without an owner, then each owner (a heading the D-pad skips) with their cars
    auto addCar = [&](const QString &n, const QString &indent) {
        QString text = n.isEmpty() ? QString(NONE_TEXT) : TmCore::shortName(n);
        if (n == active)
            text = "▶ " + text;    // marks the active one
        QListWidgetItem *it = new QListWidgetItem(indent + text, carList);
        it->setData(Qt::UserRole, n);
        if (n == select)
            carList->setCurrentItem(it);
    };
    const QStringList all = core->cars();
    addCar(QString(), QString());
    for (const QString &n : all)
        if (TmCore::ownerOf(n).isEmpty())
            addCar(n, QString());
    // Owner lines: Y / double-click folds or opens; Left folds, Right opens
    // Owners start folded; the owner of the car to show is opened
    const QString selOwner = TmCore::ownerOf(select);
    if (!selOwner.isEmpty() && !openOwners.contains(selOwner))
        openOwners << selOwner;
    for (const QString &owner : core->owners())        // every owner, also one with no cars yet
    {
        const bool fold = !openOwners.contains(owner);
        QListWidgetItem *h = new QListWidgetItem(ownerLineText(owner, fold), carList);
        h->setData(TM_OWNER_ROLE, owner);
        QFont f = h->font();
        f.setBold(true);
        h->setFont(f);
        for (const QString &n : all)
            if (TmCore::ownerOf(n) == owner)
            {
                addCar(n, "      ");
                carList->item(carList->count() - 1)->setHidden(fold);
            }
    }
    if (!carList->currentItem())
        carList->setCurrentRow(0);
    showDetails();
}

void TmWindow::showDetails()
{
    const QString owner = selectedOwner();
    if (!owner.isEmpty())
    {
        // An owner's name line: no car picked
        saveNotes();
        loadNotes(QString());
        editBtn->setEnabled(false);
        sendZipBtn->setEnabled(false);
        readEcuBtn->setEnabled(false);
        useBtn->setText("Use this car");
        useBtn->setEnabled(false);
        for (int t = 1; t <= 3; t++)
            tabs->setTabEnabled(t, false);
        tabs->setCurrentIndex(0);
        if (!watcher->directories().isEmpty())
            watcher->removePaths(watcher->directories());
        QStringList mine;
        for (const QString &c : core->cars())
            if (TmCore::ownerOf(c) == owner)
                mine << TmCore::shortName(c).toHtmlEscaped();
        details->setText("<b>" + owner.toHtmlEscaped() + "</b>   (owner)<br><br>"
                         + (mine.isEmpty() ? QString("No cars yet.") : "Cars: " + mine.join(", "))
                         + "<br><br>" + (r36s ? "Y" : "Double-click") + " folds / opens the list of cars "
                         + "(Left folds, Right opens)."
                         + "<br>New car puts a car under " + owner.toHtmlEscaped() + "."
                         + "<br>Edit car &gt; Owner moves a car to another owner.");
        return;
    }
    const QString car = selectedCar();
    const bool isActive = (car == core->activeCar());
    editBtn->setEnabled(!car.isEmpty());
    sendZipBtn->setEnabled(!car.isEmpty());
    readEcuBtn->setEnabled(!car.isEmpty());
    useBtn->setText(car.isEmpty() ? "Use None" : "Use this car");
    useBtn->setEnabled(!isActive);
    tabs->setTabEnabled(1, !car.isEmpty());
    tabs->setTabEnabled(2, !car.isEmpty());
    tabs->setTabEnabled(3, !car.isEmpty());
    if (car != notesCar)
    {
        saveNotes();
        loadNotes(car);
    }
    if (car.isEmpty())
        tabs->setCurrentIndex(0);
    else
    {
        refreshFileLists();
    }
    if (!watcher->directories().isEmpty())
        watcher->removePaths(watcher->directories());
    if (!car.isEmpty())
        for (const char *sub : { "roms", "datalogs" })
            if (QDir(core->carDir(car) + "/" + sub).exists())
                watcher->addPath(core->carDir(car) + "/" + sub);

    QString h;
    if (car.isEmpty())
    {
        QMap<QString, QStringList> cfg;
        QString err;
        h = "<b>None</b>: FastECU's normal folders (FastECU-Files) and the settings you had before "
            "switching to a car.<br><br>";
        if (isActive && core->readCfg(cfg, &err))
        {
            h += "<b>FastECU is set to:</b><br>";
            h += "ROMs: " + cfg.value("calibration_files_directory").value(0).toHtmlEscaped() + "<br>";
            h += "Logs: " + cfg.value("datalog_dir").value(0).toHtmlEscaped() + "<br>";
            h += "Definitions: " + cfg.value("primary_definition_base").value(0).toHtmlEscaped() + "<br>";
            h += "Logger: " + cfg.value("logger_definition_file").value(0).toHtmlEscaped() + "<br>";
        }
        h += "<br><small>Settings file: " + core->cfgFile().toHtmlEscaped() + "<br>FastECU start: "
           + (core->fastEcuStartDescription().isEmpty() ? QString("(not found)") : core->fastEcuStartDescription().toHtmlEscaped())
           + "</small>";
        details->setText(h);
        return;
    }

    TmCar c;
    if (!core->loadCar(car, c))
    {
        details->setText("Could not read " + car + "/car.ini");
        return;
    }
    const QString dir = core->carDir(car);
    QString protoText = c.protocol.isEmpty() ? c.vehicleText : c.protocol;
    for (const TmProtocol &p : core->protocols())
        if (p.name == c.protocol)
            protoText = p.name + " - " + p.description;
    if (protoText.isEmpty()) protoText = "(not set)";
    if (core->protocolId(c) < 0) protoText += "  <i>(not in this FastECU's list - left as it is)</i>";

    const bool own = (c.defSource == "own");
    QString defs;
    if (c.defFormat == "romraider")
    {
        QStringList names;
        for (const QString &f : core->romraiderPaths(c)) names << QFileInfo(f).fileName();
        defs = "RomRaider, " + QString(own ? "Custom" : "Internal") + ": "
             + (names.isEmpty() ? QString("<font color='red'>no file picked</font>") : names.join(", ").toHtmlEscaped());
    }
    else
    {
        // FastECU looks in subfolders too (rommetadata/subaru/...), so count those as well
        int n = 0;
        QDirIterator di(core->ecuflashDir(c), QStringList() << "*.xml" << "*.XML", QDir::Files, QDirIterator::Subdirectories);
        while (di.hasNext()) { di.next(); n++; }
        if (own)
            defs = QString("EcuFlash, Custom (%1 files)").arg(n) + (n ? QString() : QString(" <font color='red'>empty</font>"));
        else
            defs = "EcuFlash, Internal: " + core->ecuflashDir(c).toHtmlEscaped()
                 + (n ? QString() : QString(" <font color='red'>(no .xml files found there)</font>"));
        if (own)    // the Internal library is big (850+ files): checked at Receive zip only
            for (const QString &dup : core->duplicateDefinitions(core->ecuflashDir(c)))
                defs += "<br><font color='red'>Same ID twice: " + dup.toHtmlEscaped() + "</font>";
    }

    int roms = QDir(dir + "/roms").entryList(QDir::Files).count();
    int logs = QDir(dir + "/datalogs").entryList(QStringList() << "*.csv", QDir::Files).count();

    h = "<b>" + TmCore::shownName(car).toHtmlEscaped() + "</b>" + (isActive ? "  (active)" : "") + "<br><br>";
    h += "Protocol: " + protoText.toHtmlEscaped().replace("&lt;i&gt;", "<i>").replace("&lt;/i&gt;", "</i>") + "<br>";
    h += "Flash: " + c.flashTransport.toHtmlEscaped() + "&nbsp;&nbsp;&nbsp; Log: " + c.logTransport.toHtmlEscaped()
         + " / " + c.logProtocol.toHtmlEscaped() + "<br><br>";
    h += "Definitions: " + defs;
    QString lg;
    if (c.loggerSource == "default") lg = "Default (same as None)";
    else if (c.loggerSource == "shared") lg = c.loggerName.toHtmlEscaped() + " (Internal)";
    else if (c.loggerSource == "own") lg = c.loggerName.toHtmlEscaped() + " (Custom)";
    else lg = core->loggerAbs(c.loggerFile).toHtmlEscaped();
    if (c.loggerSource != "default" && !QFileInfo::exists(core->loggerPath(c)))
        lg += " <font color='red'>(file not found)</font>";
    h += "<br>Logger: " + lg + "<br><br>";
    h += QString("ROMs: %1&nbsp;&nbsp;&nbsp; Logs: %2").arg(roms).arg(logs) + "<br>";
    h += "<small>" + dir.toHtmlEscaped() + "</small>";
    details->setText(h);
}

void TmWindow::newCar()
{
    TmCarDialog dlg(core, QString(), this);
    dlg.setOwner(selectedOwner().isEmpty() ? TmCore::ownerOf(selectedCar()) : selectedOwner());   // the owner picked in the list
    if (dlg.exec() != QDialog::Accepted)
        return;
    refresh(dlg.carName());
    if (QMessageBox::question(this, "Tune Manager", "Use \"" + TmCore::shownName(dlg.carName()) + "\" now?",
                              QMessageBox::Yes | QMessageBox::No, QMessageBox::Yes) == QMessageBox::Yes)
        useCar();
}

void TmWindow::editCar()
{
    const QString car = selectedCar();
    if (car.isEmpty())
        return;
    saveNotes();                        // the folder may move (other owner)
    TmCarDialog dlg(core, car, this);
    if (dlg.exec() != QDialog::Accepted)
        return;
    const QString now = dlg.carName();  // "Victor/WRX" after a move to Victor
    if (now != car)
        loadNotes(now);
    refresh(now);
    if (now == core->activeCar() &&
        QMessageBox::question(this, "Tune Manager", "This car is active. Apply the changes to FastECU now?",
                              QMessageBox::Yes | QMessageBox::No, QMessageBox::Yes) == QMessageBox::Yes)
    {
        QString err;
        if (!core->use(now, &err))
            QMessageBox::warning(this, "Tune Manager", err);
        else
            QMessageBox::information(this, "Tune Manager", "Applied. Start FastECU to use it.");
    }
}

void TmWindow::useCar()
{
    if (!selectedOwner().isEmpty())                 // Y / double-click on an owner: fold / open
    {
        toggleOwner(carList->currentItem(), -1);
        return;
    }
    const QString car = selectedCar();
    if (car == core->activeCar())
        return;
    if (!car.isEmpty())
    {
        TmCar c;
        if (core->loadCar(car, c) && c.defFormat == "romraider" && core->romraiderPaths(c).isEmpty())
            if (QMessageBox::question(this, "Tune Manager",
                    "This car is set to RomRaider definitions but no RomRaider file is picked.\nUse it anyway?",
                    QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes)
                return;
    }
    QString err;
    if (!core->use(car, &err))
    {
        QMessageBox::warning(this, "Tune Manager", err);
        return;
    }
    refresh(car);
    if (r36s)
    {
        finishR36s("Loading Tune Files");    // back to the menu with this car's picture
        return;
    }
    QMessageBox::information(this, "Tune Manager",
        "FastECU is now set to " + (car.isEmpty() ? QString(NONE_TEXT) : TmCore::shownName(car)) + ".\nStart FastECU to use it.");
}

void TmWindow::openFolder()
{
    if (!selectedOwner().isEmpty())
    {
        QDesktopServices::openUrl(QUrl::fromLocalFile(core->carDir(selectedOwner())));
        return;
    }
    const QString car = selectedCar();
    QDesktopServices::openUrl(QUrl::fromLocalFile(car.isEmpty() ? core->filesRoot() : core->carDir(car)));
}

// ---------------------------------------------------------------- Send zip / Receive zip

// PC: Build Tune Report for the selected car (black screen: ECU read, [Zip] / [Full]) -> <car>/export/<car>_<date>[_TuneReport].zip
void TmWindow::sendZip()
{
    const QString car = selectedCar();
    if (car.isEmpty())
        return;
saveNotes();
    TmReportDialog build(core, car, r36s, this, TmReportDialog::BuildReport);
    build.exec();                        // the zip, its size and [Open folder] are on that screen
}

// PC: pick a zip (Downloads first)
void TmWindow::receiveZip()
{
    QString start = QDir::homePath() + "/Downloads";
    if (!QFileInfo::exists(start))
        start = QDir::homePath();
    const QStringList f = tmPickFiles(this, "Receive zip", start, "Car zips (*.zip *.ZIP)", false);
    if (!f.isEmpty())
        loadZip(f.first());
}

bool TmWindow::loadZip(const QString &zip, QWidget *boxParent)
{
    QWidget *box = boxParent ? boxParent : this;   // R36S USB: the questions show over Data Transfer
    QString car, err;
    int files = 0;
    QDateTime newest;
    if (!core->peekZip(zip, &car, &files, &newest, &err))
    {
        QMessageBox::warning(box, "Receive zip", err);
        return false;
    }
    const bool exists = core->cars().contains(car);
    const bool active = car == core->activeCar();
    QString q = QString("%1\n\nCar: %2   (%3 files, newest %4)\n\n").arg(QFileInfo(zip).fileName(), car)
                    .arg(files).arg(newest.toString("yyyy-MM-dd hh:mm"));
    if (exists)
        q += car + " becomes exactly what is in the zip: anything not in it is removed. "
             "The old " + car + " folder goes to the Recycle-Bin. Its definitions stay.";
    else
        q += "New car: " + car + ".";
    if (active)
        q += "\n\n" + car + " is the active car: FastECU's settings for it are applied again.";
    q += "\n\nY (Enter) = Load it    B (Esc) = No";
    QMessageBox ask(QMessageBox::Question, "Receive zip", q, QMessageBox::Yes | QMessageBox::No, box);
    ask.setDefaultButton(QMessageBox::Yes);
    if (ask.exec() != QMessageBox::Yes)
        return false;
    if (active && !r36s && core->fastEcuRunning())
    {
        QMessageBox::warning(box, "Receive zip", "FastECU is running. Close FastECU first, then receive.");
        return false;
    }
    // The note editor must not save the old note over the new one
    if (notesCar == car)
    {
        notesEdit->document()->setModified(false);
        notesCar.clear();
    }
    QApplication::setOverrideCursor(Qt::WaitCursor);
    QStringList notes;
    const bool ok = core->receiveZip(zip, &car, &notes, &err);
    QApplication::restoreOverrideCursor();
    if (!transferScript.isEmpty())
    {
        // R36S: a line in the device report history (FastECU-R36S/r36s-report.sh)
        const QString rs = QFileInfo(transferScript).absolutePath() + "/r36s-report.sh";
        if (QFileInfo::exists(rs))
            QProcess::execute("/bin/sh", QStringList() << rs << "event" << "zip"
                              << (ok ? car + " loaded from " + QFileInfo(zip).fileName()
                                       + (notes.isEmpty() ? QString() : " (" + notes.join("; ") + ")")
                                     : QFileInfo(zip).fileName() + " NOT loaded: " + err));
    }
    if (!ok)
    {
        QMessageBox::warning(box, "Receive zip", "Not loaded:\n" + err);
        refresh(selectedCar());
        return false;
    }
    refresh(car);
    QMessageBox::information(box, "Receive zip", car + " loaded from the zip." +
                             (notes.isEmpty() ? QString() : "\n\n- " + notes.join("\n- ")));
    return true;
}

// R36S: zips the drive left behind (Receive zip, or a power-off during it)
void TmWindow::checkIncoming()
{
    for (const QString &zip : core->incomingZips())
    {
        if (!loadZip(zip) && QFileInfo::exists(zip))
        {
            // Not loaded: keep it out of the way (asked once), in the Recycle-Bin
            core->recycle(zip);
        }
    }
}

void TmWindow::setTransferScript(const QString &script)
{
    transferScript = script;
    transferBtn->setVisible(!script.isEmpty());
    sendZipBtn->hide();             // on the R36S they are in Data Transfer
    recvZipBtn->hide();
    QTimer::singleShot(300, this, [this]() { checkIncoming(); });
}

void TmWindow::dataTransfer()
{
    TmTransferDialog dlg(core, transferScript, [this]() { saveNotes(); }, this);
    dlg.setLoader([this](const QString &zip, QWidget *p) { return loadZip(zip, p); });   // Receive zip from USB
    dlg.exec();
    if (dlg.changedFiles)
    {
        // Files may have come back from the drive: read the car (and its note) again
        notesEdit->document()->setModified(false);
        notesCar.clear();
        refresh(selectedCar());
    }
    checkIncoming();
}

// Read ECU: the black screen with [Codes] [Learning] [Back] (ecuReader, read only)
void TmWindow::readEcu()
{
    const QString car = selectedCar();
    if (car.isEmpty())
        return;
    TmReportDialog dlg(core, car, r36s, this);
    dlg.exec();
}
 
// ---------------------------------------------------------------- Tunes / Logs tabs

// Refill both lists, keeping what was selected
void TmWindow::refreshFileLists()
{
    if (selectedCar().isEmpty())
        return;
    for (QTreeWidget *list : { tunesList, logsList })
    {
        QStringList sel;
        for (QTreeWidgetItem *it : list->selectedItems())
            sel << it->text(0);
        if (list == tunesList)
            fillFiles(list, "roms", "*.bin *.BIN *.hex *.HEX");
        else
            fillFiles(list, "datalogs", "*.csv *.CSV");
        for (int i = 0; i < list->topLevelItemCount(); i++)
            if (sel.contains(list->topLevelItem(i)->text(0)))
                list->topLevelItem(i)->setSelected(true);
    }
    tabs->setTabText(1, QString("Tunes (%1)").arg(tunesList->topLevelItemCount()));
    tabs->setTabText(2, QString("Logs (%1)").arg(logsList->topLevelItemCount()));
}

QWidget *TmWindow::makeFileTab(QTreeWidget *&list, const QString &sub, const QString &filter)
{
    QWidget *w = new QWidget;
    QVBoxLayout *l = new QVBoxLayout(w);
    list = new QTreeWidget;
    list->setColumnCount(3);
    list->setHeaderLabels(QStringList() << "Name" << "Date" << "Size");
    list->setRootIsDecorated(false);
    list->setSelectionMode(QAbstractItemView::ExtendedSelection);
    list->header()->setSectionResizeMode(0, QHeaderView::Stretch);
    list->header()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    list->header()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
    list->header()->setStretchLastSection(false);
    l->addWidget(list);
    QHBoxLayout *b = new QHBoxLayout;
    QPushButton *add = new QPushButton("Add...");
    QPushButton *del = new QPushButton("Delete");
    QPushButton *open = new QPushButton("Open folder");
    b->addWidget(add);
    b->addWidget(del);
    b->addStretch();
    b->addWidget(open);
    QTreeWidget *lst = list;
    if (sub == "roms")
    {
        QPushButton *openEcu = new QPushButton("Open in FastECU");
        openEcu->setToolTip("Start FastECU with this ROM open (double-click does the same)");
        b->addWidget(openEcu);
        connect(openEcu, &QPushButton::clicked, this, [=]() { openInFastEcu(lst); });
        connect(lst, &QTreeWidget::itemDoubleClicked, this, [=]() { openInFastEcu(lst); });
        connect(lst, &QTreeWidget::currentItemChanged, this, [=](QTreeWidgetItem *it) {
            if (it) jumpToRom(it->text(0));
        });
    }
    l->addLayout(b);
    connect(add, &QPushButton::clicked, this, [=]() { addFiles(lst, sub, filter); });
    connect(del, &QPushButton::clicked, this, [=]() { deleteFiles(lst, sub, filter); });
    connect(open, &QPushButton::clicked, this, [=]() {
        QDesktopServices::openUrl(QUrl::fromLocalFile(core->carDir(selectedCar()) + "/" + sub));
    });
    return w;
}

// Newest first
void TmWindow::fillFiles(QTreeWidget *list, const QString &sub, const QString &filter)
{
    list->clear();
    QDir d(core->carDir(selectedCar()) + "/" + sub);
    const QFileInfoList files = d.entryInfoList(filter.split(' '), QDir::Files, QDir::Time);
    for (const QFileInfo &fi : files)
    {
        QTreeWidgetItem *it = new QTreeWidgetItem(list);
        it->setText(0, fi.fileName());
        it->setText(1, fi.lastModified().toString("yyyy-MM-dd hh:mm"));
        it->setText(2, QLocale().formattedDataSize(fi.size(), 0));
        it->setData(0, Qt::UserRole, fi.absoluteFilePath());
        it->setTextAlignment(2, Qt::AlignRight | Qt::AlignVCenter);
    }
}

void TmWindow::addFiles(QTreeWidget *list, const QString &sub, const QString &filter)
{
    const QString car = selectedCar();
    if (car.isEmpty())
        return;
    const bool roms = (sub == "roms");
    QStringList files = tmPickFiles(this, roms ? "Add tunes (ROMs)" : "Add logs",
                                    core->filesRoot() + (roms ? "/roms" : "/datalogs"),
                                    QString(roms ? "ROM" : "Logs") + " (" + filter + ");;All files (*)", true);
    QStringList problems;
    QDir().mkpath(core->carDir(car) + "/" + sub);
    for (const QString &f : files)
        if (tmCopyIn(f, core->carDir(car) + "/" + sub).isEmpty())
            problems << "Could not copy " + f;
    if (!problems.isEmpty())
        QMessageBox::warning(this, "Tune Manager", problems.join("\n"));
    showDetails();
    Q_UNUSED(list);
}

void TmWindow::deleteFiles(QTreeWidget *list, const QString &sub, const QString &filter)
{
    const QList<QTreeWidgetItem *> sel = list->selectedItems();
    if (sel.isEmpty())
        return;
    QStringList names;
    for (QTreeWidgetItem *it : sel)
        names << it->text(0);
    QString msg = (sel.size() == 1 ? "Delete " + names.first() : QString("Delete these %1 files").arg(sel.size()))
                + "?\n\nThey go to FastECU-Files/Recycle-Bin (emptied after 30 days on the R36S).";
    if (sel.size() > 1 && sel.size() <= 10)
        msg += "\n\n" + names.join("\n");
    if (QMessageBox::question(this, "Tune Manager", msg, QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes)
        return;
    QStringList problems;
    for (QTreeWidgetItem *it : sel)
        if (!tmRecycle(core->filesRoot(), it->data(0, Qt::UserRole).toString()))
            problems << "Could not delete " + it->text(0);
    if (!problems.isEmpty())
        QMessageBox::warning(this, "Tune Manager", problems.join("\n"));
    showDetails();
    Q_UNUSED(sub); Q_UNUSED(filter);
}

// Start FastECU with the selected ROM. FastECU must be set to this car (its definitions,
// protocol, logging setup), so switch first if another car / None is active.
void TmWindow::openInFastEcu(QTreeWidget *list)
{
    const QList<QTreeWidgetItem *> sel = list->selectedItems();
    if (sel.isEmpty())
    {
        QMessageBox::information(this, "Open in FastECU", "Pick a tune in the list first.");
        return;
    }
    const QString rom = sel.first()->data(0, Qt::UserRole).toString();
    const QString car = selectedCar();
    QString err, how;
    if (core->fastEcuRunning())
    {
        QMessageBox::information(this, "Open in FastECU",
            "FastECU is already open.\nOpen the ROM there (File > Open), or close FastECU and try again.");
        return;
    }
    if (car != core->activeCar())
    {
        const QString active = core->activeCar().isEmpty() ? QString(NONE_TEXT) : core->activeCar();
        if (QMessageBox::question(this, "Open in FastECU",
                "FastECU is set to " + active + ".\nSwitch to " + car + " and open " + sel.first()->text(0) + "?",
                QMessageBox::Yes | QMessageBox::No, QMessageBox::Yes) != QMessageBox::Yes)
            return;
        if (!core->use(car, &err))
        {
            QMessageBox::warning(this, "Open in FastECU", err);
            return;
        }
        refresh(car);
        tabs->setCurrentIndex(1);
    }
    if (r36s)
    {
        // The launcher starts FastECU with this ROM once Tune Manager has closed
        QFile f(openRomFile);
        if (openRomFile.isEmpty() || !f.open(QFile::WriteOnly | QFile::Truncate))
        {
            QMessageBox::warning(this, "Open in FastECU", "Could not hand the ROM to the launcher.");
            return;
        }
        f.write(rom.toUtf8());
        f.close();
        finishR36s("Starting FastECU");
        return;
    }
    if (!core->startFastEcu(rom, &how, &err))
        QMessageBox::warning(this, "Open in FastECU", err);
}

// ---------------------------------------------------------------- Notes (About My Tune)

QWidget *TmWindow::makeNotesTab()
{
    QWidget *w = new QWidget;
    QVBoxLayout *l = new QVBoxLayout(w);
    notesEdit = new QPlainTextEdit;
    notesEdit->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    notesEdit->setLineWrapMode(QPlainTextEdit::WidgetWidth);
    notesEdit->setTabChangesFocus(true);     // Tab / R1 moves on instead of typing a tab
    l->addWidget(notesEdit, 1);
    notesKeyboard = new TmKeyboard;
    notesKeyboard->setVisible(false);
    l->addWidget(notesKeyboard);
    QHBoxLayout *b = new QHBoxLayout;
    QPushButton *addBtn = new QPushButton("Add note...");
    addBtn->setToolTip("One line with the time, under the selected tune's heading");
    notesKbBtn = new QPushButton("Keyboard");
    notesKbBtn->setCheckable(true);
    QPushButton *saveBtn = new QPushButton("Save");
    notesStatus = new QLabel;
    b->addWidget(addBtn);
    b->addWidget(notesKbBtn);
    b->addWidget(notesStatus, 1);
    b->addWidget(saveBtn);
    l->addLayout(b);

    connect(addBtn, &QPushButton::clicked, this, [this]() { addNote(); });
    connect(saveBtn, &QPushButton::clicked, this, [this]() { saveNotes(); });
    connect(notesKbBtn, &QPushButton::toggled, this, [this](bool on) {
        notesKeyboard->setVisible(on);
        if (on) notesKeyboard->setFocus(); else notesEdit->setFocus();
    });
    notesKeyboard->onKey = [this](const QString &k) {      // keyboard types into the note
        if (k == "Done") { notesKbBtn->setChecked(false); return; }
        if (k == "Del") notesEdit->textCursor().deletePreviousChar();
        else if (k == "Enter") notesEdit->insertPlainText("\n");
        else if (k == "Space") notesEdit->insertPlainText(" ");
        else notesEdit->insertPlainText(k);
        notesEdit->ensureCursorVisible();
    };
    connect(notesEdit, &QPlainTextEdit::modificationChanged, this, [this](bool m) {
        notesStatus->setText(m ? "not saved" : "saved");
    });
    QShortcut *ctrlS = new QShortcut(QKeySequence::Save, this);
    connect(ctrlS, &QShortcut::activated, this, [this]() { saveNotes(); });
    return w;
}

void TmWindow::loadNotes(const QString &car)
{
    notesCar = car;
    QSignalBlocker b(notesEdit);
    notesEdit->clear();
    if (car.isEmpty())
        return;
    QFile f(core->carDir(car) + "/about.txt");
    if (f.open(QFile::ReadOnly | QFile::Text))
        notesEdit->setPlainText(QString::fromUtf8(f.readAll()));
    else
        notesEdit->setPlainText("== " + car + " ==\n\n== BUILD ==\nTurbo:\nInjectors:\nFuel:\nMAF:\nMods:\n\n== CHANGE LOG ==\n");
    notesEdit->document()->setModified(false);
    notesStatus->setText("saved");
    addRevisionHeadings();
}

bool TmWindow::saveNotes()
{
    if (notesCar.isEmpty() || !notesEdit->document()->isModified())
        return true;
    QSaveFile f(core->carDir(notesCar) + "/about.txt");
    if (!f.open(QFile::WriteOnly | QFile::Text))
    {
        QMessageBox::warning(this, "Notes", "Could not save " + f.fileName());
        return false;
    }
    f.write(notesEdit->toPlainText().toUtf8());
    if (!f.commit())
    {
        QMessageBox::warning(this, "Notes", "Could not save " + f.fileName());
        return false;
    }
    notesEdit->document()->setModified(false);
    return true;
}

// "-- V9  E2VG221D_V9_2026-11-22_22h40.bin  (2026-11-22) --" for every ROM in roms/ that the
// note doesn't mention yet, newest at the top of the change log. Deleted ROMs keep their heading.
void TmWindow::addRevisionHeadings()
{
    if (notesCar.isEmpty())
        return;
    // R36S: FastECU's Save calibration as writes its own entry into about.txt. Read the file again
    // first (unless the note is being typed in here), so it isn't saved over with the older copy.
    if (!notesEdit->document()->isModified())
    {
        QFile f(core->carDir(notesCar) + "/about.txt");
        if (f.open(QFile::ReadOnly | QFile::Text))
        {
            const QString disk = QString::fromUtf8(f.readAll());
            if (disk != notesEdit->toPlainText())
            {
                QSignalBlocker b(notesEdit);
                notesEdit->setPlainText(disk);
                notesEdit->document()->setModified(false);
            }
        }
    }
    const QString text = notesEdit->toPlainText();
    QFileInfoList roms = QDir(core->carDir(notesCar) + "/roms")
            .entryInfoList(QStringList() << "*.bin" << "*.BIN" << "*.hex" << "*.HEX", QDir::Files, QDir::Time | QDir::Reversed);
    QStringList lines;      // oldest first; each is inserted at the top -> newest ends up first
    for (const QFileInfo &fi : roms)
    {
        if (text.contains(fi.fileName()))
            continue;
        QRegularExpressionMatch m = QRegularExpression("_V(\\d+)_").match(fi.fileName());
        QString v = m.hasMatch() ? "V" + m.captured(1) + "  " : QString();
        lines << "-- " + v + fi.fileName() + "  (" + fi.lastModified().toString("yyyy-MM-dd") + ") --";
    }
    if (lines.isEmpty())
        return;

    QTextDocument *doc = notesEdit->document();
    QTextBlock log;
    for (QTextBlock b = doc->begin(); b.isValid(); b = b.next())
        if (b.text().trimmed().startsWith("== CHANGE LOG"))
            log = b;
    QTextCursor c(doc);
    c.beginEditBlock();
    if (!log.isValid())
    {
        c.movePosition(QTextCursor::End);
        c.insertText((doc->toPlainText().endsWith('\n') || doc->isEmpty() ? QString() : QString("\n")) + "\n== CHANGE LOG ==");
        log = doc->lastBlock();
    }
    for (const QString &h : lines)
    {
        c.setPosition(log.position() + log.length() - 1);   // end of the CHANGE LOG line
        c.insertText("\n" + h);
    }
    c.endEditBlock();
    saveNotes();        // headings are kept even if the note is never touched
}

QString TmWindow::selectedRom() const
{
    QTreeWidgetItem *it = tunesList->currentItem();
    return it ? it->text(0) : QString();
}

void TmWindow::jumpToRom(const QString &file)
{
    if (file.isEmpty())
        return;
    QTextCursor c = notesEdit->document()->find(file);
    if (c.isNull())
        return;
    c.movePosition(QTextCursor::StartOfBlock);
    notesEdit->setTextCursor(c);
    notesEdit->centerCursor();
}

// One line with the date + time, at the end of the selected tune's section
// (or the newest one when no tune is picked).
void TmWindow::addNote()
{
    if (notesCar.isEmpty())
        return;
    QDialog dlg(this);
    dlg.setWindowTitle("Add note");
    QVBoxLayout *lay = new QVBoxLayout(&dlg);
    const QString rom = selectedRom();
    lay->addWidget(new QLabel(rom.isEmpty() ? QString("Note for the newest tune:") : "Note for " + rom + ":"));
    QLineEdit *edit = new QLineEdit;
    lay->addWidget(edit);
    TmKeyboard *kb = new TmKeyboard;
    lay->addWidget(kb);
    QLabel *hint = new QLabel("Type, or use the keys: arrows move, Enter presses. Done = add the note, Esc = cancel.");
    hint->setWordWrap(true);
    lay->addWidget(hint);
    kb->onKey = [&](const QString &k) {
        if (k == "Done" || k == "Enter") { dlg.accept(); return; }
        QString t = edit->text();
        if (k == "Del") t.chop(1);
        else if (k == "Space") t += ' ';
        else t += k;
        edit->setText(t);
    };
    connect(edit, &QLineEdit::returnPressed, &dlg, &QDialog::accept);
    if (g_tmR36s) kb->setFocus(); else edit->setFocus();
    dlg.resize(620, 330);
    if (dlg.exec() != QDialog::Accepted || edit->text().trimmed().isEmpty())
        return;

    const QString line = QDateTime::currentDateTime().toString("MM-dd hh:mm") + "  " + edit->text().trimmed();
    addRevisionHeadings();
    QTextDocument *doc = notesEdit->document();

    // Find the section: the selected tune's heading, else the first heading in the change log
    QTextBlock head;
    for (QTextBlock b = doc->begin(); b.isValid(); b = b.next())
    {
        const QString t = b.text().trimmed();
        if (!t.startsWith("-- "))
            continue;
        if (rom.isEmpty() ? true : t.contains(rom)) { head = b; break; }
    }
    QTextCursor c(doc);
    if (head.isValid())
    {
        QTextBlock last = head;     // last line before the next heading / section
        for (QTextBlock b = head.next(); b.isValid(); b = b.next())
        {
            const QString t = b.text().trimmed();
            if (t.startsWith("-- ") || t.startsWith("== "))
                break;
            if (!t.isEmpty())
                last = b;
        }
        c.setPosition(last.position() + last.length() - 1);
        c.insertText("\n" + line);
    }
    else
    {
        c.movePosition(QTextCursor::End);
        c.insertText((doc->toPlainText().endsWith('\n') ? QString() : QString("\n")) + line);
    }
    notesEdit->setTextCursor(c);
    notesEdit->centerCursor();
    saveNotes();
    tabs->setCurrentIndex(3);
}

void TmWindow::setR36s(const QString &openFile)
{
    r36s = true;
    openRomFile = openFile;
    g_tmR36s = true;
    folderBtn->hide();          // no file manager on the R36S
    QPushButton *quit = new QPushButton("Quit");
    btnRow->addWidget(quit);
    carList->setMinimumWidth(150);
    carList->setMaximumWidth(190);
    connect(quit, &QPushButton::clicked, this, &QWidget::close);
    QShortcut *esc = new QShortcut(QKeySequence(Qt::Key_Escape), this);
    connect(esc, &QShortcut::activated, this, &QWidget::close);
    hintLabel->setText("L1/R1 = next part   D-pad = move   Y = choose   Select = tick   B = quit / cancel");
    for (QPushButton *b : findChildren<QPushButton *>())
        b->setText(b->text().remove("..."));
    // Y (Enter) presses a button, uses a car, opens a tune
    for (QWidget *w : findChildren<QPushButton *>())
        w->installEventFilter(this);
    carList->installEventFilter(this);
    tunesList->installEventFilter(this);
    for (QPushButton *b : findChildren<QPushButton *>())
        if (b->text() == "Open folder")
            b->hide();                              // no file manager on the R36S
    carList->setFocus();
}

bool TmWindow::eventFilter(QObject *obj, QEvent *ev)
{
    if (obj == carList && ev->type() == QEvent::KeyPress)
    {
        // Left: fold the owner (from one of its cars too: goes to the owner's line). Right: open it.
        const int k = static_cast<QKeyEvent *>(ev)->key();
        QListWidgetItem *it = carList->currentItem();
        if (it && (k == Qt::Key_Left || k == Qt::Key_Right))
        {
            QListWidgetItem *header = nullptr;
            if (!it->data(TM_OWNER_ROLE).toString().isEmpty())
                header = it;
            else if (k == Qt::Key_Left && !TmCore::ownerOf(it->data(Qt::UserRole).toString()).isEmpty())
                for (int r = carList->row(it) - 1; r >= 0 && !header; r--)
                    if (!carList->item(r)->data(TM_OWNER_ROLE).toString().isEmpty())
                        header = carList->item(r);
            if (header)
            {
                carList->setCurrentItem(header);
                toggleOwner(header, k == Qt::Key_Right ? 1 : 0);
                return true;
            }
        }
    }
    if (r36s && ev->type() == QEvent::KeyPress)
    {
        int k = static_cast<QKeyEvent *>(ev)->key();
        if (k == Qt::Key_Return || k == Qt::Key_Enter)
        {
            if (QPushButton *b = qobject_cast<QPushButton *>(obj)) { b->click(); return true; }
            if (obj == carList) { useCar(); return true; }
            if (obj == tunesList) { openInFastEcu(tunesList); return true; }
        }
    }
    return QWidget::eventFilter(obj, ev);
}

void TmWindow::finishR36s(const QString &text)
{
    saveNotes();
    QLabel *cover = new QLabel(text, this);
    cover->setAlignment(Qt::AlignCenter);
    cover->setStyleSheet("background: black; color: white; font-size: 28px;");
    cover->setGeometry(rect());
    cover->show();
    cover->raise();
    cover->repaint();
    // the last picture stays on the screen while the menu (or FastECU) starts
    QTimer::singleShot(300, qApp, &QCoreApplication::quit);
}

void TmWindow::closeEvent(QCloseEvent *e)
{
    saveNotes();
    QWidget::closeEvent(e);
}

// ---------------------------------------------------------------- on-screen keyboard

TmKeyboard::TmKeyboard(QWidget *parent) : QWidget(parent)
{
    const QStringList rows = { "1234567890-", "qwertyuiop/", "asdfghjkl:'", "zxcvbnm,.%+" };
    for (int r = 0; r < rows.size(); r++)
        for (int i = 0; i < rows.at(r).size(); i++)
            keys << Key{ QString(rows.at(r).at(i)), r, double(i), 1.0 };
    keys << Key{ "Shift", 4, 0, 2 } << Key{ "Space", 4, 2, 4 } << Key{ "Del", 4, 6, 1.5 }
         << Key{ "Enter", 4, 7.5, 1.5 } << Key{ "Done", 4, 9, 2 };
    setFocusPolicy(Qt::StrongFocus);
    setMinimumHeight(150);
}

QSize TmKeyboard::sizeHint() const { return QSize(560, 170); }

QRectF TmKeyboard::keyRect(const Key &k) const
{
    const double kw = width() / 11.0, kh = height() / 5.0;
    return QRectF(k.col * kw + 2, k.row * kh + 2, k.width * kw - 4, kh - 4);
}

QString TmKeyboard::shown(const Key &k) const
{
    if (k.text.size() != 1)
        return k.text;
    if (!shift)
        return k.text;
    static const QString from = "1234567890-/:'.,%+", to = "!@#$&*()=_?;\"><~^ ";
    int i = from.indexOf(k.text);
    return i >= 0 && to.at(i) != ' ' ? QString(to.at(i)) : k.text.toUpper();
}

void TmKeyboard::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    for (int i = 0; i < keys.size(); i++)
    {
        const Key &k = keys.at(i);
        QRectF r = keyRect(k);
        bool sel = (i == at) && hasFocus();
        p.setPen(palette().color(QPalette::Mid));
        p.setBrush(sel ? palette().color(QPalette::Highlight)
                       : (k.text == "Shift" && shift ? palette().color(QPalette::Midlight) : palette().color(QPalette::Button)));
        p.drawRoundedRect(r, 4, 4);
        p.setPen(sel ? palette().color(QPalette::HighlightedText) : palette().color(QPalette::ButtonText));
        p.drawText(r, Qt::AlignCenter, shown(k));
    }
}

void TmKeyboard::step(int dr, int dc)
{
    const Key &cur = keys.at(at);
    if (dc)
    {
        // same row, next / previous key (wraps)
        QList<int> row;
        for (int i = 0; i < keys.size(); i++)
            if (keys.at(i).row == cur.row) row << i;
        int pos = row.indexOf(at);
        at = row.at((pos + dc + row.size()) % row.size());
    }
    else
    {
        int r = (cur.row + dr + 5) % 5;
        double centre = cur.col + cur.width / 2;
        int best = at;
        double bd = 1e9;
        for (int i = 0; i < keys.size(); i++)
            if (keys.at(i).row == r)
            {
                double d = qAbs(keys.at(i).col + keys.at(i).width / 2 - centre);
                if (d < bd) { bd = d; best = i; }
            }
        at = best;
    }
    update();
}

void TmKeyboard::press(int i)
{
    if (i < 0 || i >= keys.size())
        return;
    at = i;
    const QString t = keys.at(i).text;
    if (t == "Shift") { shift = !shift; update(); return; }
    if (onKey) onKey(t.size() == 1 ? shown(keys.at(i)) : t);
    if (t.size() == 1 && shift) shift = false;   // capital for one letter
    update();
}

void TmKeyboard::keyPressEvent(QKeyEvent *e)
{
    switch (e->key())
    {
    case Qt::Key_Left:  step(0, -1); break;
    case Qt::Key_Right: step(0, 1); break;
    case Qt::Key_Up:    step(-1, 0); break;
    case Qt::Key_Down:  step(1, 0); break;
    case Qt::Key_Return: case Qt::Key_Enter: press(at); break;
    case Qt::Key_Backspace: if (onKey) onKey("Del"); break;
    case Qt::Key_Space: if (onKey) onKey("Space"); break;
    default:
        if (e->text().size() == 1 && e->text().at(0).isPrint() && onKey)   // a real keyboard types too
            onKey(e->text());
        else
            QWidget::keyPressEvent(e);
    }
}

void TmKeyboard::mousePressEvent(QMouseEvent *e)
{
    setFocus();
    for (int i = 0; i < keys.size(); i++)
        if (keyRect(keys.at(i)).contains(e->pos()))
        {
            press(i);
            return;
        }
}

// ================================================================= picture crop

static const int OUT_W = 640, OUT_H = 480;

class TmCropView : public QWidget
{
public:
    QImage img;
    double minScale = 1.0;   // smallest zoom that still fills the frame
    double scale = 1.0;      // picture pixels -> output pixels
    QPointF centre;          // picture point shown in the middle of the frame
    QSlider *slider = nullptr;
    double viewScale = 0.75; // output pixels -> screen pixels (frame shown at 480 x 360)
    QPoint lastMouse;

    explicit TmCropView(const QImage &i, double vs, QWidget *parent = nullptr) : QWidget(parent), img(i)
    {
        viewScale = vs;
        minScale = qMax(double(OUT_W) / img.width(), double(OUT_H) / img.height());
        scale = minScale;
        centre = QPointF(img.width() / 2.0, img.height() / 2.0);
        setFixedSize(int(OUT_W * viewScale), int(OUT_H * viewScale));
        setFocusPolicy(Qt::StrongFocus);
        setCursor(Qt::OpenHandCursor);
    }
    void clamp()
    {
        scale = qBound(minScale, scale, minScale * 4.0);
        double hw = OUT_W / scale / 2.0, hh = OUT_H / scale / 2.0;   // half the frame, in picture pixels
        centre.setX(qBound(hw, centre.x(), img.width() - hw));
        centre.setY(qBound(hh, centre.y(), img.height() - hh));
        if (slider)
        {
            QSignalBlocker b(slider);
            slider->setValue(int(qRound(scale / minScale * 100.0)));
        }
        update();
    }
    void zoomBy(double f) { scale *= f; clamp(); }
    void moveBy(double dx, double dy) { centre += QPointF(dx, dy) / scale; clamp(); }   // dx, dy in output pixels
    QImage render(int w, int h) const
    {
        QImage out(w, h, QImage::Format_RGB32);
        out.fill(Qt::black);
        QPainter p(&out);
        p.setRenderHint(QPainter::SmoothPixmapTransform);
        double s = scale * w / OUT_W;
        p.translate(w / 2.0, h / 2.0);
        p.scale(s, s);
        p.translate(-centre);
        p.drawImage(0, 0, img);
        return out;
    }
protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.drawImage(0, 0, render(width(), height()));
        p.setPen(QPen(Qt::white, 1, Qt::DashLine));
        p.drawRect(rect().adjusted(0, 0, -1, -1));
    }
    void mousePressEvent(QMouseEvent *e) override { lastMouse = e->pos(); setCursor(Qt::ClosedHandCursor); }
    void mouseReleaseEvent(QMouseEvent *) override { setCursor(Qt::OpenHandCursor); }
    void mouseMoveEvent(QMouseEvent *e) override
    {
        QPoint d = e->pos() - lastMouse;
        lastMouse = e->pos();
        moveBy(-d.x() / viewScale, -d.y() / viewScale);   // drag = the picture follows the mouse
    }
    void wheelEvent(QWheelEvent *e) override { zoomBy(e->angleDelta().y() > 0 ? 1.1 : 1 / 1.1); }
    void keyPressEvent(QKeyEvent *e) override
    {
        const double step = 20;
        switch (e->key())
        {
        case Qt::Key_Left:  moveBy(-step, 0); break;
        case Qt::Key_Right: moveBy(step, 0); break;
        case Qt::Key_Up:    moveBy(0, -step); break;
        case Qt::Key_Down:  moveBy(0, step); break;
        case Qt::Key_Plus: case Qt::Key_Equal: case Qt::Key_PageUp:   zoomBy(1.1); break;
        case Qt::Key_Minus: case Qt::Key_PageDown:                    zoomBy(1 / 1.1); break;
        default: QWidget::keyPressEvent(e);
        }
    }
};

TmCropDialog::TmCropDialog(const QImage &img, QWidget *parent) : QDialog(parent)
{
    setWindowTitle("Menu picture - zoom and move");
    QVBoxLayout *lay = new QVBoxLayout(this);
    QLabel *hint = new QLabel("This frame is exactly what is saved (640 x 480, the R36S screen).\n"
                              "Drag or arrow keys = move.   Wheel, + / - or the slider = zoom.");
    lay->addWidget(hint);
    view = new TmCropView(img, g_tmR36s ? 0.55 : 0.75);
    lay->addWidget(view, 0, Qt::AlignHCenter);
    QHBoxLayout *zl = new QHBoxLayout;
    zl->addWidget(new QLabel("Zoom:"));
    QSlider *slider = new QSlider(Qt::Horizontal);
    slider->setRange(100, 400);
    zl->addWidget(slider, 1);
    QPushButton *fit = new QPushButton("Reset");
    zl->addWidget(fit);
    lay->addLayout(zl);
    view->slider = slider;
    view->clamp();
    connect(slider, &QSlider::valueChanged, this, [this](int v) { view->scale = view->minScale * v / 100.0; view->clamp(); });
    connect(fit, &QPushButton::clicked, this, [this]() {
        view->scale = view->minScale;
        view->centre = QPointF(view->img.width() / 2.0, view->img.height() / 2.0);
        view->clamp();
    });
    QDialogButtonBox *bb = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    lay->addWidget(bb);
    connect(bb, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(bb, &QDialogButtonBox::rejected, this, &QDialog::reject);
    view->setFocus();
    if (g_tmR36s)
    {
        hint->setText("Exactly what is saved (640 x 480). D-pad = move, L2/R2 = zoom, OK when done.");
        tmR36sDialog(this);
    }
}

QImage TmCropDialog::result() const
{
    return view->render(OUT_W, OUT_H);
}

// ================================================================= car dialog

TmCarDialog::TmCarDialog(TmCore *c, const QString &carName, QWidget *parent)
    : QDialog(parent), core(c), name(carName), isNew(carName.isEmpty())
{
    setWindowTitle(isNew ? "New car" : "Edit car - " + TmCore::shownName(carName));
    for (const TmProtocol &p : core->protocols())
        if (p.id >= 0)               // same ones FastECU's Select protocol can set
            protocols << p;

    TmCar car;
    if (isNew)
    {
        // Start from what FastECU is set to now
        QMap<QString, QStringList> cfg;
        QString err;
        core->readCfg(cfg, &err);
        car.protocol = core->protocolOfId(cfg.value("protocol_id").value(0, "-1").toInt());
        car.flashTransport = cfg.value("flash_transport").value(0);
        car.logTransport = cfg.value("log_transport").value(0);
        car.logProtocol = cfg.value("log_protocol").value(0);
        car.defFormat = cfg.value("primary_definition_base").value(0) == "romraider" ? "romraider" : "ecuflash";
    }
    else
    {
        core->loadCar(carName, car);
        if (car.protocol.isEmpty())      // older car.ini
            car.protocol = core->protocolOfId(core->protocolId(car));
    }
    rrChecked = car.romraiderFiles;
    ecuflashFolder = car.ecuflashFolder;

    QWidget *content = new QWidget;           // in a scroll area on the R36S
    QVBoxLayout *lay = new QVBoxLayout(content);
    QFormLayout *form = new QFormLayout;
    lay->addLayout(form);

    // Group (owner's name): only groups the cars in the list (TuneManager/<group>/<car>/).
    // Edit: another group moves the car's folder. A new name makes a new group.
    ownerBox = new QComboBox;
    ownerBox->setEditable(true);
    ownerBox->setInsertPolicy(QComboBox::NoInsert);
    ownerBox->addItem(QString());
    ownerBox->addItems(core->owners());
    ownerBox->lineEdit()->setPlaceholderText("none - e.g. Victor");
    ownerBox->setCurrentText(TmCore::ownerOf(carName));
    ownerBox->setToolTip("The owner's name the car is listed under (e.g. Victor). Pick one or type a new one.");
    {
        QHBoxLayout *orow = new QHBoxLayout;
        orow->addWidget(ownerBox, 1);
        QPushButton *kbOwner = new QPushButton("Keyboard");
        orow->addWidget(kbOwner);
        connect(kbOwner, &QPushButton::clicked, this, [this]() {
            QString t = ownerBox->currentText();
            if (tmKeyboardText(this, "Owner", "Owner:", t))
                ownerBox->setCurrentText(t);
        });
        form->addRow("Owner:", orow);
    }

    nameEdit = new QLineEdit(TmCore::shortName(carName));
    nameEdit->setPlaceholderText("e.g. WRX MeRpMod");
    nameEdit->setEnabled(isNew);
    if (isNew)
    {
        QHBoxLayout *nr = new QHBoxLayout;
        nr->addWidget(nameEdit, 1);
        QPushButton *kbName = new QPushButton("Keyboard");
        nr->addWidget(kbName);
        connect(kbName, &QPushButton::clicked, this, [this]() {
            QString t = nameEdit->text();
            if (tmKeyboardText(this, "Car name", "Car name:", t))
                nameEdit->setText(t);
        });
        form->addRow("Car name:", nr);
    }
    else
        form->addRow("Car name:", nameEdit);

    protocolBox = new QComboBox;
    protocolBox->setMaxVisibleItems(25);
    protocolBox->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    protocolBox->setMinimumContentsLength(30);     // long descriptions don't widen the window
    for (const TmProtocol &p : protocols)
        protocolBox->addItem(p.name + "   -   " + p.description, p.name);
    int pi = protocolBox->findData(car.protocol);
    protocolBox->setCurrentIndex(pi < 0 ? 0 : pi);
    form->addRow("Protocol:", protocolBox);

    flashBox = new QComboBox;
    logBox = new QComboBox;
    logProtocolLabel = new QLabel;
    QHBoxLayout *tr = new QHBoxLayout;
    tr->addWidget(new QLabel("Flash:"));
    tr->addWidget(flashBox);
    tr->addSpacing(12);
    tr->addWidget(new QLabel("Log:"));
    tr->addWidget(logBox);
    tr->addWidget(logProtocolLabel);
    tr->addStretch();
    form->addRow("Connection:", tr);
    protocolChanged();
    if (flashBox->findText(car.flashTransport) >= 0) flashBox->setCurrentText(car.flashTransport);
    if (logBox->findText(car.logTransport) >= 0) logBox->setCurrentText(car.logTransport);
    connect(protocolBox, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() { protocolChanged(); });

    // Definitions
    QGroupBox *defGroup = new QGroupBox("Definitions");
    QVBoxLayout *dl = new QVBoxLayout(defGroup);
    QHBoxLayout *fr = new QHBoxLayout;
    ecuflashRadio = new QRadioButton("EcuFlash");
    romraiderRadio = new QRadioButton("RomRaider");
    QButtonGroup *formatGroup = new QButtonGroup(this);      // EcuFlash / RomRaider
    formatGroup->addButton(ecuflashRadio);
    formatGroup->addButton(romraiderRadio);
    (car.defFormat == "romraider" ? romraiderRadio : ecuflashRadio)->setChecked(true);
    // Internal = the unit's own library (FastECU-Files/definitions); Custom = this car's definitions/,
    // which travels in the car zip
    internalDefRadio = new QRadioButton("Internal");
    ownCopyCheck = new QRadioButton("Custom");
    QButtonGroup *sourceGroup = new QButtonGroup(this);
    sourceGroup->addButton(internalDefRadio);
    sourceGroup->addButton(ownCopyCheck);
    (car.defSource == "own" ? ownCopyCheck : internalDefRadio)->setChecked(true);
    fr->addWidget(new QLabel("FastECU uses:"));
    fr->addWidget(ecuflashRadio);
    fr->addWidget(romraiderRadio);
    fr->addSpacing(20);
    fr->addWidget(new QLabel("From:"));
    fr->addWidget(internalDefRadio);
    fr->addWidget(ownCopyCheck);
    fr->addStretch();
    dl->addLayout(fr);
    defInfo = new QLabel;
    defInfo->setWordWrap(true);
    dl->addWidget(defInfo);
    defList = new QListWidget;
    defList->setMinimumHeight(90);
    dl->addWidget(defList);
    QHBoxLayout *db = new QHBoxLayout;
    addDefBtn = new QPushButton("Add files...");
    remDefBtn = new QPushButton("Remove");
    db->addStretch();
    db->addWidget(addDefBtn);
    db->addWidget(remDefBtn);
    dl->addLayout(db);
    lay->addWidget(defGroup);
    connect(ecuflashRadio, &QRadioButton::toggled, this, [this]() { rebuildDefList(); });
    connect(ownCopyCheck, &QAbstractButton::toggled, this, [this]() { rebuildDefList(); });
    connect(addDefBtn, &QPushButton::clicked, this, [this]() { addDefinitions(); });
    connect(remDefBtn, &QPushButton::clicked, this, [this]() { removeDefinition(); });
    connect(defList, &QListWidget::itemChanged, this, [this](QListWidgetItem *it) {
        if (!(it->flags() & Qt::ItemIsUserCheckable))
            return;
        QString n = it->data(Qt::UserRole + 3).toString();
        rrChecked.removeAll(n);
        if (it->checkState() == Qt::Checked)
            rrChecked << n;
    });
    rebuildDefList();

    // Logger (one file): Default = None's, or pick from FastECU-Files/definitions/Romraider/Logger,
    // or this car's own copy
    QGroupBox *logGroup = new QGroupBox("Logger definition");
    QVBoxLayout *ll = new QVBoxLayout(logGroup);
    QHBoxLayout *lr = new QHBoxLayout;
    loggerDefault = new QRadioButton("Default (same as None)");
    loggerFromList = new QRadioButton("Internal");
    loggerOwnCheck = new QRadioButton("Custom");
    QButtonGroup *loggerGroup = new QButtonGroup(this);
    loggerGroup->addButton(loggerDefault);
    loggerGroup->addButton(loggerFromList);
    loggerGroup->addButton(loggerOwnCheck);
    lr->addWidget(loggerDefault);
    lr->addWidget(loggerFromList);
    lr->addWidget(loggerOwnCheck);
    lr->addStretch();
    ll->addLayout(lr);
    loggerInfo = new QLabel;
    loggerInfo->setWordWrap(true);
    ll->addWidget(loggerInfo);
    loggerList = new QListWidget;
    loggerList->setMinimumHeight(70);
    ll->addWidget(loggerList);
    QHBoxLayout *lb = new QHBoxLayout;
    loggerAddBtn = new QPushButton("Add files...");
    loggerRemBtn = new QPushButton("Remove");
    lb->addStretch();
    lb->addWidget(loggerAddBtn);
    lb->addWidget(loggerRemBtn);
    ll->addLayout(lb);
    lay->addWidget(logGroup);

    // Older car.ini (a full path): show it as shared / own when it is in one of those folders
    if (car.loggerSource == "file")
    {
        const QString path = core->loggerAbs(car.loggerFile);
        if (path.startsWith(core->sharedLoggerDir() + "/"))
        {
            car.loggerSource = "shared";
            car.loggerName = path.mid(core->sharedLoggerDir().length() + 1);
        }
        else if (!isNew && path.startsWith(core->ownLoggerDir(carName) + "/"))
        {
            car.loggerSource = "own";
            car.loggerName = path.mid(core->ownLoggerDir(carName).length() + 1);
        }
        else
        {
            car.loggerSource = "shared";
            car.loggerName = QFileInfo(path).fileName();
        }
    }
    loggerChosen = car.loggerName;
    (car.loggerSource == "default" ? loggerDefault : car.loggerSource == "own" ? loggerOwnCheck : loggerFromList)->setChecked(true);
    connect(loggerDefault, &QRadioButton::toggled, this, [this]() { rebuildLoggerList(); });
    connect(loggerOwnCheck, &QAbstractButton::toggled, this, [this]() { rebuildLoggerList(); });
    connect(loggerList, &QListWidget::currentItemChanged, this, [this](QListWidgetItem *it) {
        if (it && (it->flags() & Qt::ItemIsSelectable))
            loggerChosen = it->data(Qt::UserRole).toString();
    });
    connect(loggerAddBtn, &QPushButton::clicked, this, [this]() {
        // Opens in the car's own Logger folder; go up to the library (or anywhere) to pick more
        const QString own = core->ownLoggerDir(name);
        QDir().mkpath(own);
        QStringList files = tmPickFiles(this, "Add logger definitions", own,
                                        "Logger definition (*.xml *.XML)", true);
        for (const QString &f : files)
            if (!QDir::cleanPath(QFileInfo(f).absoluteFilePath()).startsWith(QDir::cleanPath(own) + "/")
                && !pendingLoggers.contains(f))
                pendingLoggers << f;                    // not in the car yet: copied in on OK
        if (!files.isEmpty())
        {
            const QString last = QDir::cleanPath(QFileInfo(files.last()).absoluteFilePath());
            loggerChosen = last.startsWith(QDir::cleanPath(own) + "/") ? QDir(own).relativeFilePath(last)
                                                                        : QFileInfo(last).fileName();
        }
        rebuildLoggerList();
    });
    connect(loggerRemBtn, &QPushButton::clicked, this, [this]() {
        QListWidgetItem *it = loggerList->currentItem();
        if (!it || !(it->flags() & Qt::ItemIsSelectable))
            return;
        const QString n = it->data(Qt::UserRole).toString();
        if (it->data(Qt::UserRole + 1).toString() == "existing")
            removeLoggers << core->ownLoggerDir(name) + "/" + n;
        for (int i = pendingLoggers.size() - 1; i >= 0; i--)
            if (QFileInfo(pendingLoggers.at(i)).fileName() == n)
                pendingLoggers.removeAt(i);
        if (loggerChosen == n)
            loggerChosen.clear();
        rebuildLoggerList();
    });
    rebuildLoggerList();

    // ROMs + picture
    QHBoxLayout *bottom = new QHBoxLayout;
    QGroupBox *romGroup = new QGroupBox("Starting ROM (copied into roms/)");
    QVBoxLayout *rl = new QVBoxLayout(romGroup);
    romList = new QListWidget;
    romList->setMaximumHeight(70);
    rl->addWidget(romList);
    QPushButton *addRom = new QPushButton("Add ROM...");
    rl->addWidget(addRom);
    bottom->addWidget(romGroup, 2);
    romGroup->setVisible(isNew);          // existing cars: Tunes tab in the main window
    connect(addRom, &QPushButton::clicked, this, [this]() { addRoms(); });

    QGroupBox *picGroup = new QGroupBox("Menu picture (saved as 640x480 background.jpg)");
    QVBoxLayout *pl = new QVBoxLayout(picGroup);
    picLabel = new QLabel;
    picLabel->setFixedSize(128, 96);
    picLabel->setAlignment(Qt::AlignCenter);
    picLabel->setStyleSheet("border: 1px solid gray;");
    QString bg = core->carDir(carName) + "/background.jpg";
    if (!isNew && QFileInfo::exists(bg))
        picLabel->setPixmap(QPixmap(bg).scaled(picLabel->size(), Qt::KeepAspectRatio, Qt::SmoothTransformation));
    else
        picLabel->setText("(none)");
    QPushButton *pickPic = new QPushButton("Pick picture...");
    pl->addWidget(picLabel, 0, Qt::AlignHCenter);
    pl->addWidget(pickPic);
    bottom->addWidget(picGroup, 1);
    lay->addLayout(bottom);
    connect(pickPic, &QPushButton::clicked, this, [this]() { pickPicture(); });

    QVBoxLayout *outer = new QVBoxLayout(this);
    outer->setContentsMargins(lay->contentsMargins());
    lay->setContentsMargins(0, 0, 0, 0);
    QDialogButtonBox *bb = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    connect(bb, &QDialogButtonBox::accepted, this, &TmCarDialog::accept);
    connect(bb, &QDialogButtonBox::rejected, this, &QDialog::reject);
    // The whole form scrolls (R36S 640 x 480, and a PC screen too): nothing is squeezed or cut off;
    // it follows the field that L1/R1 (Tab) moves to
    QScrollArea *sa = new QScrollArea;
    sa->setWidget(content);
    sa->setWidgetResizable(true);
    sa->setFrameShape(QFrame::NoFrame);
    outer->addWidget(sa, 1);
    outer->addWidget(bb);
    connect(qApp, &QApplication::focusChanged, this, [sa, content](QWidget *, QWidget *now) {
        if (now && content->isAncestorOf(now))
            sa->ensureWidgetVisible(now, 10, 40);
    });
    if (g_tmR36s)
        tmR36sDialog(this);
    else
        resize(780, 700);
}

void TmCarDialog::setOwner(const QString &owner)
{
    if (isNew)
        ownerBox->setCurrentText(owner);
}

void TmCarDialog::protocolChanged()
{
    int i = protocolBox->currentIndex();
    flashBox->clear();
    logBox->clear();
    logProtocolLabel->clear();
    if (i < 0 || i >= protocols.size())
        return;
    const TmProtocol &p = protocols.at(i);
    flashBox->addItems(p.flashTransports);
    logBox->addItems(p.logTransports);
    logProtocolLabel->setText(p.logProtocol);
}

// Custom definitions: where a picked file goes in the car's definitions/<sub>
// (sub = ECUFlash | Romraider). A file already in the car's folder stays where it is.
// A file from FastECU-Files/definitions/<sub>/... keeps its place (rommetadata/subaru/x.xml),
// so the car's folder is laid out like the library. From anywhere else: ECUFlash/rommetadata/
// or Romraider/.
static QString tmCustomDest(TmCore *core, const QString &car, const QString &sub, const QString &src)
{
    const QString carSub = QDir::cleanPath(core->carDir(car) + "/definitions/" + sub);
    const QString libSub = QDir::cleanPath(core->filesRoot() + "/definitions/" + sub);
    const QString s = QDir::cleanPath(QFileInfo(src).absoluteFilePath());
    if (s.startsWith(carSub + "/"))
        return s;
    if (s.startsWith(libSub + "/"))
        return carSub + "/" + s.mid(libSub.length() + 1);
    return carSub + (sub == "ECUFlash" ? "/rommetadata/" : "/") + QFileInfo(s).fileName();
}
// The list shows what FastECU will use, for the format + shared/own picked
void TmCarDialog::rebuildDefList()
{
    const bool rr = romraiderRadio->isChecked();
    const bool own = ownCopyCheck->isChecked();
    const QString sub = rr ? "Romraider" : "ECUFlash";
    // EcuFlash: the folder is picked automatically, Internal and Custom alike (Custom = the same
    // place inside the car's definitions/, e.g. ECUFlash/rommetadata). RomRaider: tick the file(s).
    const QString dir = rr ? (own ? core->carDir(name) : core->filesRoot()) + "/definitions/Romraider"
                           : (own ? core->customEcuflashDir(name) : core->sharedEcuflashDir());
    if (!rr)
    {
        int n = 0;
        QDirIterator di(dir, QStringList() << "*.xml" << "*.XML", QDir::Files, QDirIterator::Subdirectories);
        while (di.hasNext()) { di.next(); n++; }
        QString t = (own ? "<b>Custom</b> (this car's folder, sent in the car zip): "
                         : "<b>Internal</b> (this unit's library): ") + dir.toHtmlEscaped()
                    + QString("  (%1 .xml)").arg(n)
                    + "<br>(FastECU follows the includes, e.g. MeRpMod &gt; E2VG221D &gt; 32BITBASE)";
        if (own && n == 0)
            t += "<br><font color='red'>No .xml files there yet.</font>";
        if (own)
            for (const QString &dup : core->duplicateDefinitions(dir))
                t += "<br><font color='red'>Same ID twice: " + dup.toHtmlEscaped() + "</font>";
        defInfo->setText(t);
    }
    else if (own)
        defInfo->setText("<b>Custom</b> (this car's folder, sent in the car zip): " + dir.toHtmlEscaped()
                         + "<br>Tick the file(s) to use. Add files copies more in.");
    else
        defInfo->setText("<b>Internal</b> (this unit's library): " + dir.toHtmlEscaped() + "<br>Tick the file(s) to use:");
 
    const bool showList = rr;            // EcuFlash: one line, no file list (Internal and Custom)
    defList->setVisible(showList);
    addDefBtn->setText("Add files...");
    addDefBtn->setVisible(rr && own);    // only Custom RomRaider copies files in
    remDefBtn->setVisible(rr && own);

    QSignalBlocker block(defList);
    defList->clear();
    if (!showList)
        return;
    QStringList names;
    if (!isNew || !own)
    {
        // RomRaider: also subfolders (e.g. Romraider/Ecu), but not the logger definitions
        QDirIterator di(dir, QStringList() << "*.xml" << "*.XML", QDir::Files, QDirIterator::Subdirectories);
        while (di.hasNext())
        {
            QString f = QDir(dir).relativeFilePath(di.next());
            if (rr && f.split('/').mid(0, f.count('/')).join('/').contains("logger", Qt::CaseInsensitive))
                continue;
            if (!removeDefs.contains(QDir(dir).absoluteFilePath(f)))
                names << f;
        }
        std::sort(names.begin(), names.end(), [](const QString &a, const QString &b) {
            return a.compare(b, Qt::CaseInsensitive) < 0; });
    }
    // A picked file shows where it will be in the car (e.g. rommetadata/subaru/E2UE101I.xml)
    auto relOf = [this, &dir, &sub](const QString &src) {
        return QDir(dir).relativeFilePath(tmCustomDest(core, name, sub, src)); };
    if (own)
        for (const auto &pd : pendingDefs)
            if (pd.first == sub && !names.contains(relOf(pd.second)))
                names << relOf(pd.second);
 
    for (const QString &n : names)
    {
        bool pending = false;
        for (const auto &pd : pendingDefs)
            if (own && pd.first == sub && relOf(pd.second) == n)
                pending = true;

        QListWidgetItem *it = new QListWidgetItem(n + (pending ? "   (new)" : ""), defList);
        it->setData(Qt::UserRole, QDir(dir).absoluteFilePath(n));
        it->setData(Qt::UserRole + 3, n);
        it->setData(Qt::UserRole + 1, pending ? "pending" : "existing");
        if (rr)
        {
            it->setFlags(it->flags() | Qt::ItemIsUserCheckable);
            it->setCheckState(rrChecked.contains(n) ? Qt::Checked : Qt::Unchecked);
        }
        else if (!own)
            it->setFlags(it->flags() & ~Qt::ItemIsSelectable);
    }
    if (names.isEmpty())
    {
        QListWidgetItem *it = new QListWidgetItem(own ? "(no files yet - Add files...)" : "(no .xml files in " + dir + ")", defList);
        it->setFlags(Qt::NoItemFlags);
    }
}

void TmCarDialog::rebuildLoggerList()
{
    const bool def = loggerDefault->isChecked();
    const bool own = loggerOwnCheck->isChecked() && !def;
    const QString dir = own ? core->ownLoggerDir(name) : core->sharedLoggerDir();

    loggerList->setVisible(!def);
    loggerAddBtn->setVisible(own);
    loggerRemBtn->setVisible(own);
    if (def)
        loggerInfo->setText("Uses the logger definition None uses (FastECU Settings > RomRaider Logger File).");
    else if (own)
        loggerInfo->setText("<b>Custom</b>: this car's definitions/Romraider/Logger (sent in the car zip). Pick the one to use:");
    else
        loggerInfo->setText("<b>Internal</b>: pick the logger definition from " + dir.toHtmlEscaped() + ":");

    QSignalBlocker block(loggerList);
    loggerList->clear();
    if (def)
        return;
    QStringList names;
    if (!(isNew && own))
    {
        QDirIterator di(dir, QStringList() << "*.xml" << "*.XML", QDir::Files, QDirIterator::Subdirectories);
        while (di.hasNext())
        {
            QString f = QDir(dir).relativeFilePath(di.next());
            if (!removeLoggers.contains(dir + "/" + f))
                names << f;
        }
    }
    QStringList pendingNames;
    if (own)
        for (const QString &p : pendingLoggers)
            if (!names.contains(QFileInfo(p).fileName()))
            {
                names << QFileInfo(p).fileName();
                pendingNames << QFileInfo(p).fileName();
            }
    std::sort(names.begin(), names.end(), [](const QString &a, const QString &b) {
        return a.compare(b, Qt::CaseInsensitive) < 0; });
    for (const QString &n : names)
    {
        QListWidgetItem *it = new QListWidgetItem(n + (pendingNames.contains(n) ? "   (new)" : ""), loggerList);
        it->setData(Qt::UserRole, n);
        it->setData(Qt::UserRole + 1, pendingNames.contains(n) ? "pending" : "existing");
        if (n == loggerChosen)
            loggerList->setCurrentItem(it);
    }
    if (names.isEmpty())
    {
        QListWidgetItem *it = new QListWidgetItem(own ? "(no files yet - Add files...)" : "(no .xml files in " + dir + ")", loggerList);
        it->setFlags(Qt::NoItemFlags);
    }
}

void TmCarDialog::addDefinitions()
{
    const bool rr = romraiderRadio->isChecked();     // the button only shows for Custom RomRaider
    const QString sub = rr ? "Romraider" : "ECUFlash";
    // Opens in the car's own folder (ECUFlash/rommetadata or Romraider): what is there already.
    // Go up to the library (or anywhere) to pick more; OK copies them in, laid out like the library.
    const QString carSub = core->carDir(name) + "/definitions/" + sub;
    const QString start = rr ? carSub : carSub + "/rommetadata";
    QDir().mkpath(start);
    QStringList files = tmPickFiles(this, rr ? "Add RomRaider definitions" : "Add EcuFlash definitions",
                                    start, "Definitions (*.xml *.XML)", true);
    for (const QString &f : files)
    {
        const QString dest = tmCustomDest(core, name, sub, f);
        const QString rel = QDir(carSub).relativeFilePath(dest);
        if (QDir::cleanPath(QFileInfo(f).absoluteFilePath()) != dest)     // not in the car yet: copy on OK
            pendingDefs << qMakePair(sub, f);
        if (rr && !rrChecked.contains(rel))
            rrChecked << rel;
    }
    rebuildDefList();
}

void TmCarDialog::removeDefinition()
{
    QListWidgetItem *it = defList->currentItem();
    if (!it || !(it->flags() & Qt::ItemIsEnabled))
        return;
    const QString n = it->data(Qt::UserRole + 3).toString();
    const QString sub = romraiderRadio->isChecked() ? "Romraider" : "ECUFlash";
    if (it->data(Qt::UserRole + 1).toString() == "existing")
        removeDefs << it->data(Qt::UserRole).toString();
    const QString carSub = core->carDir(name) + "/definitions/" + sub;
    for (int i = pendingDefs.size() - 1; i >= 0; i--)
        if (pendingDefs.at(i).first == sub &&
            QDir(carSub).relativeFilePath(tmCustomDest(core, name, sub, pendingDefs.at(i).second)) == n)
            pendingDefs.removeAt(i);
    rrChecked.removeAll(n);
    rebuildDefList();
}

void TmCarDialog::addRoms()
{
    QStringList files = tmPickFiles(this, "Add ROM", core->filesRoot() + "/roms",
                                    "ROM (*.bin *.BIN *.hex *.HEX);;All files (*)", true);
    for (const QString &f : files)
    {
        QListWidgetItem *it = new QListWidgetItem(QFileInfo(f).fileName(), romList);
        it->setData(Qt::UserRole, f);
    }
}

void TmCarDialog::pickPicture()
{
    // Start in the car's folder: that is the top of the FASTECU drive (Tuning Data Transfer),
    // and its import/ is one click away; a new car has no folder yet -> Pictures.
    QString start = QDir::homePath() + "/Pictures";
    if (!isNew)
        start = core->carDir(name);
    if (!QDir(start).exists())
        start = QDir::homePath();
    QString f = tmPickFiles(this, "Menu picture", start,
                            "Pictures (*.jpg *.jpeg *.png *.bmp *.gif *.JPG *.JPEG *.PNG *.BMP *.GIF)", false).value(0);
    if (f.isEmpty())
        return;
    QImage img(f);
    if (img.isNull())
    {
        QMessageBox::warning(this, "Menu picture", "Could not open that picture (iPhone HEIC photos: save as JPG first).");
        return;
    }
    TmCropDialog crop(img, this);
    if (crop.exec() != QDialog::Accepted)
        return;
    picResult = crop.result();
    picLabel->setPixmap(QPixmap::fromImage(picResult.scaled(picLabel->size(), Qt::KeepAspectRatio, Qt::SmoothTransformation)));
}

void TmCarDialog::accept()
{
    QString err;
    const QString ownerTyped = ownerBox->currentText().trimmed();
    const QString owner = TmCore::safeName(ownerTyped);
    if (isNew)
    {
        name = TmCore::safeName(nameEdit->text());
        if (name.isEmpty())
        {
            QMessageBox::warning(this, "New car", "Type a name for the car.");
            return;
        }
        if ((name != nameEdit->text().trimmed() || owner != ownerTyped) &&
            QMessageBox::question(this, "New car", "The folder will be called:\n"
                                  + (owner.isEmpty() ? name : owner + "/" + name) + "\nOK?",
                                  QMessageBox::Yes | QMessageBox::No) != QMessageBox::Yes)
            return;
        if (!owner.isEmpty())
            name = owner + "/" + name;
    }
    else if (owner != ownerTyped)
    {
        QMessageBox::warning(this, windowTitle(), "An owner name can only use letters, numbers, space, - _ and .");
        return;
    }
    if ((loggerFromList->isChecked() || loggerOwnCheck->isChecked()) && loggerChosen.isEmpty())
    {
        QMessageBox::warning(this, "Logger definition", "Pick a logger definition in the list, or choose Default.");
        return;
    }
    const bool rr = romraiderRadio->isChecked();
    if (rr && rrChecked.isEmpty() &&
        QMessageBox::question(this, windowTitle(), "No RomRaider file is ticked. Save anyway?",
                              QMessageBox::Yes | QMessageBox::No) != QMessageBox::Yes)
        return;

    // Edit: another owner = the car's folder moves (everything else about the car stays the same)
    if (!isNew && owner != TmCore::ownerOf(name))
    {
        QString moved, warning;
        if (!core->moveCar(name, owner, &moved, &err, &warning))
        {
            QMessageBox::warning(this, windowTitle(), err);
            return;
        }
        name = moved;
        if (!warning.isEmpty())
            QMessageBox::warning(this, windowTitle(), warning);
    }

    TmCar c;
    c.name = name;
    int pi = protocolBox->currentIndex();
    if (pi >= 0 && pi < protocols.size())
        c.protocol = protocols.at(pi).name;
    c.flashTransport = flashBox->currentText();
    c.logTransport = logBox->currentText();
    c.logProtocol = logProtocolLabel->text();
    c.defFormat = rr ? "romraider" : "ecuflash";
    c.defSource = ownCopyCheck->isChecked() ? "own" : "shared";
    c.ecuflashFolder.clear();           // automatic now (Tune Manager picks it like Internal)
    c.romraiderFiles = rr ? rrChecked : QStringList();
    if (loggerDefault->isChecked())
        c.loggerSource = "default";
    else
    {
        c.loggerSource = loggerOwnCheck->isChecked() ? "own" : "shared";
        c.loggerName = loggerChosen;
    }

    if (isNew ? !core->createCar(c, &err) : !core->saveCar(c, &err))
    {
        QMessageBox::warning(this, windowTitle(), err);
        return;
    }

    const QString dir = core->carDir(name);
    QStringList problems;
    for (const QString &f : removeDefs)
        if (!tmRecycle(core->filesRoot(), f))
            problems << "Could not remove " + f;
    for (const auto &pd : pendingDefs)
    {
        const QString dest = tmCustomDest(core, name, pd.first, pd.second);
        if (QDir::cleanPath(QFileInfo(pd.second).absoluteFilePath()) == dest)
            continue;                                   // already in the car
        if (QFileInfo::exists(dest))
 
        {
            if (QMessageBox::question(this, "Definitions", QFileInfo(dest).fileName() + " is already in this car.\nReplace it? (the old one goes to the Recycle-Bin)",
                                      QMessageBox::Yes | QMessageBox::No) != QMessageBox::Yes)
                continue;
            tmRecycle(core->filesRoot(), dest);
        }
        QDir().mkpath(QFileInfo(dest).absolutePath());
        if (!QFile::copy(pd.second, dest))
            problems << "Could not copy " + pd.second;
    }
    for (const QString &f : removeLoggers)
        if (!tmRecycle(core->filesRoot(), f))
            problems << "Could not remove " + f;
    if (!pendingLoggers.isEmpty())
    {
        QDir().mkpath(core->ownLoggerDir(name));
        for (const QString &src : pendingLoggers)
        {
            QString dest = core->ownLoggerDir(name) + "/" + QFileInfo(src).fileName();
            if (QFileInfo::exists(dest))
                tmRecycle(core->filesRoot(), dest);
            if (!QFile::copy(src, dest))
                problems << "Could not copy " + src;
        }
    }
    for (int i = 0; i < romList->count(); i++)
        if (tmCopyIn(romList->item(i)->data(Qt::UserRole).toString(), dir + "/roms").isEmpty())
            problems << "Could not copy " + romList->item(i)->text();

    if (!picResult.isNull())
    {
        const QImage &out = picResult;     // already 640 x 480 from the crop window
        QString bg = dir + "/background.jpg";
        if (QFileInfo::exists(bg))
            tmRecycle(core->filesRoot(), bg);
        if (!out.save(bg, "JPG", 85))
            problems << "Could not save the picture";
    }

    if (!problems.isEmpty())
        QMessageBox::warning(this, windowTitle(), problems.join("\n"));
    QDialog::accept();
}
