#include "tm_core.h"
#include "tm_zip.h"

#include <QDir>
#include <algorithm>
#include <QDirIterator>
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
    {
        if (n.startsWith('.'))                              // .incoming, .receiving
            continue;
        if (QFileInfo::exists(d.filePath(n + "/car.ini")))
            out << n;
        else                                                // an owner: their cars one layer down
        {
            QDir p(d.filePath(n));
            for (const QString &c : p.entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name | QDir::IgnoreCase))
                if (!c.startsWith('.') && QFileInfo::exists(p.filePath(c + "/car.ini")))
                    out << n + "/" + c;
        }
    }
    return out;
}

QStringList TmCore::owners() const
{
    QStringList out;
    QDir d(tmDir());
    for (const QString &n : d.entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name | QDir::IgnoreCase))
        if (!n.startsWith('.') && !QFileInfo::exists(d.filePath(n + "/car.ini"))
            // R36S: a car's layout without a car.ini (e.g. ExampleProjectStructure, to copy from
            // by hand) is not an owner
            && !QFileInfo::exists(d.filePath(n + "/roms")) && !QFileInfo::exists(d.filePath(n + "/definitions")))
            out << n;
    return out;
}

QString TmCore::ownerOf(const QString &car)
{
    return car.contains('/') ? car.section('/', 0, 0) : QString();
}

QString TmCore::shortName(const QString &car)
{
    return car.section('/', -1);
}

QString TmCore::shownName(const QString &car)
{
    return QString(car).replace("/", " / ");
}

QString TmCore::safeCarName(const QString &name)
{
    QStringList parts;
    for (const QString &p : QString(name).replace('\\', '/').split('/'))
    {
        const QString s = safeName(p);
        if (!s.isEmpty())
            parts << s;
    }
    while (parts.size() > 2)
        parts.removeFirst();
    return parts.join('/');
}

bool TmCore::moveCar(const QString &car, const QString &owner, QString *newName, QString *err, QString *warning)
{
    if (newName) *newName = car;
    const QString p = owner.trimmed();
    if (p != safeName(p))
    {
        if (err) *err = "An owner name can only use letters, numbers, space, - _ and .";
        return false;
    }
    const QString to = p.isEmpty() ? shortName(car) : p + "/" + shortName(car);
    if (to == car)
        return true;
    if (!p.isEmpty() && QFileInfo::exists(carDir(p) + "/car.ini"))
    {
        if (err) *err = "\"" + p + "\" is a car, not an owner.";
        return false;
    }
    if (QFileInfo::exists(carDir(to)))
    {
        if (err) *err = "\"" + shownName(to) + "\" already exists.";
        return false;
    }
    const bool active = (car == activeCar());
    if (active && fastEcuRunning())
    {
        if (err) *err = "FastECU is running. Close FastECU first, then move the car.";
        return false;
    }
    QDir().mkpath(QFileInfo(carDir(to)).absolutePath());
    if (!QDir().rename(carDir(car), carDir(to)))
    {
        if (err) *err = "Could not move " + carDir(car) + " to " + carDir(to);
        return false;
    }
    if (!ownerOf(car).isEmpty())
        QDir().rmdir(carDir(ownerOf(car)));        // the old group's folder, only if it is empty now
    if (newName) *newName = to;
    if (active)
    {
        // Still the active car: FastECU's folders point to the new place
        {
            QSettings s(iniFile(), QSettings::IniFormat);
            s.setValue("General/active", to);
            s.sync();
        }
        QString e2;
        if (!use(to, &e2) && warning)
            *warning = "Moved, but FastECU's folders were not updated: " + e2;
    }
    return true;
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
    c.ecuflashFolder = s.value("Definitions/ecuflash_folder").toString();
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
    if (c.ecuflashFolder.isEmpty())
        s.remove("Definitions/ecuflash_folder");
    else
        s.setValue("Definitions/ecuflash_folder", c.ecuflashFolder);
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
    // "WRX" or "Victor/WRX": each part letters, numbers, space - _ .
    const QStringList parts = c.name.split('/');
    bool nameOk = !c.name.isEmpty() && parts.size() <= 2;
    for (const QString &p : parts)
        if (p.isEmpty() || p != safeName(p))
            nameOk = false;
    if (!nameOk)
    {
        if (err) *err = "Car and owner names can only use letters, numbers, space, - _ and .";
        return false;
    }
    if (parts.size() == 2 && QFileInfo::exists(carDir(parts.at(0)) + "/car.ini"))
    {
        if (err) *err = "\"" + parts.at(0) + "\" is a car, not an owner.";
        return false;
    }
    QString dir = carDir(c.name);
    if (QFileInfo::exists(dir))
    {
        if (err) *err = QString(parts.size() == 1 && !QFileInfo::exists(dir + "/car.ini") ? "An owner" : "A car")
                        + " called \"" + shownName(c.name) + "\" already exists.";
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
    return c.defSource == "own" ? customEcuflashDir(c.name) : sharedEcuflashDir();
}
 
QString TmCore::customEcuflashDir(const QString &car) const
{
    const QString base = carDir(car) + "/definitions";
    const QString lib = QDir::cleanPath(m_root + "/definitions");
    const QString shared = QDir::cleanPath(sharedEcuflashDir());
    if (shared.startsWith(lib + "/"))
    {
        const QString mirror = base + "/" + shared.mid(lib.length() + 1);    // e.g. .../ECUFlash/rommetadata
        if (QFileInfo(mirror).isDir())
            return mirror;
    }
    return base + "/ECUFlash";            // FastECU reads its subfolders too (rommetadata/...)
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

// ---------------------------------------------------------------- duplicate definitions
 
// EcuFlash XMLs in dir (and its subfolders) that share a ROM ID. FastECU takes the longest matching
// ID, so two files with the SAME ID leave it to the order the files are found on disk.
QStringList TmCore::duplicateDefinitions(const QString &dir) const
{
    QMap<QString, QStringList> byId;          // upper-case xmlid -> files (relative to dir)
    QMap<QString, QString> shown;             // upper-case xmlid -> the ID as written
    static const QRegularExpression rx("<xmlid>\\s*([^<\\s]+)\\s*</xmlid>", QRegularExpression::CaseInsensitiveOption);
    QDirIterator di(dir, QStringList() << "*.xml" << "*.XML", QDir::Files, QDirIterator::Subdirectories);
    while (di.hasNext())
    {
        const QString path = di.next();
        QFile f(path);
        if (!f.open(QIODevice::ReadOnly))
            continue;
        const QString head = QString::fromUtf8(f.read(16384));    // <romid> is near the top
        const QRegularExpressionMatch m = rx.match(head);
        if (!m.hasMatch())
            continue;
        const QString id = m.captured(1).toUpper();
        byId[id] << QDir(dir).relativeFilePath(path);
        shown.insert(id, m.captured(1));
    }
    QStringList out;
    for (auto it = byId.constBegin(); it != byId.constEnd(); ++it)
        if (it.value().size() > 1)
            out << shown.value(it.key()) + ": " + it.value().join(", ");
    return out;
}
// ---------------------------------------------------------------- Send zip / Receive zip

/// Top-level parts of a car folder that never go in the zip
// (History/ = the PC's archive of old ROMs and logs, kept on each side).
// The car's own (Custom) definitions/ DO go: Receive zip replaces them like everything else.
static bool tmZipSkipped(const QString &rel)
{
    const QString top = rel.section('/', 0, 0);
    return top == "export" || top == "import" || top == "pc_windows.txt"
        || top.compare("History", Qt::CaseInsensitive) == 0
        || top == "tune_report"          // R36S: a report that came back in a zip; a new one is made each time
        || top.startsWith(".");
}

QStringList TmCore::zipFilesOf(const QString &car) const
{
    QStringList out;
    const QDir base(carDir(car));
    QDirIterator it(base.absolutePath(), QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
    while (it.hasNext())
    {
        const QString rel = base.relativeFilePath(it.next());
        if (!tmZipSkipped(rel))
            out << rel;
    }
    out.sort(Qt::CaseInsensitive);
    return out;
}

bool TmCore::sendZip(const QString &car, QString *zipPath, QString *err) const
{
    return sendZip(car, zipPath, err, QString());
}

bool TmCore::sendZip(const QString &car, QString *zipPath, QString *err, const QString &reportDir) const
{
    SendOptions opt;
    opt.reportDir = reportDir;
    return sendZip(car, zipPath, err, opt, nullptr);
}

// R36S: Send zip with options (Build Tune Report)
bool TmCore::sendZip(const QString &car, QString *zipPath, QString *err, const SendOptions &opt,
                     QStringList *skipped) const
{
    if (car.isEmpty() || !QFileInfo::exists(carDir(car) + "/car.ini"))
    {
        if (err) *err = "Pick a car first (None has no zip).";
        return false;
    }
    const QString dir = carDir(car) + "/export";
    QDir().mkpath(dir);
    // "Victor/WRX" -> Victor_WRX_<date>.zip; inside, the files stay under Victor/WRX/
    const bool tuneReport = !opt.tuneReportDir.isEmpty() && QFileInfo(opt.tuneReportDir).isDir();
    const QString base = QString(car).replace('/', '_');
    const QString stamp = QDateTime::currentDateTime().toString("yyyy-MM-dd_HH'h'mm") + (tuneReport ? "_TuneReport" : "");
    QString path = dir + "/" + base + "_" + stamp + ".zip";
    for (int n = 2; QFileInfo::exists(path); n++)
        path = dir + "/" + base + "_" + stamp + "_" + QString::number(n) + ".zip";
    // Every file of the car; with a limit the CSV logs are kept apart and go last, newest first
    QList<TmZipSource> sources;
    TmZipSource carFiles, logs;
    carFiles.baseDir = logs.baseDir = carDir(car);
    carFiles.prefix = logs.prefix = car + "/";
    logs.optional = true;
    for (const QString &rel : zipFilesOf(car))
    {
        if (opt.maxBytes > 0 && rel.startsWith("datalogs/"))
            logs.relFiles << rel;
        else
            carFiles.relFiles << rel;
    }
    std::sort(logs.relFiles.begin(), logs.relFiles.end(), [&](const QString &x, const QString &y) {
        return QFileInfo(logs.baseDir + "/" + x).lastModified() > QFileInfo(logs.baseDir + "/" + y).lastModified();
    });
    sources << carFiles;
    if (tuneReport)
    {
        TmZipSource tr;
        tr.baseDir = opt.tuneReportDir;
        tr.prefix = car + "/tune_report/";
        QDirIterator it(opt.tuneReportDir, QDir::Files, QDirIterator::Subdirectories);
        while (it.hasNext())
            tr.relFiles << QDir(opt.tuneReportDir).relativeFilePath(it.next());
        tr.relFiles.sort();
        sources << tr;
    }
    if (!opt.reportDir.isEmpty() && QFileInfo(opt.reportDir).isDir())
    {
        // R36S: the device report, as R36S-report/ beside the car (Receive zip never puts it in a car)
        TmZipSource report;
        report.baseDir = opt.reportDir;
        report.prefix = "R36S-report/";
        QDirIterator it(opt.reportDir, QDir::Files, QDirIterator::Subdirectories);
        while (it.hasNext())
            report.relFiles << QDir(opt.reportDir).relativeFilePath(it.next());
        report.relFiles.sort();
        sources << report;
    }
    if (!logs.relFiles.isEmpty())
        sources << logs;
    TmZipOptions zo;
    zo.maxBytes = opt.maxBytes;
    zo.progress = opt.progress;
    zo.skipped = skipped;
    if (opt.maxBytes > 0)
    {
        zo.tailName = car + "/tune_report/not_in_this_zip.txt";
        zo.tailData = [&](const QStringList &left) {
            if (left.isEmpty())
                return QByteArray();
            QString t = QString("Not in this zip (it is kept under %1 MB for email): %2 older logs.\n"
                                "They are still on the device that made the zip. To get them: a [Full] zip, or "
                                "Tuning files / Whole card in R36S Data Transfer.\n"
                                "Receive zip of this zip makes the car exactly this zip: logs the other side has "
                                "that are not in it go to its Recycle-Bin.\n\n")
                            .arg(opt.maxBytes / 1048576).arg(left.size());
            for (const QString &n : left)
                t += n.mid(car.size() + 1) + "\n";
            return t.toUtf8();
        };
    }
    if (!TmZip::write(path, sources, zo, err))
        return false;
    if (zipPath) *zipPath = path;
    return true;
}

// The car a zip holds: "<car>/car.ini" or "<owner>/<car>/car.ini" inside (made by Send zip),
// or car.ini at the top (someone zipped the folder's contents): then the name comes from the
// zip's file name.
static QString tmZipCarPrefix(const QList<TmZipEntry> &entries, const QString &zip, QString *car)
{
    QString best;
    int bestDepth = 3;
    for (const TmZipEntry &e : entries)
    {
        const QString n = QString(e.name).replace('\\', '/');
        const int depth = n.count('/');
        if (depth >= 1 && depth < bestDepth && n.endsWith("/car.ini", Qt::CaseInsensitive))
        {
            best = n.left(n.length() - 8);            // without "/car.ini"
            bestDepth = depth;
        }
    }
    if (!best.isEmpty())
    {
        *car = best;
        return best + "/";
    }
    for (const TmZipEntry &e : entries)
        if (e.name.compare("car.ini", Qt::CaseInsensitive) == 0)
        {
            QString base = QFileInfo(zip).completeBaseName();
            base.remove(QRegularExpression("_\\d{4}-\\d\\d-\\d\\d_\\d\\dh\\d\\d(_\\d+)?$"));   // "<car>_<date>"
            *car = base;
            return QString();
        }
    car->clear();
    return QString();
}

bool TmCore::peekZip(const QString &zip, QString *car, int *files, QDateTime *newest, QString *err) const
{
    QList<TmZipEntry> entries;
    if (!TmZip::list(zip, entries, err))
        return false;
    QString name;
    const QString prefix = tmZipCarPrefix(entries, zip, &name);
    if (name.isEmpty())
    {
        if (err) *err = QFileInfo(zip).fileName() + " is not a car zip (no car.ini in it). Make it with Send zip.";
        return false;
    }
    int n = 0;
    QDateTime last;
    for (const TmZipEntry &e : entries)
        if (!e.isDir() && e.name.startsWith(prefix))
        {
            n++;
            if (!last.isValid() || e.modified > last)
                last = e.modified;
        }
    if (car) *car = safeCarName(name);
    if (files) *files = n;
    if (newest) *newest = last;
    return true;
}

QString TmCore::recycle(const QString &path) const
{
    const QString rel = QDir(m_root).relativeFilePath(path);
    const QString stamp = QDateTime::currentDateTime().toString("yyyy-MM-dd_HHmmss");
    QString dest = m_root + "/Recycle-Bin/" + stamp + "/" + rel;
    for (int n = 2; QFileInfo::exists(dest); n++)        // twice in the same second
        dest = m_root + "/Recycle-Bin/" + stamp + "_" + QString::number(n) + "/" + rel;
    QDir().mkpath(QFileInfo(dest).absolutePath());
    return QFile::rename(path, dest) ? dest : QString();
}

QStringList TmCore::incomingZips() const
{
    QStringList out;
    for (const QFileInfo &fi : QDir(incomingDir()).entryInfoList(QStringList() << "*.zip" << "*.ZIP", QDir::Files, QDir::Time))
        out << fi.absoluteFilePath();
    return out;
}

// R36S: flash_history.txt (FastECU's flash record) is merged, never replaced: the lines of both
// sides, oldest first, each once. A flash done on this device after its last zip is kept.
// Returns how many of this device's lines were not in the zip.
static int tmMergeFlashHistory(const QString &mine, const QString &fromZip)
{
    auto readLines = [](const QString &path, QStringList *head, QStringList *rows) {
        QFile f(path);
        if (!f.open(QIODevice::ReadOnly | QIODevice::Text))
            return;
        while (!f.atEnd())
        {
            const QString l = QString::fromUtf8(f.readLine()).trimmed();
            if (l.isEmpty())
                continue;
            if (l.startsWith('#'))
            {
                if (!head->contains(l))
                    *head << l;
            }
            else if (!rows->contains(l))
                *rows << l;
        }
    };
    if (!QFileInfo::exists(mine))
        return 0;
    QStringList head, rows, zipRows;
    readLines(fromZip, &head, &zipRows);
    readLines(mine, &head, &rows);
    int added = 0;
    for (const QString &r : rows)
        if (!zipRows.contains(r))
            added++;
    if (added == 0)
        return 0;                       // the zip has all of them already
    for (const QString &r : zipRows)
        if (!rows.contains(r))
            rows << r;
    rows.sort();                        // lines start with the date: oldest first
    QFile out(fromZip);
    if (!out.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text))
        return 0;
    out.write((head + rows).join('\n').toUtf8() + "\n");
    return added;
}

bool TmCore::receiveZip(const QString &zip, QString *carOut, QStringList *notes, QString *err)
{
    QList<TmZipEntry> entries;
    if (!TmZip::list(zip, entries, err))
        return false;
    QString zipCar;
    const QString prefix = tmZipCarPrefix(entries, zip, &zipCar);
    QString car = safeCarName(zipCar);
    if (car.isEmpty())
    {
        if (err) *err = QFileInfo(zip).fileName() + " is not a car zip (no car.ini in it). Make it with Send zip.";
        return false;
    }
    // "Victor/WRX" but Victor is a car here (not an owner): the car goes at the top
    const QString owner = ownerOf(car);
    if (!owner.isEmpty() && QFileInfo::exists(carDir(owner) + "/car.ini"))
    {
        if (notes) *notes << "\"" + owner + "\" is a car here, not an owner: loaded as \"" + shortName(car) + "\".";
        car = shortName(car);
    }
    // An owner's folder is never replaced by a car
    if (QFileInfo::exists(carDir(car)) && !QFileInfo::exists(carDir(car) + "/car.ini"))
    {
        if (err) *err = "\"" + car + "\" is an owner's folder here, not a car. Nothing was changed.";
        return false;
    }
    // Unpack next to the cars first: the car is only replaced once everything unpacked fine
    const QString tmp = tmDir() + "/.receiving";
    QDir(tmp).removeRecursively();
    QDir().mkpath(tmp);
    if (!TmZip::extractAll(zip, tmp, prefix, err))
    {
        QDir(tmp).removeRecursively();
        return false;
    }
    // Nothing from the zip under export/ import/, and never a device report (only there if someone
    // zipped a car folder with one in it). A definitions/ in the zip = the car's Custom definitions:
    // they replace the car's, like everything else.
    for (const char *sub : { "export", "import", "R36S-report" })
        QDir(tmp + "/" + sub).removeRecursively();
    const bool zipDefs = QFileInfo::exists(tmp + "/definitions");
    int zipDefFiles = 0;
    if (zipDefs)
    {
        QDirIterator di(tmp + "/definitions", QDir::Files, QDirIterator::Subdirectories);
        while (di.hasNext()) { di.next(); zipDefFiles++; }
    }
    // ... nor a History/ (older zips may have one): the car's own History/ is kept below
    for (const QString &d : QDir(tmp).entryList(QDir::Dirs | QDir::NoDotAndDotDot))
        if (d.compare("History", Qt::CaseInsensitive) == 0)
            QDir(tmp + "/" + d).removeRecursively();
    const QString dir = carDir(car);
    const bool existed = QFileInfo::exists(dir);
    if (existed)
    {
        // Kept from the car as it is: its export/ and import/ folders, its History/ (old ROMs and
        // logs, any case: History, history ...), and its definitions/ only when the zip has none
        // (an older zip, or a car on Internal definitions): then the R36S's own copy stays.
        QStringList keep = { "export", "import" };
        if (!zipDefs)
            keep << "definitions";
        for (const QString &d : QDir(dir).entryList(QDir::Dirs | QDir::NoDotAndDotDot))
            if (d.compare("History", Qt::CaseInsensitive) == 0)
                keep << d;
        for (const QString &sub : keep)
            if (QFileInfo::exists(dir + "/" + sub) && !QFile::rename(dir + "/" + sub, tmp + "/" + sub))
            {
                if (err) *err = QString("Could not move %1/%2").arg(dir, sub);
                return false;
            }
        // R36S: the flash record keeps this device's lines too
        const int flashKept = tmMergeFlashHistory(dir + "/flash_history.txt", tmp + "/flash_history.txt");
        if (flashKept > 0 && notes)
            *notes << QString("flash_history.txt: %1 line(s) from this device kept (they were not in the zip).").arg(flashKept);
        if (recycle(dir).isEmpty())
        {
            if (err) *err = "Could not move the old " + car + " folder to the Recycle-Bin.";
            return false;
        }
    }
    QDir().mkpath(QFileInfo(dir).absolutePath());     // the owner's folder
    if (!QFile::rename(tmp, dir))
    {
        if (err) *err = "Could not put the new " + car + " folder in place (" + tmp + ").";
        return false;
    }
    for (const char *sub : { "roms", "datalogs", "log_setups", "import", "export" })
        QDir().mkpath(dir + "/" + sub);
    // Keep the zip with the car (it is the record of what came in)
    const QString kept = dir + "/import/" + QFileInfo(zip).fileName();
    if (QFileInfo(zip).absoluteFilePath() != QFileInfo(kept).absoluteFilePath())
    {
        QFile::remove(kept);
        if (zip.startsWith(incomingDir()))
            QFile::rename(zip, kept);
        else
            QFile::copy(zip, kept);
    }
    if (carOut) *carOut = car;

    // A device report from an R36S (R36S-report/ in the zip): next to the zip, never in the car
    for (const TmZipEntry &e : entries)
        if (e.name.startsWith("R36S-report/") && !e.isDir())
        {
            const QString rep = dir + "/import/" + QFileInfo(zip).completeBaseName() + "-report";
            QDir(rep).removeRecursively();
            QString e2;
            if (TmZip::extractAll(zip, rep, "R36S-report/", &e2))
            {
                if (notes) *notes << "A device report came with it (the R36S's logs and history): "
                                     "import/" + QFileInfo(rep).fileName() + "/";
            }
            else if (notes)
                *notes << "The device report in the zip could not be unpacked: " + e2;
            break;
        }

    // What the car needs that isn't here
    TmCar c;
    if (notes && zipDefs)
        *notes << QString("Custom definitions came with the zip (%1 file%2).").arg(zipDefFiles).arg(zipDefFiles == 1 ? "" : "s");
    if (notes && loadCar(car, c))
    {
        if (c.loggerSource != "default" && !QFileInfo::exists(loggerPath(c)))
            *notes << "Logger file not found here: " + (c.loggerName.isEmpty() ? c.loggerFile : c.loggerName)
                      + (c.loggerSource == "own" ? " (Custom: Edit car > Add files, or send it in the car zip)."
                                                  : " (Internal: put it in this unit's definitions/Romraider/Logger).");
        if (c.defFormat == "romraider")
            for (const QString &f : c.romraiderFiles)
                if (!QFileInfo::exists(romraiderDir(c) + "/" + f))
                    *notes << "RomRaider definition not found here: " + f
                              + (c.defSource == "own" ? " (Custom: Edit car > Add files, or send it in the car zip)."
                                                      : " (Internal: put it in this unit's definitions/Romraider).");
        if (c.defSource == "own" && c.defFormat != "romraider")
        {
            int n = 0;
            QDirIterator di(ecuflashDir(c), QStringList() << "*.xml" << "*.XML", QDir::Files, QDirIterator::Subdirectories);
            while (di.hasNext()) { di.next(); n++; }
            if (n == 0)
                *notes << "This car uses Custom definitions, but it has none yet: send them in the car zip, "
                          "or Edit car > Add files.";
        }
        for (const QString &d : duplicateDefinitions(ecuflashDir(c)))
            *notes << "Two definitions with the same ID (FastECU may pick the wrong one): " + d;
        if (!c.protocol.isEmpty() && protocolId(c) < 0)
            *notes << "Protocol " + c.protocol + " is not in this FastECU's list: FastECU keeps its own setting.";
    }
    if (existed && notes)
        *notes << "The old " + car + " folder is in the Recycle-Bin.";
    // The active car: its FastECU settings again (protocol, folders, logger may have changed)
    if (car == activeCar())
    {
        QString e2;
        if (!use(car, &e2) && notes)
            *notes << "FastECU settings not applied: " + e2;
    }
    return true;
}

// ---------------------------------------------------------------- definitions zip (R36S, USB stick)

// The "definitions/" folder at the top of a zip, as it is spelled in it ("" = none)
static QString tmDefinitionsPrefix(const QList<TmZipEntry> &entries)
{
    for (const TmZipEntry &e : entries)
    {
        const QString n = QString(e.name).replace('\\', '/');
        if (n.startsWith("definitions/", Qt::CaseInsensitive))
            return n.left(12);
    }
    return QString();
}

bool TmCore::isDefinitionsZip(const QString &zip, int *xml, QString *err) const
{
    QList<TmZipEntry> entries;
    if (!TmZip::list(zip, entries, err))
        return false;
    QString car;
    tmZipCarPrefix(entries, zip, &car);
    const QString prefix = tmDefinitionsPrefix(entries);
    int n = 0;
    if (car.isEmpty() && !prefix.isEmpty())
        for (const TmZipEntry &e : entries)
            if (!e.isDir() && e.name.startsWith(prefix) && e.name.endsWith(".xml", Qt::CaseInsensitive))
                n++;
    if (n == 0)
    {
        if (err) *err = QFileInfo(zip).fileName() + " is not a definitions zip (definitions/ with .xml files in it).";
        return false;
    }
    if (xml) *xml = n;
    return true;
}

bool TmCore::receiveDefinitions(const QString &zip, int *files, QString *err)
{
    if (!isDefinitionsZip(zip, nullptr, err))
        return false;
    QList<TmZipEntry> entries;
    if (!TmZip::list(zip, entries, err))
        return false;
    // Unpack next to it first: the old folder is only replaced once everything unpacked fine
    const QString tmp = m_root + "/.definitions-receiving";
    QDir(tmp).removeRecursively();
    QDir().mkpath(tmp);
    if (!TmZip::extractAll(zip, tmp, tmDefinitionsPrefix(entries), err))
    {
        QDir(tmp).removeRecursively();
        return false;
    }
    int n = 0;
    QDirIterator it(tmp, QDir::Files, QDirIterator::Subdirectories);
    while (it.hasNext())
    {
        it.next();
        n++;
    }
    const QString dir = m_root + "/definitions";
    if (QFileInfo::exists(dir) && recycle(dir).isEmpty())
    {
        QDir(tmp).removeRecursively();
        if (err) *err = "Could not move the old definitions folder to the Recycle-Bin. Nothing was changed.";
        return false;
    }
    if (!QFile::rename(tmp, dir))
    {
        if (err) *err = "Could not put the new definitions in place (" + tmp + "). The old ones are in the Recycle-Bin.";
        return false;
    }
    if (files) *files = n;
    return true;
}
