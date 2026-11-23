#include "tm_core.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>
#include <QSettings>
#include <QDateTime>
#include <QDomDocument>
#include <QRegularExpression>
#include <QTextStream>
#include <QCoreApplication>
#include <QProcess>
#include <QProcessEnvironment>

// QDomDocument::setContent(dev, &msg) is deprecated from Qt 6.5 (ParseResult instead)
static bool tmParse(QDomDocument &doc, QIODevice *dev, QString *msg)
{
#if QT_VERSION >= QT_VERSION_CHECK(6, 5, 0)
    QDomDocument::ParseResult r = doc.setContent(dev);
    if (!r && msg)
        *msg = r.errorMessage;
    return bool(r);
#else
    return doc.setContent(dev, msg);
#endif
}

// ---------------------------------------------------------------- setup

bool TmCore::init(const QString &filesRoot, const QString &cfgFile, QString *err)
{
    m_root = QDir(filesRoot).absolutePath();
    if (!QDir(m_root).exists())
    {
        if (err) *err = "FastECU-Files folder not found:\n" + m_root;
        return false;
    }
    QDir().mkpath(tmDir());

    m_cfg = cfgFile;
    if (m_cfg.isEmpty() && qEnvironmentVariableIsSet("FASTECU_CFG"))
        m_cfg = qEnvironmentVariable("FASTECU_CFG");
    if (m_cfg.isEmpty())
    {
        // 1) A FastECU build next to Tune Manager (PC: ~/FastECU-pc/build-pc). FastECU started from
        //    a folder with "build" in its path keeps its settings there: <build>/config/fastecu.cfg
        //    (file_actions.cpp set_base_dirs, "dev path").
        // 2) Otherwise FastECU's normal place: ~/.config/FastECU/<version>/config/fastecu.cfg
        //    (on the R36S HOME is the port's userdata folder).
        // Newest one wins within each group.
        auto newest = [](const QStringList &files) {
            QString best;
            QDateTime t;
            for (const QString &f : files)
            {
                QFileInfo fi(f);
                if (fi.exists() && (!t.isValid() || fi.lastModified() > t))
                {
                    t = fi.lastModified();
                    best = fi.absoluteFilePath();
                }
            }
            return best;
        };
        QStringList dev;
        QDir repo(QCoreApplication::applicationDirPath() + "/../..");   // tunemanager/build/ -> repo
        for (const QString &d : repo.entryList(QStringList() << "build*", QDir::Dirs | QDir::NoDotAndDotDot))
            dev << repo.absoluteFilePath(d + "/config/fastecu.cfg");
        m_cfg = newest(dev);
        if (m_cfg.isEmpty())
        {
            QStringList normal;
            QDir base(QDir::homePath() + "/.config/FastECU");
            for (const QString &v : base.entryList(QDir::Dirs | QDir::NoDotAndDotDot))
                normal << base.filePath(v + "/config/fastecu.cfg");
            m_cfg = newest(normal);
        }
    }
    if (m_cfg.isEmpty() || !QFileInfo::exists(m_cfg))
    {
        if (err) *err = "FastECU settings (fastecu.cfg) not found.\nStart FastECU once first, or pass --cfg <file>.";
        return false;
    }
    return true;
}

QString TmCore::safeName(const QString &name)
{
    QString s = name.trimmed();
    s.replace(QRegularExpression("[^A-Za-z0-9 _.\\-]"), "_");
    while (s.startsWith('.')) s.remove(0, 1);
    return s.trimmed();
}

// ---------------------------------------------------------------- cars

QStringList TmCore::cars() const
{
    QStringList out;
    QDir d(tmDir());
    for (const QString &n : d.entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name | QDir::IgnoreCase))
        if (QFileInfo::exists(d.filePath(n + "/car.ini")))
            out << n;
    return out;
}

QString TmCore::activeCar() const
{
    QSettings s(iniFile(), QSettings::IniFormat);
    return s.value("General/active").toString();
}

bool TmCore::loadCar(const QString &name, TmCar &c) const
{
    QString f = carDir(name) + "/car.ini";
    if (name.isEmpty() || !QFileInfo::exists(f))
        return false;
    QSettings s(f, QSettings::IniFormat);
    c = TmCar();
    c.name = name;
    c.protocol = s.value("Car/protocol").toString();
    c.vehicleId = s.value("Car/vehicle_id", -1).toInt();
    c.vehicleText = s.value("Car/vehicle").toString();
    c.flashTransport = s.value("Car/flash_transport").toString();
    c.logTransport = s.value("Car/log_transport").toString();
    c.logProtocol = s.value("Car/log_protocol").toString();
    c.defFormat = s.value("Definitions/format", "ecuflash").toString();
    c.defSource = s.value("Definitions/source", "shared").toString();
    c.romraiderFiles = s.value("Definitions/romraider_files").toStringList();
    c.loggerFile = s.value("Logger/file").toString();
    c.loggerName = s.value("Logger/name").toString();
    c.loggerSource = s.value("Logger/source").toString();
    if (c.loggerSource.isEmpty())
        c.loggerSource = c.loggerFile.isEmpty() ? "default" : "file";   // older car.ini
    return true;
}

bool TmCore::saveCar(const TmCar &c, QString *err) const
{
    QSettings s(carDir(c.name) + "/car.ini", QSettings::IniFormat);
    s.setValue("Car/protocol", c.protocol);
    s.remove("Car/vehicle_id");
    s.remove("Car/vehicle");
    s.setValue("Car/flash_transport", c.flashTransport);
    s.setValue("Car/log_transport", c.logTransport);
    s.setValue("Car/log_protocol", c.logProtocol);
    s.setValue("Definitions/format", c.defFormat);
    s.setValue("Definitions/source", c.defSource);
    s.setValue("Definitions/romraider_files", c.romraiderFiles);
    s.setValue("Logger/source", c.loggerSource);
    s.setValue("Logger/name", c.loggerName);
    if (c.loggerSource == "file")
        s.setValue("Logger/file", c.loggerFile);
    else
        s.remove("Logger/file");
    s.sync();
    if (s.status() != QSettings::NoError)
    {
        if (err) *err = "Could not write " + s.fileName();
        return false;
    }
    return true;
}

bool TmCore::createCar(const TmCar &c, QString *err) const
{
    if (c.name.isEmpty() || c.name != safeName(c.name))
    {
        if (err) *err = "Car name can only use letters, numbers, space, - _ and .";
        return false;
    }
    QString dir = carDir(c.name);
    if (QFileInfo::exists(dir))
    {
        if (err) *err = "A car called \"" + c.name + "\" already exists.";
        return false;
    }
    for (const char *sub : { "roms", "datalogs", "log_setups", "import", "export" })
        if (!QDir().mkpath(dir + "/" + sub))
        {
            if (err) *err = "Could not create " + dir + "/" + sub;
            return false;
        }

    QFile about(dir + "/about.txt");
    if (about.open(QFile::WriteOnly | QFile::Text))
    {
        QTextStream t(&about);
        t << "== " << c.name << " ==\n"
          << "Created " << QDate::currentDate().toString("yyyy-MM-dd") << "\n\n"
          << "== BUILD ==\n"
          << "Turbo:\nInjectors:\nFuel:\nMAF:\nMods:\n\n"
          << "== CHANGE LOG ==\n";
    }
    return saveCar(c, err);
}

QString TmCore::sharedEcuflashDir() const
{
    // The EcuFlash folder "None" uses (e.g. FastECU-Files/definitions/ECUFlash/rommetadata):
    // the saved None settings while a car is active, otherwise FastECU's current setting.
    QString dir;
    QSettings s(iniFile(), QSettings::IniFormat);
    if (!s.value("General/active").toString().isEmpty() && s.contains("None/saved"))
        dir = s.value("None/ecuflash_definition_files_directory").toStringList().value(0);
    else
    {
        QMap<QString, QStringList> cfg;
        if (readCfg(cfg, nullptr))
            dir = cfg.value("ecuflash_definition_files_directory").value(0);
    }
    if (dir.trimmed().isEmpty())
        dir = m_root + "/definitions/ECUFlash";
    while (dir.length() > 1 && dir.endsWith('/'))
        dir.chop(1);
    return dir;
}

QString TmCore::ecuflashDir(const TmCar &c) const
{
    return c.defSource == "own" ? carDir(c.name) + "/definitions/ECUFlash" : sharedEcuflashDir();
}

QString TmCore::romraiderDir(const TmCar &c) const
{
    return (c.defSource == "own" ? carDir(c.name) : m_root) + "/definitions/Romraider";
}

QStringList TmCore::romraiderPaths(const TmCar &c) const
{
    QStringList out;
    QDir d(romraiderDir(c));
    for (const QString &f : c.romraiderFiles)
        if (QFileInfo::exists(d.filePath(f)))
            out << d.absoluteFilePath(f);
    return out;
}

QString TmCore::loggerPath(const TmCar &c) const
{
    if (c.loggerSource == "shared" && !c.loggerName.isEmpty())
        return sharedLoggerDir() + "/" + c.loggerName;
    if (c.loggerSource == "own" && !c.loggerName.isEmpty())
        return ownLoggerDir(c.name) + "/" + c.loggerName;
    if (c.loggerSource == "file")
        return loggerAbs(c.loggerFile);
    return QString();
}

QString TmCore::loggerAbs(const QString &stored) const
{
    if (stored.startsWith("@FILES/"))
        return m_root + stored.mid(6);
    return stored;
}

QString TmCore::loggerStored(const QString &abs) const
{
    QString a = QDir::cleanPath(abs);
    if (a.startsWith(m_root + "/"))
        return "@FILES" + a.mid(m_root.length());     // works on the PC and the card
    return a;
}

// ---------------------------------------------------------------- protocols (protocols.cfg)

// Same walk as FastECU's read_protocols_file(), so the numbering (protocol_id) matches.
QList<TmCore::CarModel> TmCore::carModels(QMap<QString, TmProtocol> *protos) const
{
    QList<CarModel> out;
    QFile f(QFileInfo(m_cfg).dir().filePath("protocols.cfg"));
    QDomDocument doc;
    if (!f.open(QFile::ReadOnly) || !doc.setContent(&f))
        return out;
    QDomElement root = doc.documentElement();
    for (QDomElement child = root.firstChild().toElement(); !child.isNull(); child = child.nextSibling().toElement())
    {
        if (child.tagName() == "protocols" && protos)
        {
            for (QDomElement p = child.firstChild().toElement(); !p.isNull(); p = p.nextSibling().toElement())
            {
                if (p.tagName() != "protocol")
                    continue;
                TmProtocol v;
                v.name = p.attribute("name");
                v.description = p.firstChildElement("description").text().simplified();
                for (QString t : p.firstChildElement("flash_transport").text().split(',', Qt::SkipEmptyParts))
                    v.flashTransports << t.trimmed();
                for (QString t : p.firstChildElement("log_transport").text().split(',', Qt::SkipEmptyParts))
                    v.logTransports << t.trimmed();
                v.logProtocol = p.firstChildElement("log_protocol").text().trimmed();
                protos->insert(v.name, v);
            }
        }
        if (child.tagName() == "car_models")
        {
            int id = 0;
            for (QDomElement m = child.firstChild().toElement(); !m.isNull(); m = m.nextSibling().toElement())
            {
                if (m.tagName() != "car_model")
                    continue;
                CarModel cm;
                cm.id = id++;
                cm.protocol = m.firstChildElement("protocol").text().trimmed();
                QString type = m.firstChildElement("type").text();
                cm.text = QString("%1 %2 %3 %4").arg(m.firstChildElement("make").text(),
                                                    m.firstChildElement("model").text(),
                                                    m.firstChildElement("version").text(),
                                                    m.firstChildElement("year").text()).simplified();
                if (!type.isEmpty())
                    cm.text += " (" + type + ")";
                out << cm;
            }
        }
    }
    return out;
}

QList<TmProtocol> TmCore::protocols() const
{
    QMap<QString, TmProtocol> protos;      // QMap = sorted by name, like FastECU's list
    const QList<CarModel> models = carModels(&protos);
    // FastECU's Select protocol saves the id of the LAST vehicle using that protocol
    for (const CarModel &m : models)
        if (protos.contains(m.protocol))
            protos[m.protocol].id = m.id;
    return protos.values();
}

int TmCore::protocolId(const TmCar &c) const
{
    if (!c.protocol.isEmpty())
    {
        for (const TmProtocol &p : protocols())
            if (p.name == c.protocol)
                return p.id;
        return -1;
    }
    // older car.ini (vehicle text / id)
    const QList<CarModel> models = carModels(nullptr);
    if (!c.vehicleText.isEmpty())
        for (const CarModel &m : models)
            if (m.text == c.vehicleText)
                return m.id;
    return c.vehicleId;
}

QString TmCore::protocolOfId(int id) const
{
    for (const CarModel &m : carModels(nullptr))
        if (m.id == id)
            return m.protocol;
    return QString();
}

// ---------------------------------------------------------------- fastecu.cfg

QStringList TmCore::switchKeys()
{
    // "datalog_dir" = FastECU's log folder, saved as logfiles_directory (FastECU's own save)
    // or datalog_files_directory (R36S first-start template). FastECU reads both.
    return { "calibration_files_directory", "datalog_dir", "primary_definition_base",
             "use_ecuflash_definitions", "use_romraider_definitions",
             "ecuflash_definition_files_directory", "romraider_definition_files",
             "logger_definition_file", "protocol_id", "flash_transport", "log_transport",
             "log_protocol" };
}

static QDomElement tmSettingsElement(QDomDocument &doc)
{
    QDomElement root = doc.documentElement();
    QDomElement ss = root.firstChildElement("software_settings");
    if (ss.isNull())
    {
        ss = doc.createElement("software_settings");
        root.appendChild(ss);
    }
    return ss;
}

static QDomElement tmFindSetting(const QDomElement &ss, const QString &name)
{
    for (QDomElement e = ss.firstChildElement("setting"); !e.isNull(); e = e.nextSiblingElement("setting"))
        if (e.attribute("name") == name)
            return e;
    return QDomElement();
}

static QStringList tmValues(const QDomElement &setting)
{
    QStringList out;
    for (QDomElement v = setting.firstChildElement("value"); !v.isNull(); v = v.nextSiblingElement("value"))
        out << v.attribute("data");
    return out;
}

bool TmCore::readCfg(QMap<QString, QStringList> &out, QString *err) const
{
    QFile f(m_cfg);
    QDomDocument doc;
    QString msg;
    if (!f.open(QFile::ReadOnly) || !tmParse(doc, &f, &msg))
    {
        if (err) *err = "Could not read " + m_cfg + (msg.isEmpty() ? QString() : "\n" + msg);
        return false;
    }
    QDomElement ss = tmSettingsElement(doc);
    out.clear();
    for (const QString &k : switchKeys())
    {
        if (k == "datalog_dir")
        {
            QDomElement e = tmFindSetting(ss, "logfiles_directory");
            if (e.isNull())
                e = tmFindSetting(ss, "datalog_files_directory");
            if (!e.isNull())
                out.insert(k, tmValues(e));
            continue;
        }
        QDomElement e = tmFindSetting(ss, k);
        if (!e.isNull())
            out.insert(k, tmValues(e));
    }
    return true;
}

bool TmCore::writeCfg(const QMap<QString, QStringList> &values, QString *err) const
{
    QFile f(m_cfg);
    QDomDocument doc;
    QString msg;
    if (!f.open(QFile::ReadOnly) || !tmParse(doc, &f, &msg))
    {
        if (err) *err = "Could not read " + m_cfg + (msg.isEmpty() ? QString() : "\n" + msg);
        return false;
    }
    f.close();
    QDomElement ss = tmSettingsElement(doc);

    for (auto it = values.constBegin(); it != values.constEnd(); ++it)
    {
        QStringList names;
        if (it.key() == "datalog_dir")
        {
            for (const char *n : { "datalog_files_directory", "logfiles_directory" })
                if (!tmFindSetting(ss, n).isNull())
                    names << n;
            if (names.isEmpty())
                names << "datalog_files_directory";
        }
        else
            names << it.key();

        for (const QString &n : names)
        {
            QDomElement e = tmFindSetting(ss, n);
            if (e.isNull())
            {
                e = doc.createElement("setting");
                e.setAttribute("name", n);
                ss.appendChild(e);
            }
            while (e.hasChildNodes())
                e.removeChild(e.firstChild());
            for (const QString &v : it.value())
            {
                QDomElement ve = doc.createElement("value");
                ve.setAttribute("data", v);
                e.appendChild(ve);
            }
        }
    }

    // One backup of the settings as they were before this switch
    QFile::remove(m_cfg + ".tunemanager.bak");
    QFile::copy(m_cfg, m_cfg + ".tunemanager.bak");

    QSaveFile out(m_cfg);
    if (!out.open(QFile::WriteOnly))
    {
        if (err) *err = "Could not write " + m_cfg;
        return false;
    }
    QByteArray xml = doc.toByteArray(4);
    xml.replace("<?xml version='1.0' encoding='UTF-8'?>", "<?xml version=\"1.0\" encoding=\"UTF-8\"?>");   // same header as FastECU writes
    out.write(xml);
    if (!out.commit())
    {
        if (err) *err = "Could not write " + m_cfg;
        return false;
    }
    return true;
}

QMap<QString, QStringList> TmCore::carValues(const TmCar &c) const
{
    const QString dir = carDir(c.name);
    const bool rr = (c.defFormat == "romraider");
    QMap<QString, QStringList> v;
    v["calibration_files_directory"] = QStringList(dir + "/roms/");
    v["datalog_dir"] = QStringList(dir + "/datalogs/");
    v["primary_definition_base"] = QStringList(rr ? "romraider" : "ecuflash");
    v["use_ecuflash_definitions"] = QStringList(rr ? "disabled" : "enabled");
    v["use_romraider_definitions"] = QStringList(rr ? "enabled" : "disabled");
    v["ecuflash_definition_files_directory"] = QStringList(ecuflashDir(c) + "/");
    v["romraider_definition_files"] = rr ? romraiderPaths(c) : QStringList();

    QString logger = loggerPath(c);
    if (logger.isEmpty())   // Default = the logger file "None" uses
    {
        QSettings s(iniFile(), QSettings::IniFormat);
        logger = s.value("None/logger_definition_file").toStringList().value(0);
    }
    v["logger_definition_file"] = QStringList(logger);

    int id = protocolId(c);
    if (id >= 0)
        v["protocol_id"] = QStringList(QString::number(id));
    if (!c.flashTransport.isEmpty()) v["flash_transport"] = QStringList(c.flashTransport);
    if (!c.logTransport.isEmpty())   v["log_transport"] = QStringList(c.logTransport);
    if (!c.logProtocol.isEmpty())    v["log_protocol"] = QStringList(c.logProtocol);
    return v;
}

// ---------------------------------------------------------------- switching

bool TmCore::fastEcuRunning() const
{
#ifdef Q_OS_LINUX
    QDir proc("/proc");
    for (const QString &pid : proc.entryList(QDir::Dirs | QDir::NoDotAndDotDot))
    {
        if (pid.isEmpty() || !pid.at(0).isDigit())
            continue;
        QFile comm("/proc/" + pid + "/comm");
        if (comm.open(QFile::ReadOnly))
        {
            QString name = QString::fromLocal8Bit(comm.readAll()).trimmed();
            if (name.compare("FastECU", Qt::CaseInsensitive) == 0)
                return true;
        }
    }
#endif
    return false;
}

// The FastECU program in a build folder next to Tune Manager (PC: ~/FastECU-pc/build-pc/FastECU)
static QString tmDevFastEcu()
{
    QDir repo(QCoreApplication::applicationDirPath() + "/../..");
    for (const QString &d : repo.entryList(QStringList() << "build*", QDir::Dirs | QDir::NoDotAndDotDot))
    {
        QFileInfo fi(repo.absoluteFilePath(d + "/FastECU"));
        if (fi.isExecutable())
            return fi.absoluteFilePath();
    }
    return QString();
}

QString TmCore::fastEcuStartDescription() const
{
    QSettings s(iniFile(), QSettings::IniFormat);
    QString custom = s.value("General/fastecu_start").toString();
    if (!custom.isEmpty())
        return custom;
    QString script = QDir::homePath() + "/run-fastecu-native.sh";
    if (QFileInfo::exists(script))
        return script;
    QString dev = tmDevFastEcu();
    return dev.isEmpty() ? QString() : dev;
}

bool TmCore::startFastEcu(const QString &rom, QString *how, QString *err)
{
    if (fastEcuRunning())
    {
        if (err) *err = "FastECU is already open.\nOpen the ROM there (File > Open), or close FastECU and try again.";
        return false;
    }
    QStringList args;
    if (!rom.isEmpty())
        args << QFileInfo(rom).absoluteFilePath();

    const QString start = fastEcuStartDescription();
    if (how) *how = start;
    if (start.isEmpty())
    {
        if (err) *err = "Don't know how to start FastECU here.\nSet it in " + iniFile() +
                        " under [General]:  fastecu_start=/path/to/your/start-script.sh";
        return false;
    }
    bool ok;
    if (start.endsWith(".sh"))
        ok = QProcess::startDetached("/bin/bash", QStringList() << start << args, QDir::homePath());
    else
    {
        // The program itself: start it in its own folder (FastECU's "dev path" settings) with
        // FASTECU_FILES for the active car, like the start script does
        QString note;
        QProcess p;
        p.setProgram(start);
        p.setArguments(args);
        p.setWorkingDirectory(QFileInfo(start).absolutePath());
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert("FASTECU_FILES", const_cast<TmCore *>(this)->filesDirForLaunch(&note));
        p.setProcessEnvironment(env);
        ok = p.startDetached();
    }
    if (!ok && err)
        *err = "Could not start FastECU (" + start + ").";
    return ok;
}

bool TmCore::use(const QString &car, QString *err)
{
    if (fastEcuRunning())
    {
        if (err) *err = "FastECU is running. Close FastECU first, then switch.";
        return false;
    }
    QMap<QString, QStringList> current;
    if (!readCfg(current, err))
        return false;

    QSettings s(iniFile(), QSettings::IniFormat);
    const QString active = s.value("General/active").toString();

    // Leaving "None": remember what FastECU is set to now, so None brings it back.
    if (active.isEmpty())
    {
        s.remove("None");
        for (auto it = current.constBegin(); it != current.constEnd(); ++it)
            s.setValue("None/" + it.key(), it.value());
        s.setValue("None/saved", QDateTime::currentDateTime().toString(Qt::ISODate));
        s.sync();
    }

    QMap<QString, QStringList> target;
    if (car.isEmpty())
    {
        if (active.isEmpty())
            return true;    // already None, nothing to change
        if (!s.contains("None/saved"))
        {
            if (err) *err = "No saved \"None\" settings found (tunemanager.ini).\nSet FastECU's folders by hand in Settings.";
            s.setValue("General/active", QString());
            return false;
        }
        for (const QString &k : switchKeys())
            if (s.contains("None/" + k))
                target.insert(k, s.value("None/" + k).toStringList());
    }
    else
    {
        TmCar c;
        if (!loadCar(car, c))
        {
            if (err) *err = "Car \"" + car + "\" not found.";
            return false;
        }
        for (const char *sub : { "roms", "datalogs", "log_setups" })
            QDir().mkpath(carDir(car) + "/" + sub);
        if (c.loggerSource == "own")
            QDir().mkpath(ownLoggerDir(car));
        if (c.defSource == "own")
        {
            QDir().mkpath(carDir(car) + "/definitions/ECUFlash");
            QDir().mkpath(carDir(car) + "/definitions/Romraider");
        }
        else    // shared: empty definitions folders only confuse (removed only if empty)
        {
            QDir().rmdir(carDir(car) + "/definitions/ECUFlash");
            QDir().rmdir(carDir(car) + "/definitions/Romraider");
            QDir().rmdir(carDir(car) + "/definitions");
        }
        target = carValues(c);
    }

    if (!writeCfg(target, err))
        return false;
    s.setValue("General/active", car);
    s.sync();
    return true;
}

QString TmCore::filesDirForLaunch(QString *note)
{
    const QString active = activeCar();
    if (active.isEmpty())
        return m_root;
    if (QFileInfo::exists(carDir(active) + "/car.ini"))
    {
        QDir().mkpath(carDir(active) + "/datalogs");
        QDir().mkpath(carDir(active) + "/log_setups");
        return carDir(active);
    }
    // The active car's folder is gone (deleted, renamed, other card): back to None
    QString err;
    if (use(QString(), &err))
    {
        if (note) *note = "Tune Manager: car \"" + active + "\" not found - FastECU set back to None (FastECU-Files).";
    }
    else
    {
        QSettings s(iniFile(), QSettings::IniFormat);
        s.setValue("General/active", QString());
        if (note) *note = "Tune Manager: car \"" + active + "\" not found. " + err;
    }
    return m_root;
}
