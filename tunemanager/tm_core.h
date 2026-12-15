// Tune Manager - the part with no windows: car folders, car.ini, tunemanager.ini,
// and switching FastECU's settings (fastecu.cfg) between cars and "None".
// FastECU never depends on this: it only rewrites settings FastECU already has.
#pragma once

#include <QString>
#include <QStringList>
#include <QList>
#include <QMap>
#include <QDateTime>
#include <functional>

// One flash method from protocols.cfg, as in FastECU's "Select protocol" window
struct TmProtocol
{
    QString name;                // e.g. sub_ecu_denso_sh7058_can
    QString description;         // e.g. Subaru ... 2007+ CAN (SH7058S/1MB)
    int id = -1;                 // FastECU protocol_id for it (-1 = no vehicle uses it, can't be picked)
    QStringList flashTransports; // e.g. K-Line, CAN
    QStringList logTransports;
    QString logProtocol;         // e.g. SSM
};

struct TmCar
{
    QString name;                // = folder name under TuneManager/
    QString protocol;            // flash method name (FastECU's Select protocol list)
    int vehicleId = -1;          // older car.ini: protocol_id when saved
    QString vehicleText;         // older car.ini: vehicle text
    QString flashTransport;
    QString logTransport;
    QString logProtocol;
    QString defFormat = "ecuflash";  // ecuflash | romraider
    QString defSource = "shared";    // shared = FastECU-Files/definitions | own = the car's definitions/
    QStringList romraiderFiles;      // RomRaider: file names picked (in the shared or own Romraider folder)
    QString ecuflashFolder;          // own EcuFlash: the folder FastECU uses, inside the car's
                                     // definitions/ECUFlash (e.g. "rommetadata"; "" = ECUFlash itself)
    QString loggerSource = "default"; // default (None's logger) | shared | own | file (older car.ini: loggerFile)
    QString loggerName;          // shared/own: file name inside the Logger folder (may include a subfolder)
    QString loggerFile;          // older car.ini only: full path or @FILES/...
};

class TmCore
{
public:
    // filesRoot = FastECU-Files folder; cfgFile = FastECU's fastecu.cfg ("" = find it)
    bool init(const QString &filesRoot, const QString &cfgFile, QString *err);

    QString filesRoot() const { return m_root; }
    QString tmDir() const { return m_root + "/TuneManager"; }
    QString carDir(const QString &car) const { return tmDir() + "/" + car; }
    QString cfgFile() const { return m_cfg; }

    // A car is a folder with a car.ini: TuneManager/<car>/ or, one more layer, an owner's car
    // TuneManager/<owner>/<car>/ (the owner folder has no car.ini). Its name is the path
    // under TuneManager/: "WRX" or "Victor/WRX".
    QStringList cars() const;                  // folders with a car.ini (also one layer down), sorted
    QStringList owners() const;                // folders under TuneManager/ without a car.ini, sorted
    static QString ownerOf(const QString &car);    // "Victor/WRX" -> "Victor", "WRX" -> ""
    static QString shortName(const QString &car);   // "Victor/WRX" -> "WRX"
    static QString shownName(const QString &car);   // "Victor/WRX" -> "Victor / WRX" (screens)
    static QString safeCarName(const QString &name); // safeName for each part, at most owner/car
    QString activeCar() const;                 // "" = None
    bool loadCar(const QString &name, TmCar &c) const;
    bool saveCar(const TmCar &c, QString *err) const;
    bool createCar(const TmCar &c, QString *err) const;   // folders + about.txt + car.ini
    // Move a car to another owner ("" = no owner, top of TuneManager/). The active car stays
    // active (FastECU's folders follow it). *newName = its name after the move.
    // *warning = moved, but something after it didn't work.
    bool moveCar(const QString &car, const QString &owner, QString *newName, QString *err, QString *warning);

    QList<TmProtocol> protocols() const;       // from protocols.cfg next to fastecu.cfg, sorted by name
    int protocolId(const TmCar &c) const;      // protocol_id to write (-1 = leave FastECU's)
    QString protocolOfId(int id) const;        // protocol name for a protocol_id

    // Definition folders (shared or the car's own). Shared EcuFlash = the folder None uses.
    QString sharedEcuflashDir() const;
    QString ecuflashDir(const TmCar &c) const;
    // Custom EcuFlash, picked automatically like Internal: the same place inside the car's
    // definitions/ as Internal has inside FastECU-Files/definitions (e.g. ECUFlash/rommetadata),
    // when the car has that folder; otherwise the car's definitions/ECUFlash
    QString customEcuflashDir(const QString &car) const;
    QString romraiderDir(const TmCar &c) const;
    QStringList romraiderPaths(const TmCar &c) const;   // full paths of the picked files that exist

    bool fastEcuRunning() const;
    // Start FastECU, optionally with a ROM to open. How: tunemanager.ini [General] fastecu_start
    // (a script or program), else ~/run-fastecu-native.sh, else the FastECU in a build folder next to
    // Tune Manager (started in its folder, FASTECU_FILES set). *how = what was used.
    bool startFastEcu(const QString &rom, QString *how, QString *err);
    QString fastEcuStartDescription() const;
    bool use(const QString &car, QString *err);    // switch FastECU to a car ("" = None)

    // For the FastECU launchers: checks the active car still exists (else switches back to
    // None and sets *note), returns the folder to use as FASTECU_FILES.
    QString filesDirForLaunch(QString *note);

    // Current FastECU values (same keys as switchKeys()), for showing / pre-filling
    bool readCfg(QMap<QString, QStringList> &out, QString *err) const;
    static QStringList switchKeys();

    QString sharedLoggerDir() const { return m_root + "/definitions/Romraider/Logger"; }
    QString ownLoggerDir(const QString &car) const { return carDir(car) + "/definitions/Romraider/Logger"; }
       // EcuFlash XMLs in dir (and below) that share a ROM ID (<xmlid>): "E2VL001B: a.xml, b/c.xml"
    QStringList duplicateDefinitions(const QString &dir) const;
    QString loggerPath(const TmCar &c) const;          // full path of the car's logger ("" = Default)
    QString loggerAbs(const QString &stored) const;   // car.ini value -> full path ("" stays "")
    QString loggerStored(const QString &abs) const;   // full path -> car.ini value (relative if inside FastECU-Files)
    static QString safeName(const QString &name);

    // ---- Send zip / Receive zip (the whole car folder, one file to email) ----
    // In the zip: everything in the car's folder under "<car>/", except definitions/ (Definitions
    // transfer), export/ + import/ (the zips themselves) and PC-only files (pc_windows.txt).
    QStringList zipFilesOf(const QString &car) const;           // relative paths that go in
    bool sendZip(const QString &car, QString *zipPath, QString *err) const;   // -> <car>/export/<car>_<date>.zip
    // R36S: same, with a device report folder added as R36S-report/ (next to <car>/, never in the car)
    bool sendZip(const QString &car, QString *zipPath, QString *err, const QString &reportDir) const;
    // R36S: Build Tune Report. tuneReportDir (ecuReader --report) goes in as <car>/tune_report/;
    // maxBytes > 0 = [Zip]: datalogs/ newest first only while the zip stays under it, the ones left out in
    // *skipped and in <car>/tune_report/not_in_this_zip.txt. Name: <car>_<date>[_TuneReport].zip
    struct SendOptions
    {
        QString reportDir;               // device report (R36S), "" = none
        QString tuneReportDir;           // ecuReader files, "" = none (Skip)
        qint64 maxBytes = 0;             // 0 = [Full]
        std::function<void(qint64 done, qint64 total)> progress;
    };
    bool sendZip(const QString &car, QString *zipPath, QString *err, const SendOptions &opt, QStringList *skipped) const;
    // What a zip holds: the car it is ("" + *err = not a car zip), files, newest file date
    bool peekZip(const QString &zip, QString *car, int *files, QDateTime *newest, QString *err) const;
    // Receive: the car's folder becomes exactly the zip (definitions/, export/, import/ kept).
    // The old folder goes to the Recycle-Bin in one piece; the zip is kept in the car's import/.
    // If it is the active car, its FastECU settings are applied again. *notes = warnings to show.
    bool receiveZip(const QString &zip, QString *car, QStringList *notes, QString *err);
    QString incomingDir() const { return tmDir() + "/.incoming"; }   // zips from the R36S drive
    QStringList incomingZips() const;
    QString recycle(const QString &path) const;    // -> Recycle-Bin/<date>/<same path>; "" = failed
    // ---- Definitions zip (R36S, USB stick): the common definitions, full replace ----
    // A definitions zip has definitions/ at the top with .xml files in it, and no car.ini.
    // *xml = how many .xml files; false + *err = not a definitions zip
    bool isDefinitionsZip(const QString &zip, int *xml, QString *err) const;
    // FastECU-Files/definitions becomes exactly the zip's definitions/; the old folder goes to the
    // Recycle-Bin in one piece. Cars' own (Custom) definitions are not touched. *files = files put in
    bool receiveDefinitions(const QString &zip, int *files, QString *err);

private:
    QString m_root;
    QString m_cfg;
    QString iniFile() const { return tmDir() + "/tunemanager.ini"; }
    bool writeCfg(const QMap<QString, QStringList> &values, QString *err) const;
    QMap<QString, QStringList> carValues(const TmCar &c) const;
    struct CarModel { int id; QString text; QString protocol; };
    QList<CarModel> carModels(QMap<QString, TmProtocol> *protos) const;
};
