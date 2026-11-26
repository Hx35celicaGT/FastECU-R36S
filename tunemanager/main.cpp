// Tune Manager for FastECU
//
//   tunemanager                         the window
//   tunemanager --files-dir             for the FastECU launchers: prints the folder to use as
//                                       FASTECU_FILES (active car, or FastECU-Files for None);
//                                       if the active car's folder is gone, switches back to None
//   tunemanager --use "<car>" | none    switch without the window
//   tunemanager --list                  list cars, active one marked
//   tunemanager --open <rom.bin>        start FastECU with that ROM open (FastECU must be closed)
//   tunemanager --active                print the active car ("" = None)
//   tunemanager --r36s [--open-file F] [--transfer-script S]
//                                       R36S: full screen, D-pad; Open in FastECU writes the ROM to F;
//                                       S = FastECU-R36S/fastecu-transfer.sh (Data Transfer button)
//   tunemanager --send-zip "<car>"      the car as one zip (in <car>/export/), prints its path
//   tunemanager --receive-zip <zip>     the car becomes the zip (old folder to the Recycle-Bin)
//   tunemanager --r36s --settings <r36s-settings.sh>
//                                       R36S: the Settings screen (Ports menu "Settings")
//   tunemanager --r36s --shutdown <answer file>
//                                       R36S: "Shut down the R36S?"; yes = writes "yes" to the file
//
// Options:  --files <FastECU-Files folder>   (default: $FASTECU_FILES_ROOT, else ~/FastECU-Files)
//           --cfg <fastecu.cfg>               (default: newest ~/.config/FastECU/<version>/config/fastecu.cfg)

#include <QApplication>
#include <QCoreApplication>
#include <QMessageBox>
#include <QDir>
#include <QScreen>
#include <cstdio>
#include <cstring>
#include "tm_core.h"
#include "tm_window.h"
#include "tm_settings.h"

int main(int argc, char *argv[])
{
    QString files, cfg, use, mode, openFile, transferScript, settingsScript, shutdownFile;
    bool r36s = false;
    for (int i = 1; i < argc; i++)
    {
        QString a = QString::fromLocal8Bit(argv[i]);
        if (a == "--files" && i + 1 < argc) files = QString::fromLocal8Bit(argv[++i]);
        else if (a == "--cfg" && i + 1 < argc) cfg = QString::fromLocal8Bit(argv[++i]);
        else if (a == "--use" && i + 1 < argc) { mode = "use"; use = QString::fromLocal8Bit(argv[++i]); }
        else if (a == "--files-dir") mode = "files-dir";
        else if (a == "--list") mode = "list";
        else if (a == "--active") mode = "active";
        else if (a == "--r36s") r36s = true;
        else if (a == "--open-file" && i + 1 < argc) openFile = QString::fromLocal8Bit(argv[++i]);
        else if (a == "--transfer-script" && i + 1 < argc) transferScript = QString::fromLocal8Bit(argv[++i]);
        else if (a == "--settings" && i + 1 < argc) settingsScript = QString::fromLocal8Bit(argv[++i]);
        else if (a == "--shutdown" && i + 1 < argc) shutdownFile = QString::fromLocal8Bit(argv[++i]);
        else if (a == "--send-zip" && i + 1 < argc) { mode = "send-zip"; use = QString::fromLocal8Bit(argv[++i]); }
        else if (a == "--receive-zip" && i + 1 < argc) { mode = "receive-zip"; use = QString::fromLocal8Bit(argv[++i]); }
        else if (a == "--open" && i + 1 < argc) { mode = "open"; use = QString::fromLocal8Bit(argv[++i]); }
    }
    if (files.isEmpty())
        files = qEnvironmentVariableIsSet("FASTECU_FILES_ROOT") ? qEnvironmentVariable("FASTECU_FILES_ROOT")
                                                                : QDir::homePath() + "/FastECU-Files";

    if (!mode.isEmpty())
    {
        QCoreApplication app(argc, argv);
        TmCore core;
        QString err;
        if (!core.init(files, cfg, &err))
        {
            fprintf(stderr, "tunemanager: %s\n", qPrintable(err));
            if (mode == "files-dir")
                printf("%s\n", qPrintable(QDir(files).absolutePath()));   // launcher still gets FastECU-Files
            return 1;
        }
        if (mode == "files-dir")
        {
            QString note;
            QString dir = core.filesDirForLaunch(&note);
            if (!note.isEmpty())
                fprintf(stderr, "%s\n", qPrintable(note));
            printf("%s\n", qPrintable(dir));
            return 0;
        }
        if (mode == "list")
        {
            const QString active = core.activeCar();
            printf("%s None (FastECU-Files)\n", active.isEmpty() ? "*" : " ");
            for (const QString &c : core.cars())
                printf("%s %s\n", c == active ? "*" : " ", qPrintable(c));
            return 0;
        }
        if (mode == "active")
        {
            printf("%s\n", qPrintable(core.activeCar()));
            return 0;
        }
        if (mode == "open")
        {
            QString how;
            if (!core.startFastEcu(use, &how, &err))
            {
                fprintf(stderr, "tunemanager: %s\n", qPrintable(err));
                return 1;
            }
            printf("FastECU started (%s)\n", qPrintable(how));
            return 0;
        }
        if (mode == "send-zip")
        {
            QString zip;
            if (!core.sendZip(use, &zip, &err))
            {
                fprintf(stderr, "tunemanager: %s\n", qPrintable(err));
                return 1;
            }
            printf("%s\n", qPrintable(zip));
            return 0;
        }
        if (mode == "receive-zip")
        {
            QString car;
            QStringList notes;
            if (!core.receiveZip(use, &car, &notes, &err))
            {
                fprintf(stderr, "tunemanager: %s\n", qPrintable(err));
                return 1;
            }
            printf("%s loaded from the zip\n", qPrintable(car));
            for (const QString &n : notes)
                printf("  %s\n", qPrintable(n));
            return 0;
        }
        if (mode == "use")
        {
            QString car = (use.compare("none", Qt::CaseInsensitive) == 0) ? QString() : use;
            if (!core.use(car, &err))
            {
                fprintf(stderr, "tunemanager: %s\n", qPrintable(err));
                return 1;
            }
            printf("FastECU set to %s\n", car.isEmpty() ? "None (FastECU-Files)" : qPrintable(car));
            return 0;
        }
    }

    QApplication app(argc, argv);
    app.setApplicationName("Tune Manager");
    if (!shutdownFile.isEmpty())                  // R36S: Ports menu "Shut Down"
    {
        TmShutdownScreen s(shutdownFile);
        if (r36s)
        {
            if (QScreen *sc = QGuiApplication::primaryScreen())
                s.setGeometry(sc->geometry());    // the whole 640x480 screen
            s.showFullScreen();
        }
        else
        {
            s.resize(640, 480);
            s.show();
        }
        s.setFocus();
        return app.exec();
    }
    TmCore core;
    QString err;
    const bool coreOk = core.init(files, cfg, &err);
    if (!settingsScript.isEmpty())                // R36S: Ports menu "Settings" (works without a car setup too)
    {
        TmSettingsDialog s(settingsScript, coreOk ? &core : nullptr);
        if (r36s)
        {
            if (QScreen *sc = QGuiApplication::primaryScreen())
                s.setGeometry(sc->geometry());    // the whole 640x480 screen
            s.showFullScreen();
        }
        else
            s.resize(640, 480);
        s.exec();
        return 0;
    }
    if (!coreOk)
    {
        QMessageBox::critical(nullptr, "Tune Manager", err);
        return 1;
    }
    TmWindow w(&core);
    if (r36s)
    {
        w.setR36s(openFile);
        if (!transferScript.isEmpty())
            w.setTransferScript(transferScript);
        w.showFullScreen();
    }
    else
        w.show();
    return app.exec();
}
