// rh_engine.h - RAM Hole Tool: the test steps (runs in its own thread so the screen stays alive).
// Same tests as ram_sniffer.py (sweep / fill / check) plus probe and clear check, driven by setup.json.
#pragma once
#include "rh_core.h"
#include "rh_link.h"
#include <QObject>
#include <atomic>

class RhEngine : public QObject
{
    Q_OBJECT
public:
    RhEngine(const RhSetup &setup, const QString &runDir, const QString &port, bool sim);

    std::atomic<bool> stopFlag{false};      // B: stop the step (finishes the pass and saves)
    std::atomic<int> marks{0};              // Y during fill_check: next phase

    // file names inside the run folder
    QString runDir;
    QString statePath() const { return runDir + "/state.json"; }

public slots:
    void runStep(int planIndex);            // check_ecu probe sweep fill_check clear_check
    void makeResults();                     // results.txt + RAMRESULT zip

signals:
    void log(const QString &line);
    void progress(int permille, const QString &text);
    void phase(const QString &name, const QString &next);
    void finished(bool ok, const QString &summary);
    void resultsMade(bool ok, const QString &zipPath, const QString &summary);

private:
    RhSetup setup;
    QString portName;
    bool sim;
    SsmPort *port = nullptr;
    QString ecu;

    bool openPort(QString *err);
    void closePort();
    QList<QPair<quint32, quint32> > readableRanges(RhState &st) const;
    bool hidden(RhState &st, quint32 s, quint32 e) const;
    bool doCheckEcu(QString *summary);
    bool doProbe(RhState &st, QString *summary);
    bool doSweep(RhState &st, const RhStep &s, QString *summary);
    bool doFillCheck(RhState &st, const RhStep &s, QString *summary);
    bool doClearCheck(RhState &st, QString *summary);
    void say(const QString &line);
    QString stamp() const;
};
