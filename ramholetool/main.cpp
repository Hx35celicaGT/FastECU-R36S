// RAM Hole Tool - free-RAM test for Subaru SH7058 ECUs, run on the R36S (or the PC) from a setup
// zip made by ramtest_pc.py. Design: ram-test-kit-design-2026-12-06.md.
//
//   ramholetool --files <FastECU-Files> [--r36s] [--port /dev/ttyACM0|auto] [--sim]
//     --files  folder holding ramtest/ (setups, runs, results)   default ~/FastECU-Files
//     --r36s   full screen 640x480 (the launcher passes it)
//     --port   Tactrix device, default auto (first /dev/ttyACM* that answers like a Tactrix)
//     --sim    simulated ECU: practice the whole test with no car (results say SIMULATED)
//     --transfer-script FILE   FastECU-R36S/fastecu-transfer.sh (Tune Manager's USB transfer):
//              turns on "Receive setup zip" and "Send results zip" (the launcher passes it)
//     --script FILE   test only: key presses / waits / screenshots, one per line
#include "rh_window.h"
#include <QApplication>
#include <QDir>
#include <QFile>
#include <QKeyEvent>
#include <QScreen>
#include <QTextStream>
#include <QTimer>

static void runScript(RhWindow *w, QStringList lines)
{
    while (!lines.isEmpty() && (lines.first().trimmed().isEmpty() || lines.first().startsWith('#')))
        lines.removeFirst();
    if (lines.isEmpty()) { QTimer::singleShot(200, qApp, &QApplication::quit); return; }
    const QString l = lines.takeFirst().trimmed();
    const QString cmd = l.section(' ', 0, 0), arg = l.section(' ', 1);
    int delay = 150;
    if (cmd == "wait") delay = arg.toInt();
    else if (cmd == "waitidle")
    {
        if (w->busy()) { lines.prepend(l); delay = 200; }
    }
    else if (cmd == "shot")
    {
        QWidget *t = QApplication::activeModalWidget() ? QApplication::activeModalWidget() : w;
        t->grab().save(arg);
    }
    else if (cmd == "quit") { qApp->quit(); return; }
    else
    {
        static const QMap<QString, int> keys = { {"enter", Qt::Key_Return}, {"esc", Qt::Key_Escape}, {"space", Qt::Key_Space},
                                                 {"up", Qt::Key_Up}, {"down", Qt::Key_Down}, {"left", Qt::Key_Left}, {"right", Qt::Key_Right} };
        if (keys.contains(cmd))
        {
            QWidget *t = QApplication::activeModalWidget() ? QApplication::activeModalWidget()
                                                           : (QApplication::focusWidget() ? QApplication::focusWidget() : w);
            QKeyEvent *p = new QKeyEvent(QEvent::KeyPress, keys.value(cmd), Qt::NoModifier);
            QCoreApplication::postEvent(t, p);
        }
    }
    QTimer::singleShot(delay, w, [w, lines]() { runScript(w, lines); });
}

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    QString files = QDir::homePath() + "/FastECU-Files", port = "auto", script, transfer;
    bool r36s = false, sim = false;
    const QStringList a = app.arguments();
    for (int i = 1; i < a.size(); i++)
    {
        if (a.at(i) == "--files" && i + 1 < a.size()) files = a.at(++i);
        else if (a.at(i) == "--port" && i + 1 < a.size()) port = a.at(++i);
        else if (a.at(i) == "--script" && i + 1 < a.size()) script = a.at(++i);
        else if (a.at(i) == "--transfer-script" && i + 1 < a.size()) transfer = a.at(++i);
        else if (a.at(i) == "--r36s") r36s = true;
        else if (a.at(i) == "--sim") sim = true;
    }
    RhWindow w(files, port, sim, r36s, transfer);
    if (r36s)
    {
        if (QScreen *sc = QGuiApplication::primaryScreen())
            w.setGeometry(sc->geometry());
        w.showFullScreen();
    }
    else
    {
        w.resize(640, 480);
        w.show();
    }
    if (!script.isEmpty())
    {
        QFile f(script);
        f.open(QIODevice::ReadOnly | QIODevice::Text);
        QStringList lines = QString::fromUtf8(f.readAll()).split('\n');
        QTimer::singleShot(500, &w, [&w, lines]() { runScript(&w, lines); });
    }
    return app.exec();
}
