// Tune Manager - R36S Settings screen (Ports menu "Settings") and the Shut Down confirm screen
// (Ports menu "Shut Down"). Both are started by TuneManager.sh with the menu stopped.
//
//   Settings: system volume (+ test sound), screen brightness, menu music on/off, volume and
//   songs (a song plays while you adjust them), pointer speed + stick calibration (gamepad_mouse
//   reads them again within half a second: live), time zone, CPU limit, device info. Volume,
//   brightness, pointer, stick, time zone and CPU change right away; menu music is used the next
//   time the menu starts (when Settings closes).
//   CPU limit + pointer speed go through FastECU-R36S/r36s-settings.sh (same file the launchers
//   and the boot service read).
//
// Test hooks (environment): R36S_SYS (default /sys), R36S_ES_SETTINGS (EmulationStation's
// es_settings.cfg), R36S_MUSIC (/storage/roms/music), R36S_OS_RELEASE (/etc/os-release),
// R36S_SYSTEM_CFG (Arch R's system.cfg: audio.volume / display.brightness kept for power-on),
// R36S_GAMEPAD (the stick's event device; default: the joystick in /proc/bus/input/devices),
// R36S_FAKE_STICK (a text file "x y" read instead of the stick); amixer / aplay / mpv /
// timedatectl / ip are found on PATH.
#pragma once

#include <QDialog>
#include <QWidget>
#include <QStringList>
#include <functional>

class QLabel;
class QTreeWidget;
class QTreeWidgetItem;
class QListWidget;
class QPushButton;
class QTimer;
class QProcess;
class TmStickView;
class TmCore;

class TmSettingsDialog : public QDialog
{
    Q_OBJECT
public:
    // script = FastECU-R36S/r36s-settings.sh (its folder = FastECU-R36S); core may be null
    TmSettingsDialog(const QString &script, TmCore *core, QWidget *parent = nullptr);

protected:
    bool eventFilter(QObject *obj, QEvent *ev) override;
    void keyPressEvent(QKeyEvent *e) override;
    void reject() override;
    void done(int r) override;

private:
    struct Row {
        QString name;
        std::function<QString()> value;          // shown on the right ("" = an action row)
        std::function<void(int)> step;           // Left (-1) / Right (+1); null = none
        std::function<void()> enter;             // Y; null = none
        std::function<QString()> about;          // text under the list
        QTreeWidgetItem *item = nullptr;
    };
    enum Page { Main, Songs, Info, Calib };
    Page page = Main;

    QString script, pkg;
    TmCore *core;
    QLabel *title, *body, *keys;
    QTreeWidget *tree;
    QListWidget *songs;
    QLabel *info;
    QPushButton *backBtn;
    QTimer *clock;
    TmStickView *stickView;
    QList<Row> rows;
    QString message;                             // last result / error, shown under the about text

    // system volume (amixer Master)
    int volume = -1;
    // screen brightness (/sys/class/backlight/*)
    QString blDir;
    int blMax = 0, blNow = 0;
    // menu music (EmulationStation MusicVolume + the music folder)
    QString esFile, musicDir, musicOffDir;
    bool musicOn = true;
    int musicVolume = 55;
    // pointer, time zone, CPU
    int pointer = 550;
    QStringList zones;
    QString zone;
    QString cpu;
    QString theme;                  // R36S: "light" / "dark" (r36s-settings.sh theme)

    void addRow(const QString &name, std::function<QString()> value, std::function<void(int)> step,
                std::function<void()> enter, std::function<QString()> about);
    void build();
    void refreshRows();
    void showAbout();
    void showMain();
    void showSongs();
    void showInfo();
    void showCalib();
    void toggleSong();

    QString settingGet(const QString &name);
    bool settingSet(const QString &name, const QString &value, QString *err);

    void readVolume();
    void setVolume(int pct);
    void testSound();
    void readBrightness();
    void setBrightness(int pct);
    void readMusic();
    bool writeEsMusicVolume(int v, QString *err);
    void setMusic(bool on, int vol);
    QStringList songFiles(const QString &dir) const;
    void readZone();
    void setZone(const QString &z);
    void setCpu(const QString &v);
    QString infoText();

    // menu music preview (mpv; volume changed live through its IPC socket)
    QProcess *player = nullptr;
    QString playing;
    void updatePreview();
    void playPreview(const QString &file);
    void setPreviewVolume();
    void stopPreview();

    // stick calibration (left stick, raw values; saved as stick_cal for gamepad_mouse)
    enum CalStage { CalIntro, CalCentre, CalCircles, CalTry };
    CalStage calStage = CalIntro;
    QTimer *calTimer;
    int calTicks = 0;
    int gpFd = -1;
    QString stickCal;                            // "xmin,xc,xmax,ymin,yc,ymax" or ""
    long long sumX = 0, sumY = 0;
    int nSamples = 0, cx = 0, cy = 0, minX = 0, maxX = 0, minY = 0, maxY = 0;
    int stillMinX = 0, stillMaxX = 0, stillMinY = 0, stillMaxY = 0;
    bool readStick(int *x, int *y);
    void calTick();
    void calShow();
    void calStart();
    QString calText(const QString &cal) const;};

// Shut Down: "Shut down the R36S?"  A or Y = shut down, B = cancel. On yes it writes "yes" to
// the file TuneManager.sh gave it, shows "Shutting down..." and quits; the script powers off.
class TmShutdownScreen : public QWidget
{
    Q_OBJECT
public:
    explicit TmShutdownScreen(const QString &answerFile, QWidget *parent = nullptr);
protected:
    void paintEvent(QPaintEvent *) override;
    void keyPressEvent(QKeyEvent *e) override;
    void mousePressEvent(QMouseEvent *e) override;
private:
    QString answerFile;
    bool going = false;
    QRect cancelRect;
    void yes();
};
