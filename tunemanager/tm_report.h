// Tune Manager - ECU screens (black terminal view). Runs ecuReader (read only) and shows its steps
// as lines with a percentage, then its results as plain text.
//   Read ECU:           [Codes] [Learning] [Back]
//   Build Tune Report:  [Ready] [Skip] [Cancel] -> ECU read (ecuReader --report) -> [Zip] [Full] [Cancel]
//                       -> the zip (the car + tune_report/ + device report). Replaces Send zip.
// Keys: Left / Right choose, Y (Enter) or A (click, R36S only) accept, B (Esc) back. Up / Down scroll.
#pragma once

#include <QDialog>
#include <QStringList>
#include <functional>
#include "tm_core.h"

class QLabel;
class QPlainTextEdit;
class QProcess;

class TmReportDialog : public QDialog
{
    Q_OBJECT
public:
    enum Mode { ReadEcu, BuildReport };
    TmReportDialog(TmCore *core, const QString &car, bool r36s, QWidget *parent = nullptr, Mode mode = ReadEcu);
    ~TmReportDialog() override;

    // Build Tune Report, R36S: makes the device report folder ("" + *err = none) when the zip is built
    void setDeviceReport(std::function<QString(QString *err)> make) { deviceReport = make; }
    // After exec(): the zip made ("" = cancelled), the logs left out by [Zip], and a line about the
    // device report ("" = none was asked for)
    QString zipPath() const { return zip; }
    QStringList skippedLogs() const { return skipped; }
    QString deviceReportNote() const { return devNote; }
    bool hasTuneReport() const { return tuneReportOk; }

    // Where ecuReader is and how to start it: on the R36S through the bundled loader (Tune Manager runs
    // that way too), on the PC next to tunemanager or in ~/FastECU-pc/ecureader/build.
    // $TM_ECUREADER overrides. false + err if it is not found.
    static bool findEcuReader(QString *program, QStringList *preArgs, QString *err);

    static const qint64 ZIP_LIMIT = 15 * 1024 * 1024;   // [Zip]: safe for most email (Gmail 25 MB)

protected:
    void keyPressEvent(QKeyEvent *e) override;
    void mousePressEvent(QMouseEvent *e) override;
    void reject() override;
    bool eventFilter(QObject *obj, QEvent *ev) override;   // A (click) on the text = OK

private:
    TmCore *core;
    QString car;
    Mode mode;
    QLabel *title;
    QPlainTextEdit *screen;
    QLabel *choiceBar;
    QStringList choices;                // what the bar offers now
    int choice = 0;
    QStringList lines;                  // the screen's text
    int stepLine = -1;                  // line of the step being run (-1 = none)
    QString stepName;
    QProcess *proc = nullptr;
    QByteArray outBuf;
    QStringList lastArgs;               // --dtc / --learned / --report <dir> (for "Again" / "Try again")
    bool anyFail = false;
    bool atMenu = true;                 // Back: from a result to the menu, from the menu out
    bool onR36s = false;                // A (a click) = OK only on the R36S; on the PC clicks do nothing
    qint64 quietUntilMs = 0;            // Y / A ignored until then (key repeat)
    bool busyZip = false;               // the zip is being written
    bool hidPointer = false;            // R36S: the pointer is hidden while this screen is open
    // Build Tune Report
    std::function<QString(QString *)> deviceReport;
    QString zip, devNote;
    QStringList skipped;
    bool tuneReportOk = false;
    QString tuneReportDir() const;      // <car>/export/tune_report (export/ never goes in a zip)

    void showMenu();
    void showBuildStart();
    void askZipKind();
    void buildZip(bool full);
    void setChoices(const QStringList &c, int sel = 0);
    void drawChoices();
    void act(const QString &what);
    void runEcuReader(const QStringList &modeArgs);
    void onLine(const QString &line);
    void finished(int code);
    void redraw();
    bool busy() const;
    static QString stepText(const QString &name, int pct, const QString &tail = QString());
};
