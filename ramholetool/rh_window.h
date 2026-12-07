// rh_window.h - RAM Hole Tool screens (640 x 480 on the R36S, a normal window on the PC)
#pragma once
#include "rh_core.h"
#include <QDialog>
#include <QWidget>

class QLabel;
class QListWidget;
class QPlainTextEdit;
class QProgressBar;
class QStackedWidget;
class QThread;
class RhEngine;

// Yes / no box for the gamepad: Y (Enter) = yes, B (Esc) = no
class RhAsk : public QDialog
{
public:
    RhAsk(QWidget *parent, const QString &title, const QString &text, const QString &yes = "Y (Enter) = yes",
          const QString &no = "B (Esc) = no");
    static bool ask(QWidget *parent, const QString &title, const QString &text,
                    const QString &yes = "Y (Enter) = yes", const QString &no = "B (Esc) = no");
protected:
    void keyPressEvent(QKeyEvent *e) override;
};

class RhWindow : public QWidget
{
    Q_OBJECT
public:
    RhWindow(const QString &filesDir, const QString &port, bool sim, bool r36s, const QString &transferScript = QString());
    ~RhWindow();
    bool busy() const { return running; }

protected:
    void keyPressEvent(QKeyEvent *e) override;

private:
    enum Page { Home, Setups, Step, Results, Transfer };
    enum Mode { Run, Read, Write };
    QString root;                 // <files>/ramtest
    QString portName;
    QString transferScript;       // fastecu-transfer.sh ("" = no USB transfer, e.g. the PC)
    QString transferOn;           // "" = off, "receive" / "send" = drive on screen now
    bool sim, r36s;
    RhSetup setup;
    bool haveSetup = false;
    RhEngine *engine = nullptr;
    QThread *thread = nullptr;
    bool running = false;

    QStackedWidget *stack;
    // home
    QLabel *homeInfo, *homeHint;
    QListWidget *homeList;
    // setups
    QListWidget *setupList;
    QLabel *setupInfo;
    QStringList setupPaths;       // per row: zip file or setup.json
    // step
    QLabel *stepHead, *stepPrompt, *stepPhase, *stepHint, *stepStatus;
    QProgressBar *stepBar;
    QPlainTextEdit *stepLog;
    Mode mode = Run;
    QList<int> modeSteps;
    int cur = -1;                 // plan index on screen
    enum StepState { Ready, Running, Done, Failed } sstate = Ready;
    QString phaseNext;
    // results
    QPlainTextEdit *resText;
    QLabel *resPath;
    // transfer
    QLabel *xferHead, *xferText, *xferHint;

    void buildHome();
    void buildSetups();
    void buildStep();
    void buildResults();
    void buildTransfer();
    bool runTransfer(const QStringList &args, QString *last);
    void transferStart(const QString &what);
    void transferStop();
    int collectIncoming();
    QString newestResult() const;
    void showPage(Page p);
    void refreshHome();
    void refreshSetups();
    void setupHighlighted(int row);
    bool importZip(const QString &zip, QString *err);
    bool useSetup(const QString &setupJson, QString *err);
    void startEngine();
    void stopEngine();
    QString runDir() const;
    QString carDir() const;       // active car's folder (Tune Manager), "" = None
    QString filesDir() const;
    QList<int> stepsFor(Mode m) const;
    int nextStep(const QList<int> &steps) const;
    QString stepTitle(const RhStep &s) const;
    void startMode(Mode m);
    void showStep(int planIndex);
    void stepKey(int key);
    void runCurrent();
    void afterStep(bool ok, const QString &summary);
    void finishMode();
    void showResults(const QString &zip, const QString &text);
    void logLine(const QString &l);
};
