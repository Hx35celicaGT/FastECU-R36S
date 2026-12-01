#include "tm_settings.h"
#include "tm_core.h"

#include <QLabel>
#include <QTreeWidget>
#include <QHeaderView>
#include <QListWidget>
#include <QPushButton>
#include <QBoxLayout>
#include <QProcess>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QFile>
#include <QFileInfo>
#include <QDir>
#include <QTimer>
#include <QTimeZone>
#include <QDateTime>
#include <QStorageInfo>
#include <QSysInfo>
#include <QRegularExpression>
#include <QApplication>
#include <QCoreApplication>
#include <cmath>
#include <cstring>
#ifdef __linux__
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <linux/input.h>
#endif

// ---------------------------------------------------------------- small helpers

static QString envOr(const char *name, const QString &def)
{
    return qEnvironmentVariableIsSet(name) ? qEnvironmentVariable(name) : def;
}

// Run a program, wait for it; returns its output (stdout + stderr). code = exit code (-1 = didn't run)
static QString runCmd(const QString &prog, const QStringList &args, int *code = nullptr, int ms = 5000)
{
    QProcess p;
    p.setProcessChannelMode(QProcess::MergedChannels);
    p.start(prog, args);
    if (!p.waitForStarted(2000))
    {
        if (code) *code = -1;
        return QString();
    }
    if (!p.waitForFinished(ms))
    {
        p.kill();
        p.waitForFinished(1000);
        if (code) *code = -1;
        return QString();
    }
    if (code) *code = (p.exitStatus() == QProcess::NormalExit) ? p.exitCode() : -1;
    return QString::fromLocal8Bit(p.readAll()).trimmed();
}

static QString readText(const QString &path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return QString();
    return QString::fromLocal8Bit(f.readAll()).remove(QChar('\0')).trimmed();
}

static bool writeText(const QString &path, const QString &text)
{
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return false;
    const QByteArray b = text.toLocal8Bit();
    return f.write(b) == b.size();
}

static QString arrows(const QString &v) { return "<  " + v + "  >"; }

// Arch R keeps the volume and brightness it puts back at power-on in system.cfg
// (display.brightness=50, audio.volume=34: percent). Settings writes its value there too, so the
// next power-on keeps it. No such file (another OS): nothing is kept, as before.
static void saveSystemValue(const QString &key, int value)
{
    const QString f = envOr("R36S_SYSTEM_CFG", "/storage/.config/system/configs/system.cfg");
    const QString text = readText(f);
    if (text.isEmpty())
        return;
    QStringList lines = text.split('\n');
    const QString line = key + "=" + QString::number(value);
    bool found = false;
    for (QString &l : lines)
        if (l.startsWith(key + "="))
        {
            l = line;
            found = true;
        }
    if (!found)
        lines << line;
    if (writeText(f + ".tmp", lines.join('\n') + "\n"))
    {
        QFile::remove(f);
        QFile::rename(f + ".tmp", f);
    }
}

// Time zones offered (the unit's own zone is added if it isn't one of these)
static const char *ZONES[] = {
    "America/St_Johns", "America/Halifax", "America/Toronto", "America/New_York", "America/Winnipeg",
    "America/Chicago", "America/Regina", "America/Edmonton", "America/Denver", "America/Phoenix",
    "America/Vancouver", "America/Los_Angeles", "America/Anchorage", "Pacific/Honolulu", "UTC",
    "Europe/London", "Europe/Berlin", "Australia/Sydney",
};

// CPU limit choices (r36s-settings.sh cpu_khz)
struct TmCpuChoice { const char *value, *label; };
static const TmCpuChoice CPUS[] = {
    { "816000",  "816 MHz (slower, cooler)" },
    { "1008000", "1008 MHz (recommended)" },
    { "auto",    "Full speed (not recommended)" },
};
static const int N_CPUS = int(sizeof(CPUS) / sizeof(CPUS[0]));

static const int POINTER_MIN = 250, POINTER_MAX = 1200, POINTER_STEP = 50;

// ---------------------------------------------------------------- stick picture (Calibrate stick)

class TmStickView : public QWidget
{
public:
    double x = 0, y = 0;                         // dot, -1..1 (right / down = +)
    bool box = false;                            // measured reach so far
    double bx0 = 0, bx1 = 0, by0 = 0, by1 = 0;
    explicit TmStickView(QWidget *parent = nullptr) : QWidget(parent) { setMinimumHeight(150); }
protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const int r = qMax(20, qMin(width(), height()) / 2 - 8);
        const QPointF c(width() / 2.0, height() / 2.0);
        p.setPen(QPen(QColor(120, 120, 120), 2));
        p.setBrush(QColor(235, 235, 235));
        p.drawEllipse(c, r, r);
        p.drawLine(QPointF(c.x() - r, c.y()), QPointF(c.x() + r, c.y()));
        p.drawLine(QPointF(c.x(), c.y() - r), QPointF(c.x(), c.y() + r));
        if (box)
        {
            p.setPen(QPen(QColor(40, 120, 200), 2, Qt::DashLine));
            p.setBrush(Qt::NoBrush);
            p.drawRect(QRectF(c.x() + bx0 * r, c.y() + by0 * r, (bx1 - bx0) * r, (by1 - by0) * r));
        }
        p.setPen(Qt::NoPen);
        p.setBrush(QColor(200, 40, 40));
        p.drawEllipse(QPointF(c.x() + qBound(-1.2, x, 1.2) * r, c.y() + qBound(-1.2, y, 1.2) * r), 9, 9);
    }
};

// ---------------------------------------------------------------- Settings screen

TmSettingsDialog::TmSettingsDialog(const QString &s, TmCore *c, QWidget *parent)
    : QDialog(parent), script(s), core(c)
{
    pkg = QFileInfo(script).absolutePath();
    setWindowTitle("Settings");
    setFocusPolicy(Qt::StrongFocus);
    QVBoxLayout *lay = new QVBoxLayout(this);
    title = new QLabel("Settings");
    title->setStyleSheet("font-size: 24px; font-weight: bold;");   // px: same size on the PC and the R36S
    lay->addWidget(title);

    tree = new QTreeWidget;
    tree->setColumnCount(2);
    tree->setHeaderHidden(true);
    tree->setRootIsDecorated(false);
    tree->setIndentation(0);
    tree->setStyleSheet("font-size: 18px;");                     // 12 rows fit on 480 lines
    tree->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    tree->header()->setStretchLastSection(true);                 // values get the rest of the width
    tree->header()->setSectionResizeMode(0, QHeaderView::Fixed);
    tree->setColumnWidth(0, 205);                                // "Menu music volume" fits
    tree->installEventFilter(this);
    lay->addWidget(tree, 3);

    songs = new QListWidget;
    songs->setStyleSheet("font-size: 20px;");
    songs->installEventFilter(this);
    songs->hide();
    lay->addWidget(songs, 3);

    info = new QLabel;
    info->setWordWrap(true);
    info->setAlignment(Qt::AlignTop | Qt::AlignLeft);
    info->setStyleSheet("font-size: 17px;");
    info->setTextInteractionFlags(Qt::NoTextInteraction);
    info->hide();
    lay->addWidget(info, 3);

    stickView = new TmStickView;
    stickView->hide();
    lay->addWidget(stickView, 3);

    body = new QLabel;
    body->setWordWrap(true);
    body->setAlignment(Qt::AlignTop | Qt::AlignLeft);
    body->setStyleSheet("font-size: 16px;");
    lay->addWidget(body, 1);

    QHBoxLayout *row = new QHBoxLayout;
    keys = new QLabel;
    keys->setWordWrap(true);
    keys->setStyleSheet("font-size: 15px;");
    row->addWidget(keys, 1);
    backBtn = new QPushButton("Back (B)");
    backBtn->setAutoDefault(false);
    backBtn->setFocusPolicy(Qt::NoFocus);       // A (click) still works
    backBtn->setStyleSheet("font-size: 18px; padding: 6px 14px;");
    row->addWidget(backBtn);
    lay->addLayout(row);
    connect(backBtn, &QPushButton::clicked, this, [this]() { if (page == Main) accept(); else showMain(); });

    connect(tree, &QTreeWidget::currentItemChanged, this, [this]() { message.clear(); showAbout(); updatePreview(); });
    connect(tree, &QTreeWidget::itemClicked, this, [this](QTreeWidgetItem *it, int col) {
        // A (click): on the value = one step right; on an action row = Y
        const int r = tree->indexOfTopLevelItem(it);
        if (r < 0 || r >= rows.size())
            return;
        if (rows[r].enter && !rows[r].step) { rows[r].enter(); return; }
        if (col == 1 && rows[r].step) { rows[r].step(+1); refreshRows(); }
    });
    connect(songs, &QListWidget::itemClicked, this, [this]() { toggleSong(); });
    connect(songs, &QListWidget::currentRowChanged, this, [this]() { updatePreview(); });

    clock = new QTimer(this);
    clock->setInterval(1000);
    connect(clock, &QTimer::timeout, this, [this]() { if (page == Main) showAbout(); });
    clock->start();
    calTimer = new QTimer(this);
    calTimer->setInterval(25);                   // 40 stick readings a second
    connect(calTimer, &QTimer::timeout, this, [this]() { calTick(); });

    readVolume();
    readBrightness();
    readMusic();
    readZone();
    bool ok = false;
    pointer = settingGet("pointer_speed").toInt(&ok);
    if (!ok) pointer = 550;
    cpu = settingGet("cpu_khz");
    if (cpu.isEmpty()) cpu = "1008000";
    theme = settingGet("theme") == "dark" ? "dark" : "light";
    stickCal = settingGet("stick_cal");
    build();
    showMain();
    tree->setCurrentItem(tree->topLevelItem(0));
    setWindowState(Qt::WindowFullScreen);
}

void TmSettingsDialog::addRow(const QString &name, std::function<QString()> value, std::function<void(int)> step,
                              std::function<void()> enter, std::function<QString()> about)
{
    Row r;
    r.name = name;
    r.value = value;
    r.step = step;
    r.enter = enter;
    r.about = about;
    r.item = new QTreeWidgetItem(tree, QStringList() << name << QString());
    r.item->setTextAlignment(1, Qt::AlignRight | Qt::AlignVCenter);
    rows << r;
}

void TmSettingsDialog::build()
{
    // System volume
    addRow("Volume",
        [this]() { return volume < 0 ? QString("not available") : arrows(QString::number(volume) + "%"); },
        [this](int d) { if (volume >= 0) setVolume(qBound(0, volume + 5 * d, 100)); },
        nullptr,
        [this]() { return QString("Sound volume (the same one the volume buttons change). Left / Right: 5% steps. "
                                  "Kept after a restart."); });
    addRow("Test sound", nullptr, nullptr, [this]() { testSound(); },
        [this]() { return QString("Y: play a short sound at this volume."); });

    // Screen brightness
    addRow("Screen brightness",
        [this]() { return blMax <= 0 ? QString("not available") : arrows(QString::number(qRound(blNow * 100.0 / blMax)) + "%"); },
        [this](int d) { if (blMax > 0) setBrightness(qBound(5, qRound(blNow * 100.0 / blMax) + 5 * d, 100)); },
        nullptr,
        [this]() { return QString("Left / Right: 5% steps (not below 5%, so the screen never goes dark). "
                                  "Kept after a restart."); });
 
    // Light / dark look of FastECU, Tune Manager and Voryn (r36s-settings.sh theme; the launchers
    // apply it with qt5ct when an app starts)
    auto toggleTheme = [this]() {
        const QString v = theme == "dark" ? "light" : "dark";
        QString err;
        if (settingSet("theme", v, &err)) theme = v;
        else if (!err.isEmpty()) message = err;
    };
    addRow("Theme",
        [this]() { return arrows(theme == "dark" ? "Dark" : "Light"); },
        [toggleTheme](int) { toggleTheme(); },
        nullptr,                                     // Y does the same (toggle)
        [this]() { return QString("Light or dark colours for FastECU, Tune Manager and Voryn. "
                                  "Used the next time an app starts (map cells keep their colours)."); });

    // Menu music
    addRow("Menu music",
        [this]() { return esFile.isEmpty() ? QString("not available") : arrows(musicOn ? "On" : "Off"); },
        [this](int) { if (!esFile.isEmpty()) setMusic(!musicOn, musicVolume); },
        nullptr,
        [this]() { return esFile.isEmpty()
                   ? QString("The menu's settings file was not found (" + envOr("R36S_ES_SETTINGS", "/storage/.config/emulationstation/es_settings.cfg") + ").")
                   : QString("Music in the Ports menu. Used the next time the menu starts (when you leave Settings)."); });
    addRow("Menu music volume",
        [this]() { return esFile.isEmpty() ? QString("not available") : arrows(QString::number(musicVolume)); },
        [this](int d) { if (!esFile.isEmpty()) setMusic(true, qBound(5, musicVolume + 5 * d, 100)); },
        nullptr,
        [this]() { return QString("Menu music only (the system volume above still applies). Changing it turns the music on."); });
    addRow("Menu songs", [this]() {
            if (musicDir.isEmpty()) return QString("no music folder");
            const int on = songFiles(musicDir).size(), all = on + songFiles(musicOffDir).size();
            return QString("%1 of %2 on").arg(on).arg(all);
        }, nullptr, [this]() { showSongs(); },
        [this]() { return musicDir.isEmpty()
                   ? QString("No music folder (" + envOr("R36S_MUSIC", "/storage/roms/music") + ").")
                   : QString("Y: choose which songs the menu plays. Add songs with Data Transfer (Tuning files, None: menu-music)."); });

    // Pointer
    addRow("Pointer speed",
        [this]() { return arrows(QString::number(pointer)); },
        [this](int d) {
            const int v = qBound(POINTER_MIN, pointer + POINTER_STEP * d, POINTER_MAX);
            QString err;
            if (v != pointer && settingSet("pointer_speed", QString::number(v), &err)) pointer = v;
            else if (!err.isEmpty()) message = err;
        },
        nullptr,
        [this]() { return QString("Left stick pointer, default 550. Changes right away: move the stick to feel it "
                                  "(FastECU, Voryn and Tune Manager use it too)."); });
    addRow("Calibrate stick",
        [this]() { return stickCal.isEmpty() ? QString("not calibrated") : QString("calibrated"); },
        nullptr, [this]() { showCalib(); },
        [this]() { return QString("Pointer slower one way than the other? Y: measure how far this unit's stick "
                                  "really reaches, so every direction is equally fast."); });

    // Time zone
    addRow("Time zone",
        [this]() { return zone.isEmpty() ? QString("not available") : arrows(zone); },
        [this](int d) {
            if (zones.isEmpty()) return;
            int i = zones.indexOf(zone);
            i = (i < 0 ? 0 : (i + d + zones.size()) % zones.size());
            setZone(zones.at(i));
        },
        nullptr,
        [this]() {
            QTimeZone tz(zone.toLatin1());
            const QDateTime now = tz.isValid() ? QDateTime::currentDateTimeUtc().toTimeZone(tz) : QDateTime::currentDateTime();
            return "Now: " + now.toString("ddd yyyy-MM-dd  h:mm:ss AP") +
                   (tz.isValid() ? "  " + tz.abbreviation(now) : QString()) +
                   "\nThe clock itself sets itself (it keeps time with the power off and syncs on Wi-Fi). "
                   "Log and ROM file names use this time.";
        });

    // CPU
    addRow("CPU limit",
        [this]() {
            for (int i = 0; i < N_CPUS; i++)
                if (cpu == CPUS[i].value) return arrows(CPUS[i].label);
            return arrows(QString::number(cpu.toInt() / 1000) + " MHz");
        },
        [this](int d) {
            int i = -1;
            for (int k = 0; k < N_CPUS; k++)
                if (cpu == CPUS[k].value) i = k;
            if (i < 0) i = 1;                         // unknown value: start from 1008
            else i = qBound(0, i + d, N_CPUS - 1);    // no wrap-around: Full speed is only at the end
            setCpu(CPUS[i].value);
        },
        nullptr,
        [this]() {
            if (cpu == "auto")
                return QString("Full speed: Arch R changes the speed by itself (408 - 1416 MHz). "
                               "The lockups of November happened at this setting. Left: back to 1008 MHz.");
            return QString("Held at this speed from power-on, in the menu and in every app. "
                           "1008 MHz = the lockup fix (2026-11-20).");
        });

    // Info, back
    addRow("Device info", nullptr, nullptr, [this]() { showInfo(); },
        [this]() { return QString("Y: versions, OS, free space, IP address, battery."); });
    addRow("Back", nullptr, nullptr, [this]() { accept(); },
        [this]() { return QString("Back to the menu."); });
    refreshRows();
}

void TmSettingsDialog::refreshRows()
{
    for (Row &r : rows)
        r.item->setText(1, r.value ? r.value() : QString());
    showAbout();
    updatePreview();
}

void TmSettingsDialog::showAbout()
{
    if (page != Main)
        return;
    const int r = tree->indexOfTopLevelItem(tree->currentItem());
    QString t = (r >= 0 && r < rows.size() && rows[r].about) ? rows[r].about() : QString();
    if (!message.isEmpty())
        t += "\n" + message;
    body->setText(t);
}

void TmSettingsDialog::showMain()
{
    page = Main;
    title->setText("Settings");
    songs->hide();
    info->hide();
    stickView->hide();
    calTimer->stop();
    tree->show();
    keys->setText("D-pad up / down: choose    Left / Right: change    Y: open / play    B: back to the menu");
    refreshRows();
    tree->setFocus();
}

void TmSettingsDialog::showSongs()
{
    if (musicDir.isEmpty())
        return;
    page = Songs;
    title->setText("Menu songs");
    tree->hide();
    info->hide();
    songs->clear();
    QStringList all;
    for (const QString &f : songFiles(musicDir)) all << f;
    for (const QString &f : songFiles(musicOffDir)) if (!all.contains(f)) all << f;
    all.sort(Qt::CaseInsensitive);
    const QStringList on = songFiles(musicDir);
    for (const QString &f : all)
    {
        QListWidgetItem *it = new QListWidgetItem(f, songs);
        it->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable | Qt::ItemIsUserCheckable);
        it->setCheckState(on.contains(f) ? Qt::Checked : Qt::Unchecked);
    }
    songs->show();
    body->setText(all.isEmpty() ? QString("No songs in " + musicDir + ".\nAdd .mp3 / .ogg files with Data Transfer "
                                          "(Tuning files, None: menu-music).")
                                : QString("Ticked songs play in the menu (in turn). Unticked ones are kept in "
                                          + QFileInfo(musicOffDir).fileName() + "/ next to the music folder."));
    keys->setText("D-pad: choose    Y or Select: on / off    B: back");
    songs->setCurrentRow(0);
    songs->setFocus();
    updatePreview();
}

void TmSettingsDialog::toggleSong()
{
    QListWidgetItem *it = songs->currentItem();
    if (!it)
        return;
    const bool turnOn = it->checkState() != Qt::Checked;
    const QString from = (turnOn ? musicOffDir : musicDir) + "/" + it->text();
    const QString to = (turnOn ? musicDir : musicOffDir) + "/" + it->text();
    QDir().mkpath(QFileInfo(to).absolutePath());
    if (QFile::exists(to))
        QFile::remove(to);                       // same song in both: keep the one being moved
    if (!QFile::rename(from, to))
    {
        body->setText("Could not move " + it->text() + " (" + from + " -> " + to + ").");
        return;
    }
    it->setCheckState(turnOn ? Qt::Checked : Qt::Unchecked);
    if (songFiles(musicDir).isEmpty())
        body->setText("No songs on: the menu plays no music.");
    else
        body->setText(it->text() + (turnOn ? ": on." : ": off."));
}

void TmSettingsDialog::showInfo()
{
    page = Info;
    title->setText("Device info");
    tree->hide();
    songs->hide();
    info->setText(infoText());
    info->show();
    body->clear();
    keys->setText("B: back");
    setFocus();
    updatePreview();
}

QString TmSettingsDialog::infoText()
{
    QStringList l;
    auto line = [&l](const QString &k, const QString &v) { l << "<b>" + k.toHtmlEscaped() + ":</b>  " + v.toHtmlEscaped(); };
    const QString app = pkg + "/app";
    auto fileDate = [](const QString &f) {       // "built 2026-11-25 16:42" or "not installed"
        QFileInfo fi(f);
        return fi.exists() ? "built " + fi.lastModified().toString("yyyy-MM-dd hh:mm") : QString("not installed");
    };
    QString ver = readText(pkg + "/VERSION.txt");
    line("FastECU-R36S", ver.isEmpty() ? QString("?") : ver);
    QString fe = readText(app + "/fastecu-version.txt");
    line("FastECU", (fe.isEmpty() ? QString() : fe + ", ") + fileDate(app + "/FastECU"));
    line("Tune Manager", fileDate(QCoreApplication::applicationFilePath()));
    line("Voryn", fileDate(app + "/flexctl"));
    if (core)
    {
        const QString car = core->activeCar();
        line("Active car", car.isEmpty() ? QString("None (FastECU-Files)") : TmCore::shownName(car));
    }

    QString os;
    for (const QString &r : readText(envOr("R36S_OS_RELEASE", "/etc/os-release")).split('\n'))
        if (r.startsWith("PRETTY_NAME=") || r.startsWith("BUILD_ID=") || r.startsWith("VERSION_ID="))
            os += (os.isEmpty() ? "" : "  ") + r.section('=', 1).remove('"');
    line("OS", os.isEmpty() ? QString("?") : os);
    line("Kernel", QSysInfo::kernelVersion());
    const QString board = readText("/proc/device-tree/model");
    if (!board.isEmpty())
        line("Board", board);

    const QString sys = envOr("R36S_SYS", "/sys");
    QString cpuNow = readText(sys + "/devices/system/cpu/cpufreq/policy0/scaling_max_freq");
    QString cpuMin = readText(sys + "/devices/system/cpu/cpufreq/policy0/scaling_min_freq");
    if (!cpuNow.isEmpty())
    {
        const QString mhz = QString::number(cpuNow.toInt() / 1000);
        line("CPU now", cpuMin == cpuNow ? "held at " + mhz + " MHz"
                                         : QString::number(cpuMin.toInt() / 1000) + " - " + mhz + " MHz");
    }

    auto space = [](const QString &path) {
        QStorageInfo s(path);
        if (!s.isValid() || s.bytesTotal() <= 0) return QString("?");
        return QString("%1 GB free of %2 GB").arg(s.bytesAvailable() / 1e9, 0, 'f', 1).arg(s.bytesTotal() / 1e9, 0, 'f', 1);
    };
    line("Card (FastECU-R36S)", space(pkg));
    if (QFileInfo("/storage").isDir() && QStorageInfo("/storage").rootPath() != QStorageInfo(pkg).rootPath())
        line("Storage", space("/storage"));

    QStringList ips;
    int code = 0;
    const QString ipOut = runCmd("ip", QStringList() << "-4" << "-o" << "addr" << "show", &code, 3000);
    for (const QString &r : ipOut.split('\n'))
    {
        const QStringList f = r.simplified().split(' ');
        const int i = f.indexOf("inet");
        if (i > 0 && i + 1 < f.size() && f.at(1) != "lo")
            ips << f.at(1) + " " + f.at(i + 1).section('/', 0, 0);
    }
    line("IP address", ips.isEmpty() ? QString("none (not connected)") : ips.join(",  "));

    for (const QString &d : QDir(sys + "/class/power_supply").entryList(QDir::Dirs | QDir::NoDotAndDotDot))
    {
        const QString cap = readText(sys + "/class/power_supply/" + d + "/capacity");
        if (!cap.isEmpty())
        {
            line("Battery", cap + "%  " + readText(sys + "/class/power_supply/" + d + "/status"));
            break;
        }
    }
    const QString up = readText("/proc/uptime").section(' ', 0, 0).section('.', 0, 0);
    if (!up.isEmpty())
        line("On for", QString("%1 h %2 min").arg(up.toInt() / 3600).arg((up.toInt() / 60) % 60));
    return l.join("<br>");
}

// ---------------------------------------------------------------- keys

bool TmSettingsDialog::eventFilter(QObject *obj, QEvent *ev)
{
    if (ev->type() != QEvent::KeyPress || (obj != tree && obj != songs))
        return QDialog::eventFilter(obj, ev);
    QKeyEvent *e = static_cast<QKeyEvent *>(ev);
    const int k = e->key();
    const bool enter = k == Qt::Key_Return || k == Qt::Key_Enter;
    if (obj == songs)
    {
        if (enter || k == Qt::Key_Space) { toggleSong(); return true; }
        if (k == Qt::Key_Escape) { showMain(); return true; }
        if (k == Qt::Key_Left || k == Qt::Key_Right) return true;
        return false;
    }
    const int r = tree->indexOfTopLevelItem(tree->currentItem());
    if (r < 0 || r >= rows.size())
        return false;
    if (k == Qt::Key_Left || k == Qt::Key_Right)
    {
        if (rows[r].step)
        {
            message.clear();
            rows[r].step(k == Qt::Key_Left ? -1 : +1);
            refreshRows();
        }
        return true;                                 // never moves the list sideways
    }
    if (enter || k == Qt::Key_Space)
    {
        message.clear();
        if (rows[r].enter) rows[r].enter();
        else if (rows[r].step) { rows[r].step(+1); refreshRows(); }
        return true;
    }
    if (k == Qt::Key_Escape) { accept(); return true; }
    return false;
}

void TmSettingsDialog::keyPressEvent(QKeyEvent *e)
{
    const int k = e->key();
    if (page == Calib)
    {
        const bool enter = k == Qt::Key_Return || k == Qt::Key_Enter;
        if (k == Qt::Key_Escape)
        {
            if (calStage == CalIntro)
                showMain();
            else
            {
                calStage = CalIntro;              // measuring / trying: back to the start, nothing saved
                calShow();
            }
            return;
        }
        if (calStage == CalIntro && enter) { calStart(); return; }
        if (calStage == CalIntro && k == Qt::Key_Space)
        {
            QString err;
            if (stickCal.isEmpty() || settingSet("stick_cal", "", &err))
            {
                stickCal.clear();
                message = "Stick calibration removed: the pointer uses the stick as it is.";
                showMain();
            }
            else
                body->setText(err);
            return;
        }
        if (calStage == CalTry && k == Qt::Key_Space) { calStart(); return; }
        if (calStage == CalTry && enter)
        {
            const int sl = cx - minX, sr = maxX - cx, su = cy - minY, sd = maxY - cy;
            if (qMin(qMin(sl, sr), qMin(su, sd)) < 600)
            {
                calStart();                       // not far enough: measure again
                return;
            }
            const QString cal = QString("%1,%2,%3,%4,%5,%6").arg(minX).arg(cx).arg(maxX).arg(minY).arg(cy).arg(maxY);
            QString err;
            if (settingSet("stick_cal", cal, &err))
            {
                stickCal = cal;
                message = "Stick calibration saved: the pointer uses it now.";
                showMain();
            }
            else
                body->setText(err);
            return;
        }
        return;
    }
    if (page == Info && (k == Qt::Key_Escape || k == Qt::Key_Return || k == Qt::Key_Enter))
    {
        showMain();
        return;
    }
    if (page == Main && k == Qt::Key_Escape)
    {
        accept();
        return;
    }
    QDialog::keyPressEvent(e);
}

void TmSettingsDialog::done(int r)
{
    stopPreview();
    calTimer->stop();
#ifdef __linux__
    if (gpFd >= 0) { ::close(gpFd); gpFd = -1; }
#endif
    QDialog::done(r);
}

void TmSettingsDialog::reject()
{
    if (page == Main)
        QDialog::reject();
    else
        showMain();
}

// ---------------------------------------------------------------- r36s-settings.sh

QString TmSettingsDialog::settingGet(const QString &name)
{
    if (!QFileInfo::exists(script))
        return QString();
    return runCmd("/bin/sh", QStringList() << script << "get" << name).section('\n', -1).trimmed();
}

bool TmSettingsDialog::settingSet(const QString &name, const QString &value, QString *err)
{
    if (!QFileInfo::exists(script))
    {
        if (err) *err = "Not found: " + script;
        return false;
    }
    int code = 0;
    const QString out = runCmd("/bin/sh", QStringList() << script << "set" << name << value, &code);
    if (code != 0 || !out.contains("OK:"))
    {
        if (err) *err = out.isEmpty() ? QString("Could not save " + name) : out.section('\n', -1);
        return false;
    }
    return true;
}

// ---------------------------------------------------------------- volume

void TmSettingsDialog::readVolume()
{
    int code = 0;
    const QString out = runCmd("amixer", QStringList() << "sget" << "Master", &code, 3000);
    const QRegularExpressionMatch m = QRegularExpression("\\[(\\d+)%\\]").match(out);
    volume = (code == 0 && m.hasMatch()) ? m.captured(1).toInt() : -1;
}

void TmSettingsDialog::setVolume(int pct)
{
    int code = 0;
    const QString out = runCmd("amixer", QStringList() << "-q" << "sset" << "Master" << QString::number(pct) + "%", &code, 3000);
    if (code != 0)
    {
        message = "Volume: amixer said: " + out;
        return;
    }
    if (pct > 0)
        runCmd("amixer", QStringList() << "-q" << "sset" << "Master" << "unmute", nullptr, 3000);   // no switch on some units: ignored
    readVolume();
    if (volume >= 0)
        saveSystemValue("audio.volume", volume);          // kept at the next power-on
}

void TmSettingsDialog::testSound()
{
    const QString wav = pkg + "/wait/test-sound.wav";
    if (!QFileInfo::exists(wav))
    {
        message = "Not found: " + wav;
        showAbout();
        return;
    }
    // aplay (ALSA); pw-play / paplay if this Arch R has PipeWire / PulseAudio instead
    for (const QString &player : { QString("aplay"), QString("pw-play"), QString("paplay") })
    {
        QStringList args;
        if (player == "aplay") args << "-q";
        args << wav;
        if (QProcess::startDetached(player, args))
        {
            message = "Playing (" + player + ").";
            showAbout();
            return;
        }
    }
    message = "No sound player found (aplay / pw-play / paplay).";
    showAbout();
}

// ---------------------------------------------------------------- brightness

void TmSettingsDialog::readBrightness()
{
    const QString base = envOr("R36S_SYS", "/sys") + "/class/backlight";
    blDir.clear();
    blMax = blNow = 0;
    for (const QString &d : QDir(base).entryList(QDir::Dirs | QDir::NoDotAndDotDot))
    {
        const int mx = readText(base + "/" + d + "/max_brightness").toInt();
        if (mx > 0)
        {
            blDir = base + "/" + d;
            blMax = mx;
            blNow = readText(blDir + "/brightness").toInt();
            return;
        }
    }
}

void TmSettingsDialog::setBrightness(int pct)
{
    if (blDir.isEmpty())
        return;
    const int v = qMax(1, qRound(blMax * pct / 100.0));
    if (!writeText(blDir + "/brightness", QString::number(v) + "\n"))
        message = "Could not change the brightness (" + blDir + "/brightness).";
    blNow = readText(blDir + "/brightness").toInt();
    saveSystemValue("display.brightness", qRound(blNow * 100.0 / blMax));   // kept at the next power-on
}

// ---------------------------------------------------------------- menu music

static const QRegularExpression ES_MUSIC_RE("<int\\s+name=\"MusicVolume\"\\s+value=\"(\\d+)\"\\s*/>");

void TmSettingsDialog::readMusic()
{
    esFile = envOr("R36S_ES_SETTINGS", "/storage/.config/emulationstation/es_settings.cfg");
    const QString es = readText(esFile);
    if (es.isEmpty() || !es.contains("</config>"))
        esFile.clear();
    int esVol = 55;
    const QRegularExpressionMatch m = ES_MUSIC_RE.match(es);
    if (m.hasMatch())
        esVol = m.captured(1).toInt();
    // Our own copy of on / off + the volume to go back to (MusicVolume 0 = off)
    const QString on = settingGet("menu_music");
    const QString vol = settingGet("menu_music_volume");
    musicOn = on.isEmpty() ? esVol > 0 : on != "off";
    musicVolume = vol.toInt() > 0 ? vol.toInt() : (esVol > 0 ? esVol : 55);

    // The music folder: /storage/roms/music (on these units a link to FastECU-Files/menu-music)
    const QFileInfo link(envOr("R36S_MUSIC", "/storage/roms/music"));
    musicDir = link.exists() ? link.canonicalFilePath() : QString();
    musicOffDir = musicDir.isEmpty() ? QString() : musicDir + "-off";
}

bool TmSettingsDialog::writeEsMusicVolume(int v, QString *err)
{
    QString es = readText(esFile);
    if (!es.contains("</config>"))
    {
        if (err) *err = "The menu's settings file looks wrong: not changed.";
        return false;
    }
    const QString line = QString("<int name=\"MusicVolume\" value=\"%1\" />").arg(v);
    if (ES_MUSIC_RE.match(es).hasMatch())
        es.replace(ES_MUSIC_RE, line);
    else
        es.replace("</config>", "\t" + line + "\n</config>");
    const QString tmp = esFile + ".tmp";
    bool ok = writeText(tmp, es + "\n");
    if (ok)
    {
        QFile::remove(esFile);
        ok = QFile::rename(tmp, esFile);
    }
    if (!ok)
    {
        if (err) *err = "Could not write " + esFile;
        return false;
    }
    return true;
}

void TmSettingsDialog::setMusic(bool on, int vol)
{
    QString err;
    if (!writeEsMusicVolume(on ? vol : 0, &err))
    {
        message = err;
        return;
    }
    musicOn = on;
    musicVolume = vol;
    settingSet("menu_music", on ? "on" : "off", &err);
    settingSet("menu_music_volume", QString::number(vol), &err);
}

QStringList TmSettingsDialog::songFiles(const QString &dir) const
{
    if (dir.isEmpty())
        return QStringList();
    return QDir(dir).entryList(QStringList() << "*.mp3" << "*.ogg" << "*.wav" << "*.flac" << "*.MP3" << "*.OGG"
                                             << "*.WAV" << "*.FLAC", QDir::Files, QDir::Name | QDir::IgnoreCase);
}

// ---------------------------------------------------------------- time zone

void TmSettingsDialog::readZone()
{
    int code = 0;
    zone = runCmd("timedatectl", QStringList() << "show" << "-p" << "Timezone" << "--value", &code, 3000).section('\n', 0, 0).trimmed();
    if (code != 0 || zone.isEmpty() || zone.contains(' '))
    {
        // older systemd: no "show"; /etc/localtime -> .../zoneinfo/America/Toronto
        const QString t = QFileInfo("/etc/localtime").symLinkTarget();
        zone = t.contains("zoneinfo/") ? t.section("zoneinfo/", 1) : QString();
    }
    zones.clear();
    for (const char *z : ZONES)
        zones << z;
    if (!zone.isEmpty() && !zones.contains(zone))
        zones.prepend(zone);
}

void TmSettingsDialog::setZone(const QString &z)
{
    int code = 0;
    const QString out = runCmd("timedatectl", QStringList() << "set-timezone" << z, &code, 5000);
    if (code != 0)
    {
        message = "Time zone not changed: " + (out.isEmpty() ? QString("timedatectl failed") : out);
        return;
    }
    zone = z;
}

// ---------------------------------------------------------------- CPU

void TmSettingsDialog::setCpu(const QString &v)
{
    if (v == cpu)
        return;
    QString err;
    if (!settingSet("cpu_khz", v, &err))
    {
        message = err;
        return;
    }
    cpu = v;
    int code = 0;
    const QString out = runCmd("/bin/sh", QStringList() << script << "cpu", &code);
    message = out.section('\n', -1);
}

// ---------------------------------------------------------------- Shut Down

TmShutdownScreen::TmShutdownScreen(const QString &f, QWidget *parent) : QWidget(parent), answerFile(f)
{
    setWindowTitle("Shut Down");
    setFocusPolicy(Qt::StrongFocus);
    setAttribute(Qt::WA_OpaquePaintEvent);
}

void TmShutdownScreen::paintEvent(QPaintEvent *)
{
    QPainter p(this);
    p.fillRect(rect(), Qt::black);
    p.setPen(Qt::white);
    QFont f = font();
    const int h = height(), w = width();
    if (going)
    {
        f.setPixelSize(30);
        p.setFont(f);
        p.drawText(QRect(0, h / 2 - 50, w, 40), Qt::AlignCenter, "Shutting down...");
        f.setPixelSize(18);
        p.setFont(f);
        p.setPen(QColor(200, 200, 200));
        p.drawText(QRect(0, h / 2 + 5, w, 30), Qt::AlignCenter, "Wait for the screen to go dark.");
        return;
    }
    f.setPixelSize(30);
    f.setBold(true);
    p.setFont(f);
    p.drawText(QRect(0, h / 2 - 110, w, 44), Qt::AlignCenter, "Shut down the R36S?");
    f.setBold(false);
    f.setPixelSize(18);
    p.setFont(f);
    p.setPen(QColor(200, 200, 200));
    p.drawText(QRect(20, h / 2 - 55, w - 40, 50), Qt::AlignCenter | Qt::TextWordWrap,
               "A USB transfer that is still on is saved back first.");
    // two "buttons"
    const QRect yesRect(w / 2 - 250, h / 2 + 10, 240, 64);
    cancelRect = QRect(w / 2 + 10, h / 2 + 10, 240, 64);
    f.setPixelSize(22);
    p.setFont(f);
    p.setPen(Qt::white);
    p.setBrush(QColor(150, 30, 30));
    p.drawRoundedRect(yesRect, 8, 8);
    p.drawText(yesRect, Qt::AlignCenter, "Shut down  (A)");
    p.setBrush(QColor(60, 60, 60));
    p.drawRoundedRect(cancelRect, 8, 8);
    p.drawText(cancelRect, Qt::AlignCenter, "Cancel  (B)");
    f.setPixelSize(15);
    p.setFont(f);
    p.setPen(QColor(160, 160, 160));
    p.drawText(QRect(0, h - 40, w, 30), Qt::AlignCenter, "A or Y: shut down      B: back to the menu");
}

void TmShutdownScreen::keyPressEvent(QKeyEvent *e)
{
    if (going)
        return;
    const int k = e->key();
    if (k == Qt::Key_Return || k == Qt::Key_Enter) { yes(); return; }
    if (k == Qt::Key_Escape) { qApp->quit(); return; }
}

void TmShutdownScreen::mousePressEvent(QMouseEvent *e)
{
    if (going || e->button() != Qt::LeftButton)
        return;
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    const QPoint at = e->position().toPoint();
#else
    const QPoint at = e->pos();
#endif
    if (cancelRect.contains(at)) { qApp->quit(); return; }
    yes();                                       // A anywhere else = shut down
}

void TmShutdownScreen::yes()
{
    going = true;
    if (!answerFile.isEmpty())
        writeText(answerFile, "yes\n");
    repaint();
    QApplication::processEvents();
    QTimer::singleShot(300, qApp, &QCoreApplication::quit);   // the picture stays while it powers off
}

// ---------------------------------------------------------------- menu music preview

// A menu song plays while "Menu music" / "Menu music volume" is chosen (if the music is on), and on
// the Menu songs page the highlighted song plays. mpv's volume is cubic; the menu's is linear, so
// mpv gets the cube root to sound about the same.
void TmSettingsDialog::updatePreview()
{
    QString file;
    if (page == Main)
    {
        const int r = tree->indexOfTopLevelItem(tree->currentItem());
        const QString name = (r >= 0 && r < rows.size()) ? rows[r].name : QString();
        if ((name == "Menu music" || name == "Menu music volume") && musicOn && !musicDir.isEmpty())
        {
            const QStringList on = songFiles(musicDir);
            if (!on.isEmpty())
                file = musicDir + "/" + on.first();
        }
    }
    else if (page == Songs && songs->currentItem())
    {
        const QString n = songs->currentItem()->text();
        file = QFileInfo::exists(musicDir + "/" + n) ? musicDir + "/" + n : musicOffDir + "/" + n;
    }
    if (file.isEmpty())
        stopPreview();
    else if (file == playing && player && player->state() != QProcess::NotRunning)
        setPreviewVolume();
    else
        playPreview(file);
}

static QString mpvSocket() { return "/tmp/tunemanager-mpv.sock"; }
static int mpvVolume(int menuVolume) { return qRound(100.0 * std::cbrt(qBound(0, menuVolume, 100) / 100.0)); }

void TmSettingsDialog::playPreview(const QString &file)
{
    stopPreview();
    player = new QProcess(this);
    player->setProcessChannelMode(QProcess::MergedChannels);
    player->start("mpv", QStringList() << "--no-video" << "--no-terminal" << "--really-quiet"
                                       << "--loop-file=inf" << "--input-ipc-server=" + mpvSocket()
                                       << "--volume=" + QString::number(mpvVolume(musicVolume)) << file);
    if (!player->waitForStarted(2000))
    {
        player->deleteLater();
        player = nullptr;
        message = "Can't play a preview (mpv not found).";
        showAbout();
        return;
    }
    playing = file;
}

void TmSettingsDialog::setPreviewVolume()
{
#ifdef __linux__
    const QByteArray cmd = QString("{\"command\":[\"set_property\",\"volume\",%1]}\n").arg(mpvVolume(musicVolume)).toUtf8();
    const QByteArray path = mpvSocket().toLocal8Bit();
    int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return;
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    std::strncpy(a.sun_path, path.constData(), sizeof(a.sun_path) - 1);
    if (::connect(fd, reinterpret_cast<sockaddr *>(&a), sizeof a) == 0)
    {
        if (::write(fd, cmd.constData(), cmd.size()) != cmd.size())
            message = "Preview volume not changed.";
    }
    else
        playPreview(playing);                    // socket not ready yet: start again at the new volume
    ::close(fd);
#endif
}

void TmSettingsDialog::stopPreview()
{
    if (!player)
        return;
    player->terminate();
    if (!player->waitForFinished(700))
    {
        player->kill();
        player->waitForFinished(500);
    }
    player->deleteLater();
    player = nullptr;
    playing.clear();
}

// ---------------------------------------------------------------- stick calibration

bool TmSettingsDialog::readStick(int *x, int *y)
{
    const QString fake = qEnvironmentVariable("R36S_FAKE_STICK");
    if (!fake.isEmpty())
    {
        const QStringList v = readText(fake).simplified().split(' ');
        if (v.size() < 2)
            return false;
        *x = v.at(0).toInt();
        *y = v.at(1).toInt();
        return true;
    }
#ifdef __linux__
    if (gpFd < 0)
    {
        QString dev = qEnvironmentVariable("R36S_GAMEPAD");
        if (dev.isEmpty())
        {
            // the joystick (a "js" handler) in /proc/bus/input/devices, like the launchers find it
            for (const QString &block : readText("/proc/bus/input/devices").split("\n\n"))
                for (const QString &line : block.split('\n'))
                    if (line.startsWith("H: Handlers=") && QRegularExpression("\\bjs\\d").match(line).hasMatch())
                    {
                        const QRegularExpressionMatch m = QRegularExpression("\\b(event\\d+)\\b").match(line);
                        if (m.hasMatch() && dev.isEmpty())
                            dev = "/dev/input/" + m.captured(1);
                    }
            if (dev.isEmpty())
                dev = "/dev/input/event3";
        }
        gpFd = ::open(dev.toLocal8Bit().constData(), O_RDONLY | O_NONBLOCK);
        if (gpFd < 0)
            return false;
    }
    // Reading the stick's current position works even while gamepad_mouse has the gamepad to itself
    input_absinfo ix{}, iy{};
    if (ioctl(gpFd, EVIOCGABS(ABS_X), &ix) != 0 || ioctl(gpFd, EVIOCGABS(ABS_Y), &iy) != 0)
        return false;
    *x = ix.value;
    *y = iy.value;
    return true;
#else
    Q_UNUSED(x); Q_UNUSED(y);
    return false;
#endif
}

QString TmSettingsDialog::calText(const QString &cal) const
{
    const QStringList v = cal.split(',');
    if (v.size() != 6)
        return QString("not calibrated");
    return QString("reaches left %1, right %2, up %3, down %4 (of 1800)")
        .arg(v[1].toInt() - v[0].toInt()).arg(v[2].toInt() - v[1].toInt())
        .arg(v[4].toInt() - v[3].toInt()).arg(v[5].toInt() - v[4].toInt());
}

void TmSettingsDialog::showCalib()
{
    page = Calib;
    title->setText("Calibrate stick");
    tree->hide();
    songs->hide();
    info->hide();
    stickView->show();
    calStage = CalIntro;
    updatePreview();
    setFocus();
    int x, y;
    if (!readStick(&x, &y))
    {
        stickView->hide();
        body->setText("Can't read the stick here (no gamepad found).");
        keys->setText("B: back");
        return;
    }
    calShow();
    calTimer->start();
}

void TmSettingsDialog::calStart()
{
    calStage = CalCentre;
    calTicks = 0;
    sumX = sumY = 0;
    nSamples = 0;
    stillMinX = stillMinY = 1 << 30;
    stillMaxX = stillMaxY = -(1 << 30);
    calShow();
}

void TmSettingsDialog::calTick()
{
    int x, y;
    if (!readStick(&x, &y))
        return;
    calTicks++;
    if (calStage == CalCentre)
    {
        sumX += x; sumY += y; nSamples++;
        stillMinX = qMin(stillMinX, x); stillMaxX = qMax(stillMaxX, x);
        stillMinY = qMin(stillMinY, y); stillMaxY = qMax(stillMaxY, y);
        if (stillMaxX - stillMinX > 250 || stillMaxY - stillMinY > 250)
        {
            calStart();                           // it moved: start the 2 s again
            body->setText("The stick moved. Let go of it completely...");
            return;
        }
        if (calTicks >= 80)                       // 2 s
        {
            cx = int(sumX / qMax(1, nSamples));
            cy = int(sumY / qMax(1, nSamples));
            minX = maxX = cx;
            minY = maxY = cy;
            calStage = CalCircles;
            calTicks = 0;
        }
    }
    else if (calStage == CalCircles)
    {
        minX = qMin(minX, x); maxX = qMax(maxX, x);
        minY = qMin(minY, y); maxY = qMax(maxY, y);
        if (calTicks >= 240)                      // 6 s
        {
            calStage = CalTry;
            calTicks = 0;
        }
    }
    // the dot: as gamepad_mouse will move (each side on its own), or the raw position before the end
    auto norm = [](int raw, int lo, int c, int hi) {
        if (raw >= c) return hi > c ? double(raw - c) / (hi - c) : 0.0;
        return c > lo ? -double(c - raw) / (c - lo) : 0.0;
    };
    if (calStage == CalTry)
    {
        stickView->x = qBound(-1.0, norm(x, minX, cx, maxX), 1.0);
        stickView->y = qBound(-1.0, norm(y, minY, cy, maxY), 1.0);
    }
    else
    {
        stickView->x = x / 1800.0;
        stickView->y = y / 1800.0;
    }
    stickView->box = calStage == CalCircles;     // the reach measured so far
    if (stickView->box)
    {
        stickView->bx0 = minX / 1800.0; stickView->bx1 = maxX / 1800.0;
        stickView->by0 = minY / 1800.0; stickView->by1 = maxY / 1800.0;
    }
    stickView->update();
    if (calTicks % 8 == 0 || calTicks <= 1)
        calShow();
}

void TmSettingsDialog::calShow()
{
    switch (calStage)
    {
    case CalIntro:
        body->setText("Measures how far this unit's left stick really reaches, so the pointer is equally fast "
                      "in every direction.\n1. Let go of the stick.  2. Turn it in full circles.  3. Try it.\n"
                      "Now: " + (stickCal.isEmpty() ? QString("not calibrated") : calText(stickCal)) + ".");
        keys->setText(stickCal.isEmpty() ? "Y: start    B: back"
                                         : "Y: start    Select: remove the calibration    B: back");
        break;
    case CalCentre:
        body->setText(QString("Let go of the stick...  %1").arg(qMax(1, 2 - calTicks / 40)));
        keys->setText("B: cancel");
        break;
    case CalCircles:
        body->setText(QString("Turn the stick in full circles, all the way out, slowly...  %1")
                      .arg(qMax(1, 6 - calTicks / 40)));
        keys->setText("B: cancel");
        break;
    case CalTry:
    {
        const QString cal = QString("%1,%2,%3,%4,%5,%6").arg(minX).arg(cx).arg(maxX).arg(minY).arg(cy).arg(maxY);
        const int sl = cx - minX, sr = maxX - cx, su = cy - minY, sd = maxY - cy;
        QString weak;
        if (sl < 600) weak += " left";
        if (sr < 600) weak += " right";
        if (su < 600) weak += " up";
        if (sd < 600) weak += " down";
        if (!weak.isEmpty())
        {
            body->setText("The stick didn't go far enough:" + weak + ". Turn it all the way out, in full circles.");
            keys->setText("Y: measure again    B: cancel");
        }
        else
        {
            body->setText("This stick " + calText(cal) + ".\nTry it: the dot reaches the circle in every direction.");
            keys->setText("Y: save    Select: measure again    B: cancel");
        }
        break;
    }
    }
}
