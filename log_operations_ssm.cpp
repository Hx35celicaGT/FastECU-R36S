// Modified for FastECU-R36S (R36S handheld running Arch R)         Modified for FastECU-R36S by Victor, 2026-11-03
// See CHANGES-R36S.md for what changed. Original FastECU: https://github.com/miikasyvanen/fastecu-oem (GPLv3).
#include "mainwindow.h"
#include "ui_mainwindow.h"
#include "serial_port_actions.h"
#include <cmath>
#include <cstring>
#include "r36s_dyno.h"      // R36S: dyno core (HP / torque from logs)
#include <functional>

// ===== R36S: correct math for logged values =====
// FastECU's expression evaluator groups * and / from the right, so an
// expression like "x/128*14.7" (A/F Sensor) was computed as x/(128*14.7)
// and showed ~0.07 instead of ~14.7. This evaluator uses normal math rules
// (left to right, * and / before + and -, parentheses, negative numbers).
// R36S math channels: with a lookup, [Value Name] reads a logged value, and
// anything it can't work out (unknown name, no reading, divide by zero,
// stray characters) marks the result bad so it shows as --.
namespace {
struct R36SExpr
{
    const QString &s;
    int p;
    double x;
    const std::function<double(const QString &, bool &)> *lookup = nullptr;   // math channels only
    bool bad = false;
    R36SExpr(const QString &str, double xv) : s(str), p(0), x(xv) {}
    bool at(QChar c) { ws(); return p < s.size() && s.at(p) == c; }
    void ws() { while (p < s.size() && s.at(p).isSpace()) p++; }
    double primary()
    {
        ws();
        if (p >= s.size()) { if (lookup) bad = true; return 0; }
        QChar c = s.at(p);
        if (c == '-' || c == '+') { p++; double v = primary(); return c == '-' ? -v : v; }
        if (c == '(') { p++; double v = sum(); if (at(')')) p++; else if (lookup) bad = true; return v; }
        if (c == '[' && lookup)
        {
            int end = s.indexOf(']', p);
            if (end < 0) { bad = true; p = s.size(); return 0; }
            QString name = s.mid(p + 1, end - p - 1);
            p = end + 1;
            bool ok = false;
            double v = (*lookup)(name, ok);
            if (!ok) bad = true;
            return v;
        }
        if (!lookup && (c == 'x' || c == 'X')) { p++; return x; }
        int start = p;
        while (p < s.size() && (s.at(p).isDigit() || s.at(p) == '.')) p++;
        if (start == p) { p++; if (lookup) bad = true; return 0; }   // skip anything unexpected
        return s.mid(start, p - start).toDouble();
    }
    double product()
    {
        double v = primary();
        for (;;) {
            if (at('*')) { p++; v *= primary(); }
            else if (at('/')) { p++; double d = primary(); if (d == 0 && lookup) bad = true; v = (d != 0) ? v / d : 0; }
            else return v;
        }
    }
    double sum()
    {
        double v = product();
        for (;;) {
            if (at('+')) { p++; v += product(); }
            else if (at('-')) { p++; v -= product(); }
            else return v;
        }
    }
};
}

static double r36sEvalExpr(const QString &expr, double x)
{
    R36SExpr e(expr, x);
    double v = e.sum();
    return std::isnan(v) || std::isinf(v) ? 0 : v;
}

// Math channel formula: [Name] values come from lookup. ok = false when it can't be worked out.
static double r36sEvalMath(const QString &expr, const std::function<double(const QString &, bool &)> &lookup, bool &ok)
{
    R36SExpr e(expr, 0);
    e.lookup = &lookup;
    double v = e.sum();
    e.ws();
    ok = !e.bad && e.p >= expr.size() && !std::isnan(v) && !std::isinf(v);
    return ok ? v : 0;
}
// ===== end R36S math =====

#include <QDomDocument>
#include <QFile>
#include <QHash>
#include <QPair>
#include <QDir>
#include <QTextStream>
#include <QFrame>
#include <QLabel>
#include <QGridLayout>
#include <QSplitter>
#include <QTimer>
#include <QFontMetrics>
#include <QElapsedTimer>

// ===== R36S: logging fixes =====
// Value length/address is now read correctly from <address length=".."> in
// FileActions::read_logger_definition_file(), so the old re-read is gone.

// Request every byte of a value (address, address+1, ...)
static void r36sAppendAddr(QByteArray &out, const QString &addrText, const QString &lenText)
{
    bool ok = false;
    uint32_t a = addrText.toUInt(&ok, 16);
    int n = qBound(1, lenText.toInt(), 4);
    for (int k = 0; k < n; k++) {
        uint32_t ak = a + k;
        out.append((char)(uint8_t)(ak >> 16));
        out.append((char)(uint8_t)(ak >> 8));
        out.append((char)(uint8_t)ak);
    }
}

// ===== R36S: log setup file, 6-box panel, min/max, switch logging =====
// Logging is set up from a text file in FastECU-Files (editable over USB):
//   /root/FastECU/Files/log_setup.txt   <- you edit this
//   /root/FastECU/Files/available_parameters.txt   <- written on connect, lists names/IDs
// "display" entries go in the 6 boxes, "log" entries are only recorded to CSV,
// "switch" entries are switches recorded to CSV.

static const QString R36S_FILES_DIR = qEnvironmentVariableIsSet("FASTECU_FILES") ? QDir(qEnvironmentVariable("FASTECU_FILES")).absolutePath() + "/" : QString("/root/FastECU/Files/");
static const int R36S_MAX_DISPLAY = 6;
static const int R36S_MAX_ADDRESSES = 80;   // one SSM A8 request: length byte limits it to ~84 addresses
// R36S: K-line SSM logging: ECU data bytes per row that still give about 9 rows a second.
// More is fine (no rows lost since the J2534 read fix, 2026-12-14), rows just come slower.
// Logger Setup shows the count, orange past this. (K-line: about 480 bytes a second, so
// rows per second = 480 / (bytes + 6).)
static const int R36S_SAFE_REPLY_BYTES = 45;

static QStringList r36sDisplayIds;                    // ids shown in the boxes, in order
static QHash<int, QPair<double, double> > r36sMinMax; // value index -> (min, max) since logging started

// R36S: math channels (math = Name | formula | unit), worked out after every ECU reply
struct R36SMathChannel
{
    QString name, formula, unit;
    bool simple = false;          // [A] op [B], made on the Math tab (editable there)
    QString a, b;                 // simple only: the two value names
    QChar op;                     // simple only: + - * /
    int index = -1;               // where its value is kept in the log value lists
    QHash<QString, int> refs;     // lower-case [name] -> log value index
    bool valid = false;           // every [name] was found
    int dec = 3;                  // decimals shown/logged
};
static QList<R36SMathChannel> r36sMathChannels;

// R36S: warning limits (warn = Name > limit), by value id
struct R36SWarn { QChar op; double limit; };
static QHash<QString, R36SWarn> r36sWarnings;
static QStringList r36sMathInputIds;   // ids logged only because a math channel uses them

// ===== R36S: Formula file - math channels per logging ECU ID =====
// Math channels live in log_setups/<ECU ID>_Formula.txt (one file per ID, like the definition .xml),
// so every setup for that ECU (Cruise, Tune, ...) and the CSV viewer share them.
// One "Name | formula | unit" per line; # lines are notes.
#include <QRegularExpression>
static QString r36sLogId;   // ECU ID the logger uses (also kept in log_setups/last_id.txt for offline use)
 
static QString r36sFormulaDir()
{
    QDir(R36S_FILES_DIR).mkpath("log_setups");
    return QDir(R36S_FILES_DIR).filePath("log_setups");
}
 
// The ID to use: the one given, else the logger's, else the last one logged
static QString r36sFormulaId(const QString &id = QString())
{
    QString s = id.trimmed().toUpper();
    if (s.isEmpty())
        s = r36sLogId;
    if (s.isEmpty())
    {
        QFile f(QDir(r36sFormulaDir()).filePath("last_id.txt"));
        if (f.open(QIODevice::ReadOnly | QIODevice::Text))
            s = QString::fromUtf8(f.readLine()).trimmed().toUpper();
    }
    s.remove(QRegularExpression("[^A-Z0-9]"));
    return s.isEmpty() ? QString("NoID") : s;
}
 
static QString r36sFormulaPath(const QString &id = QString())
{
    return QDir(r36sFormulaDir()).filePath(r36sFormulaId(id) + "_Formula.txt");
}
 
// The math lines for an ID. Until that file exists, the old "math =" lines of log_setup.txt are used.
static QStringList r36sFormulaLines(const QString &id = QString())
{
    QStringList out;
    QString path = r36sFormulaPath(id);
    bool old = !QFile::exists(path);
    QFile f(old ? R36S_FILES_DIR + "log_setup.txt" : path);
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text))
        return out;
    while (!f.atEnd())
    {
        QString t = QString::fromUtf8(f.readLine()).trimmed();
        if (t.isEmpty() || t.startsWith('#'))
            continue;
        bool isMath = t.contains('=') && t.section('=', 0, 0).trimmed().toLower() == "math";
        if (isMath)
            t = t.section('=', 1).trimmed();
        else if (old)
            continue;   // log_setup.txt: only its math lines
        if (!t.isEmpty())
            out << t;
    }
    return out;
}
 
static bool r36sFormulaSave(const QStringList &maths, const QString &id = QString())
{
    QFile f(r36sFormulaPath(id));
    if (!f.open(QIODevice::WriteOnly | QIODevice::Text | QIODevice::Truncate))
        return false;
    QTextStream os(&f);
    os << "# FastECU math channels for ECU ID " << r36sFormulaId(id) << "    Name | formula | unit\n";
    os << "# Used by every log setup for this ID and by the CSV viewer (Logger Setup > Math, CSV viewer > Math channels)\n";
    for (const QString &m : maths)
        os << m << "\n";
    return true;
}
 
// Add the lines whose names are not in the Formula file yet; returns how many were added
static int r36sFormulaMerge(const QStringList &maths, const QString &id = QString())
{
    QStringList cur = r36sFormulaLines(id), names;
    for (const QString &m : cur)
        names << m.section('|', 0, 0).trimmed().toLower();
    int added = 0;
    for (const QString &m : maths)
    {
        QString n = m.section('|', 0, 0).trimmed().toLower();
        if (n.isEmpty() || names.contains(n))
            continue;
        cur << m;
        names << n;
        added++;
    }
    if (added > 0 || !QFile::exists(r36sFormulaPath(id)))
        r36sFormulaSave(cur, id);
    return added;
}
 
// The ECU ID in a log's name, fastecu_<ID>_2026-11-20_14h07m00s.csv ("" for older logs without it)
static QString r36sCsvLogId(const QString &path)
{
    // R36S: a saved dyno pull, fastecu_Dyno_Pull<N>_<ID>_<log date>.csv, has the ID of its log
    static const QRegularExpression re("^fastecu_(?:Dyno_Pull\\d+_)?([A-Za-z0-9]+)_\\d{4}-\\d{2}-\\d{2}_");
    QRegularExpressionMatch m = re.match(QFileInfo(path).fileName());
    return m.hasMatch() ? m.captured(1).toUpper() : QString();
}
 
// Logging starts with this ECU ID: remember it, and move any "math =" lines of log_setup.txt
// into its Formula file (so a math line typed into log_setup.txt by hand still works)
static void r36sFormulaStart(const QString &ecuid)
{
    QString id = ecuid.trimmed().toUpper();
    id.remove(QRegularExpression("[^A-Z0-9]"));
    if (id.isEmpty())
        return;
    r36sLogId = id;
    QFile lf(QDir(r36sFormulaDir()).filePath("last_id.txt"));
    if (lf.open(QIODevice::WriteOnly | QIODevice::Text | QIODevice::Truncate))
        QTextStream(&lf) << id << "\n";
 
    QString path = R36S_FILES_DIR + "log_setup.txt";
    QStringList kept, maths;
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text))
        return;
    while (!f.atEnd())
    {
        QString raw = QString::fromUtf8(f.readLine());
        while (raw.endsWith('\n') || raw.endsWith('\r'))
            raw.chop(1);
        QString t = raw.trimmed();
        if (!t.startsWith('#') && t.contains('=') && t.section('=', 0, 0).trimmed().toLower() == "math")
        {
            maths << t.section('=', 1).trimmed();
            continue;
        }
        kept << raw;
    }
    f.close();
    if (maths.isEmpty())
        return;
    r36sFormulaMerge(maths, id);
    if (f.open(QIODevice::WriteOnly | QIODevice::Text | QIODevice::Truncate))
    {
        QTextStream os(&f);
        for (const QString &l : kept)
            os << l << "\n";
    }
}
// ===== end R36S Formula file =====

void r36sResetMinMax()
{
    r36sMinMax.clear();
}

// Unique switch byte addresses (and which switches use them) for one A8 request
static QVector<uint32_t> r36sSwitchAddresses(FileActions::LogValuesStructure *lv, const QString &protocol)
{
    QVector<uint32_t> addrs;
    for (int i = 0; i < lv->lower_panel_switch_id.length(); i++)
    {
        for (int j = 0; j < lv->log_switch_id.length(); j++)
        {
            if (lv->lower_panel_switch_id.at(i) == lv->log_switch_id.at(j) &&
                lv->log_switch_protocol.at(j) == protocol &&
                lv->log_switch_enabled.at(j) == "1")
            {
                bool ok = false;
                uint32_t a = lv->log_switch_address.at(j).toUInt(&ok, 16) & 0xFFFFFF;
                if (ok && !addrs.contains(a))
                    addrs.append(a);
                break;
            }
        }
    }
    return addrs;
}

// Indexes (into logValues lists) of values requested in one SSM A8 read, in order.
// Only enabled values with an address are included, and only as many as fit in one request
// (space for the switch bytes is kept free).
static QVector<int> r36sLogValueIndexes(FileActions::LogValuesStructure *lv, const QString &protocol)
{
    QVector<int> indexes;
    int budget = R36S_MAX_ADDRESSES - r36sSwitchAddresses(lv, protocol).length();
    int used = 0;
    for (int i = 0; i < lv->lower_panel_log_value_id.length(); i++)
    {
        for (int j = 0; j < lv->log_value_id.length(); j++)
        {
            if (lv->lower_panel_log_value_id.at(i) == lv->log_value_id.at(j) &&
                lv->log_value_protocol.at(j) == protocol &&
                lv->log_value_enabled.at(j) == "1" &&
                !lv->log_value_address.at(j).isEmpty() &&
                 lv->log_value_ecu_byte_index.at(j) != "ard" &&   // R36S: Arduino values are not asked from the ECU
                lv->log_value_ecu_byte_index.at(j) != "math")    // R36S: math channels are worked out here
            {
                int len = qBound(1, lv->log_value_length.at(j).toInt(), 4);
                if (used + len <= budget && !indexes.contains(j))
                {
                    indexes.append(j);
                    used += len;
                }
                break;
            }
        }
    }
    return indexes;
}

static int r36sFindValue(FileActions::LogValuesStructure *lv, const QString &protocol, const QString &key)
{
    QString k = key.trimmed().toLower();
    for (int j = 0; j < lv->log_value_id.length(); j++)
    {
        // only values the ECU can be asked for (calculated values have no address)
        if (lv->log_value_protocol.at(j) != protocol || lv->log_value_enabled.at(j) != "1" || lv->log_value_address.at(j).isEmpty())
            continue;
        if (lv->log_value_id.at(j).toLower() == k || lv->log_value_name.at(j).trimmed().toLower() == k)
            return j;
    }
    return -1;
}

static int r36sFindSwitch(FileActions::LogValuesStructure *lv, const QString &protocol, const QString &key)
{
    QString k = key.trimmed().toLower();
    for (int j = 0; j < lv->log_switch_id.length(); j++)
    {
        if (lv->log_switch_protocol.at(j) != protocol || lv->log_switch_enabled.at(j) != "1")
            continue;
        if (lv->log_switch_id.at(j).toLower() == k || lv->log_switch_name.at(j).trimmed().toLower() == k)
            return j;
    }
    return -1;
}

static QString r36sUnit(FileActions::LogValuesStructure *lv, int j)
{
    QStringList c = lv->log_value_units.at(j).split(",");
    return c.length() > 1 ? c.at(1) : QString();
}

// Shown when log_setup.txt has no usable "display" lines (first 6 this ECU supports)
static const QStringList R36S_DEFAULT_DISPLAY = {
    "Engine Speed", "Coolant Temperature", "Manifold Relative Pressure", "IAM", "A/F Sensor #1",
    "Ignition Total Timing", "Intake Air Temperature", "Mass Airflow", "Battery Voltage", "Engine Load (Relative)" };

// Also load the extended values listed for other ECU IDs (log_setup.txt: extended_ecu_id = ...).
// For a tune that reports its own ECU ID but uses the RAM layout of a known ROM.
static int r36sAddExtendedFor(FileActions::LogValuesStructure *lv, const QStringList &ids)
{
    int added = 0;
    if (lv->std_log_value_count < 0 || ids.isEmpty())
        return 0;
    for (int i = 0; i < lv->ext_id.length(); i++)
    {
        QStringList ecus = lv->ext_ecu_ids.at(i).split(',');
        bool match = false;
        for (const QString &id : ids)
            if (ecus.contains(id)) { match = true; break; }
        if (!match)
            continue;
        bool exists = false;
        for (int j = lv->std_log_value_count; j < lv->log_value_id.length(); j++)
            if (lv->log_value_id.at(j) == lv->ext_id.at(i) && lv->log_value_protocol.at(j) == lv->ext_protocol.at(i)) { exists = true; break; }
        if (exists)
            continue;
        lv->log_value_protocol.append(lv->ext_protocol.at(i));
        lv->log_value_id.append(lv->ext_id.at(i));
        lv->log_value_name.append(lv->ext_name.at(i));
        lv->log_value_description.append(lv->ext_description.at(i));
        lv->log_value_ecu_byte_index.append("ext");
        lv->log_value_ecu_bit.append("0");
        lv->log_value_target.append(lv->ext_target.at(i));
        lv->log_value_enabled.append("1");
        lv->log_value.append("0.00");
        lv->log_value_address.append(lv->ext_address.at(i));
        lv->log_value_length.append(lv->ext_length.at(i));
        lv->log_value_units.append(lv->ext_units.at(i));
        lv->log_value_storagetype.append(lv->ext_storagetype.at(i));
        lv->log_value_endian.append(lv->ext_endian.at(i));
        added++;
    }
    return added;
}

// Up to 6 display ids: what FastECU already had, else the defaults this ECU supports
static QStringList r36sFallbackDisplay(FileActions::LogValuesStructure *lv, const QString &protocol)
{
    QStringList ids;
    for (const QString &id : lv->lower_panel_log_value_id)
    {
        int j = r36sFindValue(lv, protocol, id);
        if (j >= 0 && !ids.contains(lv->log_value_id.at(j)) && ids.length() < R36S_MAX_DISPLAY)
            ids.append(lv->log_value_id.at(j));
    }
    for (const QString &name : R36S_DEFAULT_DISPLAY)
    {
        int j = r36sFindValue(lv, protocol, name);
        if (j >= 0 && !ids.contains(lv->log_value_id.at(j)) && ids.length() < R36S_MAX_DISPLAY)
            ids.append(lv->log_value_id.at(j));
    }
    return ids;
}

static void r36sWriteTemplate(const QString &path, FileActions::LogValuesStructure *lv, const QString &protocol)
{
    QFile f(path);
    if (!f.open(QFile::WriteOnly | QFile::Text))
        return;
    QTextStream out(&f);
    out << "# FastECU logging setup - edit over USB.\n"
           "# After saving, turn Logging off and on again in FastECU to reload.\n"
           "#\n"
           "# Use a parameter NAME or its ID, exactly as listed in available_parameters.txt\n"
           "#   display = shown in the 6 boxes (2 across, 3 down), in this order (max 6)\n"
           "#   log     = recorded to the CSV log file only (not shown)\n"
           "#   switch  = switch recorded to the CSV log file\n"
           "# Everything under display and log is recorded when \"Log to file\" is on.\n"
           "#\n"
           "# extended_ecu_id = also load the extended values listed for this ECU ID\n"
           "#   (only for a tune built on that ROM - its RAM addresses must match)\n"
           "#\n"
           "# warn = Name > limit   (or <)  the box turns red while this is true\n"
           "# math = Name | formula | unit   a calculated value (unit optional)\n"
           "#   values in [brackets], + - * / numbers and ( ), and math names defined above it, e.g.\n"
           "#   math = AFR Error | [Wideband AFR (Arduino)] / [A/F Sensor #1] | ratio\n"
           "#   Values a math channel uses are logged to CSV with it.\n"
           "# Lines starting with # are ignored.\n\n";
    for (const QString &id : r36sFallbackDisplay(lv, protocol))
    {
        int j = lv->log_value_id.indexOf(id);
        if (j >= 0)
            out << "display = " << lv->log_value_name.at(j) << "\n";
    }
    out << "\n# log = Mass Airflow\n# switch = Clutch Switch\n# extended_ecu_id = 134271823F\n"
           "# warn = Coolant Temperature > 220\n# math = Mass Airflow / Engine Speed | [Mass Airflow] / [Engine Speed]\n";
}

static void r36sWriteAvailable(const QString &path, FileActions::LogValuesStructure *lv, const QString &protocol,
                               const QString &ecuid, const QStringList &notFound, const QStringList &notes)
{
    QFile f(path);
    if (!f.open(QFile::WriteOnly | QFile::Text))
        return;
    QTextStream out(&f);
    out << "# Parameters available for ECU ID " << ecuid << " (written by FastECU when it connects)\n"
        << "# Copy a name, or the ID in [brackets], into log_setup.txt\n\n";
    for (const QString &n : notes)
        out << "# " << n << "\n";
    if (!notes.isEmpty())
        out << "\n";
    if (!notFound.isEmpty())
    {
        out << "== NOT FOUND - check spelling in log_setup.txt ==\n";
        for (const QString &n : notFound)
            out << n << "\n";
        out << "\n";
    }
    QStringList std_lines, ext_lines, sw_lines;
    for (int j = 0; j < lv->log_value_id.length(); j++)
    {
        if (lv->log_value_protocol.at(j) != protocol || lv->log_value_enabled.at(j) != "1" || lv->log_value_address.at(j).isEmpty())
            continue;
       QString line = lv->log_value_name.at(j) + "  [" + lv->log_value_id.at(j) + "]  (" + r36sUnit(lv, j) + ")";
        if (lv->log_value_ecu_byte_index.at(j) == "math")
            continue;   // R36S: listed below with their formulas
        if (lv->log_value_ecu_byte_index.at(j) == "ext")
            ext_lines.append(line);
        else
            std_lines.append(line);
    }
    for (int j = 0; j < lv->log_switch_id.length(); j++)
    {
        if (lv->log_switch_protocol.at(j) == protocol && lv->log_switch_enabled.at(j) == "1")
            sw_lines.append(lv->log_switch_name.at(j) + "  [" + lv->log_switch_id.at(j) + "]");
    }
    std_lines.sort(Qt::CaseInsensitive);
    ext_lines.sort(Qt::CaseInsensitive);
    sw_lines.sort(Qt::CaseInsensitive);
    out << "== Standard values (" << std_lines.length() << ") ==\n" << std_lines.join("\n") << "\n\n";
    out << "== Extended values for this ECU ID (" << ext_lines.length() << ") ==\n" << ext_lines.join("\n") << "\n\n";
    out << "== Switches (" << sw_lines.length() << ") ==\n" << sw_lines.join("\n") << "\n";
    // R36S: math channels, in log_setup.txt order
    out << "\n== Math channels (" << r36sMathChannels.length() << ") ==\n";
    for (const R36SMathChannel &m : r36sMathChannels)
        out << m.name << " = " << m.formula << "  (" << m.unit << ")" << (m.valid ? "" : "  <- shows -- (see NOT FOUND)") << "\n";
}

// ===== R36S: Arduino (Nano) as an extra log device =====
// The Nano prints a header, then one CSV line every 100 ms:
//   time_ms,ethanol_pct,fuel_temp,fuel_psi,oil_psi,afr,knock1,knock2,spare
// Each column becomes a log value named "... (Arduino)" that can be shown in the boxes
// and logged to CSV next to the ECU values. Turn it on in log_setup.txt:
//   arduino_port = auto            (or a port, e.g. /dev/ttyUSB1)
//   arduino_baud = 115200          (optional, default 115200)
//   arduino_units = fuel_temp:C    (optional unit overrides, column:unit, comma separated)
//   arduino_channels = arduino_channels.txt   (optional; this is the default)
// arduino_channels.txt (written by FlexCtl each time it connects) gives every column's name, unit
// and the value that means "no reading" (-1, -99, -999). Without it the old built-in list is used.
// If the Nano has no serial port (the R36S kernel has no FTDI or CH340 driver), FastECU talks
// to its FTDI FT232R or CH340 chip directly over USB instead (see "FTDI direct" below).
#include <QSerialPort>
#include <QSerialPortInfo>
#include <thread>
#include <chrono>   // R36S
#include <mutex>
#include <atomic>
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <linux/usbdevice_fs.h>

struct R36SArduinoColumn { const char *col; const char *name; const char *unit; bool minusOneIsMissing; };
static const R36SArduinoColumn R36S_ARDUINO_COLUMNS[] = {
    { "time_ms",     "Arduino Time (Arduino)",       "ms",    false },
    { "ethanol_pct", "Ethanol Content (Arduino)",    "%",     true  },
    { "fuel_temp",   "Fuel Temperature (Arduino)",   "F",     true  },
    { "fuel_psi",    "Fuel Pressure (Arduino)",      "psi",   true  },
    { "oil_psi",     "Oil Pressure (Arduino)",       "psi",   true  },
    { "afr",         "Wideband AFR (Arduino)",       "AFR",   true  },
    { "knock1",      "Knock 1 (Arduino)",            "level", false },
    { "knock2",      "Knock 2 (Arduino)",            "level", false },
    { "spare",       "Spare (Arduino)",              "",      false },
};

static QSerialPort *r36sArduinoPort = nullptr;
static FileActions::LogValuesStructure *r36sArduinoLv = nullptr;
static QString r36sArduinoProtocol;
static QString r36sArduinoEcuPort;          // the OBD cable's port, never used for the Arduino
static QStringList r36sArduinoColumns;       // column names from the Nano's header line
static QByteArray r36sArduinoBuffer;
static QElapsedTimer r36sArduinoLastLine;
static QHash<QString, QString> r36sArduinoUnits;

// Column names, units and "no reading" values from arduino_channels.txt (FlexCtl writes it on connect)
//   column = name | unit | value meaning no reading (blank = none) | decimals
struct R36SArduinoChannel { QString name, unit; bool hasMissing = false; double missing = 0; };
static QHash<QString, R36SArduinoChannel> r36sArduinoChannels;
static QStringList r36sArduinoChannelOrder;

static void r36sArduinoLoadChannels(const QString &path)
{
    r36sArduinoChannels.clear();
    r36sArduinoChannelOrder.clear();
    QFile f(path);
    if (!f.open(QFile::ReadOnly | QFile::Text))
        return;
    QTextStream in(&f);
    while (!in.atEnd())
    {
        QString line = in.readLine().trimmed();
        if (line.isEmpty() || line.startsWith('#'))
            continue;
        int eq = line.indexOf('=');
        if (eq <= 0)
            continue;
        QString col = line.left(eq).trimmed();
        QStringList p = line.mid(eq + 1).split('|');
        R36SArduinoChannel c;
        c.name = p.value(0).trimmed();
        c.unit = p.value(1).trimmed();
        QString m = p.value(2).trimmed();
        if (!m.isEmpty())
            c.missing = m.toDouble(&c.hasMissing);
        if (c.name.isEmpty())
            c.name = col + " (Arduino)";
        r36sArduinoChannels.insert(col, c);
        r36sArduinoChannelOrder << col;
    }
}

void r36sArduinoSetEcuPort(const QString &port)
{
    r36sArduinoEcuPort = port.split(" - ").at(0).trimmed();
}

static int r36sArduinoIndex(FileActions::LogValuesStructure *lv, const QString &col)
{
    QString id = "ARD_" + col;
    for (int j = lv->log_value_id.length() - 1; j >= 0; j--)
        if (lv->log_value_id.at(j) == id && lv->log_value_protocol.at(j) == r36sArduinoProtocol)
            return j;
    return -1;
}

// Add one log value for an Arduino column (once)
static void r36sArduinoAddColumn(FileActions::LogValuesStructure *lv, const QString &col)
{
    if (col == "" || r36sArduinoIndex(lv, col) >= 0)
        return;
    QString name = col + " (Arduino)", unit;
    for (const R36SArduinoColumn &c : R36S_ARDUINO_COLUMNS)
        if (col == c.col) { name = c.name; unit = c.unit; }
    if (r36sArduinoChannels.contains(col))
    {
        name = r36sArduinoChannels.value(col).name;
        unit = r36sArduinoChannels.value(col).unit;
    }
    if (r36sArduinoUnits.contains(col))
        unit = r36sArduinoUnits.value(col);
    lv->log_value_protocol.append(r36sArduinoProtocol);
    lv->log_value_id.append("ARD_" + col);
    lv->log_value_name.append(name);
    lv->log_value_description.append("Arduino column " + col);
    lv->log_value_ecu_byte_index.append("ard");   // not requested from the ECU
    lv->log_value_ecu_bit.append("0");
    lv->log_value_target.append("1");
    lv->log_value_enabled.append("1");
    lv->log_value.append("--");
    lv->log_value_address.append("ard");
    lv->log_value_length.append("1");
    lv->log_value_units.append("conversion 0," + unit + ",x,0.00,0,0,0");
    lv->log_value_storagetype.append("");
    lv->log_value_endian.append("big");
}

// True if v means "no reading" for this column: from arduino_channels.txt, else the old -1 rule
static bool r36sArduinoIsMissing(const QString &col, double v)
{
    QHash<QString, R36SArduinoChannel>::const_iterator it = r36sArduinoChannels.constFind(col);
    if (it != r36sArduinoChannels.constEnd())
        return it.value().hasMissing && v == it.value().missing;
    for (const R36SArduinoColumn &c : R36S_ARDUINO_COLUMNS)
        if (col == c.col) return c.minusOneIsMissing && v == -1;
    return false;
}


static void r36sArduinoLine(const QByteArray &raw)
{
    FileActions::LogValuesStructure *lv = r36sArduinoLv;
    QString line = QString::fromLatin1(raw).trimmed();
    if (!lv || line.isEmpty())
        return;
    if (line.startsWith("time_ms,"))
    {
        // Header: remember the column order, add any columns we did not know about
        r36sArduinoColumns = line.split(',');
        for (QString &c : r36sArduinoColumns) c = c.trimmed();
        for (const QString &c : r36sArduinoColumns) r36sArduinoAddColumn(lv, c);
        return;
    }
    if (r36sArduinoColumns.isEmpty())
    {
        // Header missed (Nano was already running): accept lines in the known column order,
        // from arduino_channels.txt if there is one, else the old built-in list
        QStringList known = r36sArduinoChannelOrder;
        if (known.isEmpty())
            for (const R36SArduinoColumn &c : R36S_ARDUINO_COLUMNS) known << c.col;
        QStringList parts = line.split(',');
        bool numeric = (parts.length() == known.length());
        for (const QString &p : parts) { bool ok = false; p.trimmed().toDouble(&ok); numeric = numeric && ok; }
        if (!numeric)
            return;                              // I2C scan lines etc. before the header
        r36sArduinoColumns = known;
        for (const QString &c : r36sArduinoColumns) r36sArduinoAddColumn(lv, c);
    }
    QStringList parts = line.split(',');
    if (parts.length() != r36sArduinoColumns.length())
        return;                                  // partial or garbled line
    r36sArduinoLastLine.start();
    for (int i = 0; i < parts.length(); i++)
    {
        const QString &col = r36sArduinoColumns.at(i);
        int j = r36sArduinoIndex(lv, col);
        if (j < 0) continue;
        bool ok = false;
        double v = parts.at(i).trimmed().toDouble(&ok);
        if (!ok || r36sArduinoIsMissing(col, v))
        {
            lv->log_value.replace(j, "--");      // no reading: shown as -- and left out of min/max
            continue;
        }
        lv->log_value.replace(j, parts.at(i).trimmed());
        QHash<int, QPair<double, double> >::iterator mm = r36sMinMax.find(j);
        if (mm == r36sMinMax.end())
            r36sMinMax.insert(j, qMakePair(v, v));
        else
        {
            mm.value().first = qMin(mm.value().first, v);
            mm.value().second = qMax(mm.value().second, v);
        }
    }
}

// ===== R36S: Tactrix 2.5 mm jack (channel 9) =====
// The OpenPort's jack is a receive-only serial input. Its bytes arrive mixed into the Tactrix
// stream; J2534::PassThruReadMsgs collects them and read_log_serial_data() hands them here.
// Turn it on in log_setup.txt (one device on the jack at a time):
//   lm2 = jack              Innovate LM-2 (MTS) -> Wideband Lambda / AFR / Status (LM-2)
//   arduino_port = jack     the Nano's CSV through the jack instead of its own USB cable
//   aem = jack              AEM UEGO serial (9600, "14.7") -> Wideband AFR / Lambda (AEM)
//   jack_baud = 19200       optional (MTS is always 19200; AEM defaults to 9600)
enum R36SJackMode { R36S_JACK_OFF, R36S_JACK_LM2, R36S_JACK_ARDUINO, R36S_JACK_AEM };
static R36SJackMode r36sJackMode = R36S_JACK_OFF;
static int r36sJackBaud = 19200;
static QByteArray r36sJackBuffer;
static QElapsedTimer r36sJackLastPacket;
// R36S: Innovate ECF-1 (ecf1 = on, with lm2 = jack or lm2 = auto): 3 sensor words follow the lambda pair
static bool r36sEcf1 = false;
static double r36sEcf1PressMax = 140.0;          // ecf1_press_max = psi at 5 V (the pressure sensor's range)

static int r36sJackIndex(FileActions::LogValuesStructure *lv, const QString &id)
{
    for (int j = lv->log_value_id.length() - 1; j >= 0; j--)
        if (lv->log_value_id.at(j) == id && lv->log_value_protocol.at(j) == r36sArduinoProtocol)
            return j;
    return -1;
}

static void r36sJackAddValue(FileActions::LogValuesStructure *lv, const QString &id, const QString &name,
                             const QString &unit, const QString &decimals)
{
    if (r36sJackIndex(lv, id) >= 0)
        return;
    lv->log_value_protocol.append(r36sArduinoProtocol);
    lv->log_value_id.append(id);
    lv->log_value_name.append(name);
    lv->log_value_description.append("Tactrix AUX");
    lv->log_value_ecu_byte_index.append("ard");   // not requested from the ECU
    lv->log_value_ecu_bit.append("0");
    lv->log_value_target.append("1");
    lv->log_value_enabled.append("1");
    lv->log_value.append("--");
    lv->log_value_address.append("ard");
    lv->log_value_length.append("1");
    lv->log_value_units.append("conversion 0," + unit + ",x," + decimals + ",0,0,0");
    lv->log_value_storagetype.append("");
    lv->log_value_endian.append("big");
}

static void r36sJackSet(FileActions::LogValuesStructure *lv, const QString &id, double v, int decimals, bool valid)
{
    int j = r36sJackIndex(lv, id);
    if (j < 0)
        return;
    if (!valid)
    {
        lv->log_value.replace(j, "--");          // shown as -- and left out of min/max
        return;
    }
    lv->log_value.replace(j, QString::number(v, 'f', decimals));
    QHash<int, QPair<double, double> >::iterator mm = r36sMinMax.find(j);
    if (mm == r36sMinMax.end())
        r36sMinMax.insert(j, qMakePair(v, v));
    else
    {
        mm.value().first = qMin(mm.value().first, v);
        mm.value().second = qMax(mm.value().second, v);
    }
}

// One MTS packet. The first word pair after the header is the LM-2's lambda:
//   word 0 = 010 FFF 1 A7 / 0 A6..A0  (F = function, 0 = lambda valid, 4 = warming up; A = AFR multiplier x10)
//   word 1 = 00 L12..L7 / 0 L6..L0    (lambda = (L + 500) / 1000)
static void r36sLm2Packet(const QByteArray &p)
{
    FileActions::LogValuesStructure *lv = r36sArduinoLv;
    if (!lv || p.length() < 6)
        return;
    uint8_t b2 = p.at(2), b3 = p.at(3), b4 = p.at(4), b5 = p.at(5);
    if ((b2 & 0xE2) != 0x42)
        return;                                  // not a lambda word pair
    int func = (b2 >> 2) & 0x07;
    double afrMult = (((b2 & 0x01) << 7) | (b3 & 0x7F)) / 10.0;
    double lambda = ((((b4 & 0x3F) << 7) | (b5 & 0x7F)) + 500) / 1000.0;
    r36sJackLastPacket.start();
    r36sJackSet(lv, "LM2_STATUS", func, 0, true);
    r36sJackSet(lv, "LM2_LAMBDA", lambda, 3, func == 0);
    r36sJackSet(lv, "LM2_AFR", lambda * afrMult, 2, func == 0);
    // R36S: ECF-1: after the lambda pair come 3 sensor words, 10 bits each (0-1023 = 0-5 V):
    //   fuel temp (-40 to 257 F), fuel pressure (0 to ecf1_press_max psi), ethanol (0 to 100 %)
    if (r36sEcf1 && p.length() >= 12)
    {
        auto aux = [&p](int at) { return (((uint8_t)p.at(at) & 0x07) << 7) | ((uint8_t)p.at(at + 1) & 0x7F); };
        r36sJackSet(lv, "ECF_FUEL_TEMP", -40.0 + aux(6) * 297.0 / 1023.0, 1, true);
        r36sJackSet(lv, "ECF_FUEL_PRESS", aux(8) * r36sEcf1PressMax / 1023.0, 1, true);
        r36sJackSet(lv, "ECF_ETHANOL", aux(10) * 100.0 / 1023.0, 1, true);
    }
}

// R36S: AEM UEGO serial (X-Series 30-0300/0310/0333/0334, legacy 30-4110): 9600 8N1, "14.7\r\n".
// The gauge sends what it displays (AFR on the gasoline scale, or lambda). Under 3.0 = lambda.
// The legacy 30-4110 sends AFR only, about 40 lines a second. Through the Tactrix AUX some lines
// arrive garbled ("14*5", "1\x14.5") and some still read as a wrong number (4.5, 10.5, 2.1), so:
//   - only lines shaped like "14.7" / "0.85" are used, the rest are skipped
//   - the value shown is the median of the last 5 good ones (one or two bad readings never show)
//   - -- only after 1.5 s without a good value
static QByteArray r36sAemBuffer;
static QElapsedTimer r36sAemLastLine;
static double r36sAemHist[5];
static int r36sAemCount = 0;

// One AEM line: 1-2 digits, '.', 1-3 digits, 0.5 to 25. Anything else is a garbled line.
static bool r36sAemParse(const QByteArray &line, double &v)
{
    int dot = line.indexOf('.');
    if (dot < 1 || dot > 2 || dot == line.size() - 1 || line.size() > 6)
        return false;
    for (int i = 0; i < line.size(); i++)
        if (i != dot && (line.at(i) < '0' || line.at(i) > '9'))
            return false;
    v = line.toDouble();
    return v >= 0.5 && v <= 25.0;
}

static void r36sAemFeed(FileActions::LogValuesStructure *lv, const QByteArray &data)
{
    r36sAemBuffer.append(data);
    int nl;
    while ((nl = r36sAemBuffer.indexOf('\n')) >= 0)
    {
        QByteArray line = r36sAemBuffer.left(nl).trimmed();   // trimmed() drops the \r
        r36sAemBuffer.remove(0, nl + 1);
        double v = 0;
        if (!r36sAemParse(line, v))                           // garbled line or gauge text: skip it
            continue;
        if (!r36sAemLastLine.isValid() || r36sAemLastLine.elapsed() > 1500)
            r36sAemCount = 0;                                 // fresh start after a gap
        r36sAemLastLine.start();                              // time of the last GOOD value
        for (int k = 0; k < 4; k++)
            r36sAemHist[k] = r36sAemHist[k + 1];
        r36sAemHist[4] = v;
        if (++r36sAemCount < 5)
            continue;                                         // need 5 values for the median
        double s[5];                                          // median of 5 (small insertion sort)
        for (int k = 0; k < 5; k++)
        {
            double x = r36sAemHist[k];
            int m = k;
            while (m > 0 && s[m - 1] > x) { s[m] = s[m - 1]; m--; }
            s[m] = x;
        }
        double med = s[2];
        double lambda = (med < 3.0) ? med : med / 14.7;
        r36sJackSet(lv, "AEM_LAMBDA", lambda, 3, true);
        r36sJackSet(lv, "AEM_AFR", lambda * 14.7, 2, true);
    }
    if (r36sAemBuffer.size() > 256) r36sAemBuffer.clear();     // no line endings = wrong baud/wiring
    if (r36sAemLastLine.isValid() && r36sAemLastLine.elapsed() > 1500)
    {
        r36sJackSet(lv, "AEM_AFR", 0, 0, false);               // no good value for 1.5 s
        r36sJackSet(lv, "AEM_LAMBDA", 0, 0, false);
    }
}

// R36S: Innovate MTS stream (LM-2 / MTX). buf keeps the part of a packet not complete yet.
// Used for the Tactrix AUX and for a USB serial adapter (PC).
static void r36sMtsFeed(FileActions::LogValuesStructure *lv, QByteArray &buf, const QByteArray &data)
{
    buf.append(data);
    while (buf.size() >= 2)
    {
        // MTS header word: bits 15, 13, 9 and 7 set; length in words = bit 8 + bits 6..0
        int i = 0;
        while (i + 1 < buf.size() &&
               !(((uint8_t)buf.at(i) & 0xA2) == 0xA2 && ((uint8_t)buf.at(i + 1) & 0x80) == 0x80))
            i++;
        if (i)
            buf.remove(0, i);
        if (buf.size() < 2)
            break;
        int words = (((uint8_t)buf.at(0) & 0x01) << 7) | ((uint8_t)buf.at(1) & 0x7F);
        int need = 2 + 2 * words;
        if (buf.size() < need)
            break;
        r36sLm2Packet(buf.left(need));
        buf.remove(0, need);
    }
    if (buf.size() > 4096) buf.clear();
    if (r36sJackLastPacket.isValid() && r36sJackLastPacket.elapsed() > 1500)
        for (const char *id : { "LM2_LAMBDA", "LM2_AFR", "LM2_STATUS", "ECF_ETHANOL", "ECF_FUEL_TEMP", "ECF_FUEL_PRESS" })
            r36sJackSet(lv, id, 0, 0, false);    // LM-2 / ECF-1 stopped sending
}

// R36S: ecf1 = on and ecf1_press_max from log_setup.txt. Called where the LM-2 values are added
// (Innovate on the Tactrix AUX or on USB). Adds the ECF-1 values when it is on. Returns a note.
static QString r36sEcf1Setup(FileActions::LogValuesStructure *lv)
{
    r36sEcf1 = false;
    r36sEcf1PressMax = 140.0;
    QFile f(QDir(R36S_FILES_DIR).filePath("log_setup.txt"));
    if (f.open(QFile::ReadOnly | QFile::Text))
    {
        QTextStream in(&f);
        while (!in.atEnd())
        {
            QString t = in.readLine().trimmed();
            if (t.startsWith('#')) continue;
            int eq = t.indexOf('=');
            if (eq < 0) continue;
            QString kind = t.left(eq).trimmed().toLower(), val = t.mid(eq + 1).trimmed().toLower();
            if (kind == "ecf1") r36sEcf1 = (val == "on" || val == "yes" || val == "1");
            else if (kind == "ecf1_press_max" && val.toDouble() > 0) r36sEcf1PressMax = val.toDouble();
        }
    }
    if (!r36sEcf1)
        return QString();
    r36sJackAddValue(lv, "ECF_ETHANOL", "Ethanol Content (ECF-1)", "%", "0.0");
    r36sJackAddValue(lv, "ECF_FUEL_TEMP", "Fuel Temperature (ECF-1)", "F", "0.0");
    r36sJackAddValue(lv, "ECF_FUEL_PRESS", "Fuel Pressure (ECF-1)", "psi", "0.0");
    return "ECF-1: ethanol / fuel temp / fuel pressure (pressure sensor " + QString::number(r36sEcf1PressMax) + " psi at 5 V)";
}

static void r36sJackFeed(const QByteArray &data)
{
    FileActions::LogValuesStructure *lv = r36sArduinoLv;
    if (!lv)
        return;
    if (r36sJackMode == R36S_JACK_ARDUINO)
    {
        r36sArduinoBuffer.append(data);
        int nl;
        while ((nl = r36sArduinoBuffer.indexOf('\n')) >= 0)
        {
            r36sArduinoLine(r36sArduinoBuffer.left(nl));
            r36sArduinoBuffer.remove(0, nl + 1);
        }
        if (r36sArduinoBuffer.size() > 4096) r36sArduinoBuffer.clear();
        if (r36sArduinoLastLine.isValid() && r36sArduinoLastLine.elapsed() > 1500)
            for (const QString &c : r36sArduinoColumns)
            {
                int j = r36sArduinoIndex(lv, c);
                if (j >= 0) lv->log_value.replace(j, "--");
            }
        return;
    }
    if (r36sJackMode == R36S_JACK_AEM)
    {
        r36sAemFeed(lv, data);
        return;
    }
    r36sMtsFeed(lv, r36sJackBuffer, data);
}


// Called by MainWindow::read_log_serial_data() after each Tactrix read
void r36sJackPoll(SerialPortActions *serial)
{
    if (r36sJackMode == R36S_JACK_OFF || !serial || !serial->get_use_openport2_adapter())
        return;
    r36sJackFeed(serial->take_jack_data(r36sJackBaud));
}



// ---- FTDI direct: talk to the Nano's FT232R chip over USB (no kernel driver needed) ----
// Uses Linux usbfs (/dev/bus/usb/BBB/DDD). A reader thread collects the bytes; the
// FastECU timer hands them to r36sArduinoLine on the main thread.
static int r36sFtdiFd = -1;
static std::thread r36sFtdiThread;
static std::atomic<bool> r36sFtdiRun(false);
static std::mutex r36sFtdiMutex;
static QByteArray r36sFtdiIn;
static QString r36sFtdiName;

static bool r36sFtdiControl(int fd, int request, int value, int index)
{
    struct usbdevfs_ctrltransfer c;
    memset(&c, 0, sizeof(c));
    c.bRequestType = 0x40;                       // vendor request, host to device
    c.bRequest = request;
    c.wValue = value;
    c.wIndex = index;
    c.wLength = 0;
    c.timeout = 1000;
    c.data = nullptr;
    return ioctl(fd, USBDEVFS_CONTROL, &c) >= 0;
}

// FT232R baud rate divisor (3 MHz base clock, 1/8 steps), as the FTDI driver computes it
static void r36sFtdiBaudValue(int baud, int &value, int &index)
{
    static const int fracCode[8] = { 0, 3, 2, 4, 1, 5, 6, 7 };
    int div8 = (3000000 * 8 + baud / 2) / baud;
    uint32_t enc = (div8 >> 3) | (fracCode[div8 & 7] << 14);
    if (enc == 1) enc = 0;                       // 3 Mbaud
    else if (enc == 0x4001) enc = 1;             // 2 Mbaud
    value = enc & 0xFFFF;
    index = (enc >> 16) & 0xFFFF;
}

// CH340 / CH341 setup, the same as the Linux ch341 driver: read version, init, baud, 8N1, DTR/RTS
static int r36sCh340Version(int fd)
{
    unsigned char buf[2] = { 0, 0 };
    struct usbdevfs_ctrltransfer c;
    memset(&c, 0, sizeof(c));
    c.bRequestType = 0xC0;                       // vendor request, device to host
    c.bRequest = 0x5F;                           // read version
    c.wLength = 2;
    c.timeout = 1000;
    c.data = buf;
    return ioctl(fd, USBDEVFS_CONTROL, &c) >= 0 ? buf[0] : -1;
}

static int r36sCh340BaudValue(int baud)          // 115200 gives 0xCC03
{
    uint32_t factor = 1532620800u / (uint32_t)baud;
    int divisor = 3;
    while (factor > 0xFFF0 && divisor) { factor >>= 3; divisor--; }
    factor = 0x10000 - factor;
    return (factor & 0xFF00) | divisor;
}

static bool r36sCh340Modem(int fd, bool on)      // DTR + RTS, sent inverted
{
    return r36sFtdiControl(fd, 0xA4, (~(on ? 0x60 : 0x00)) & 0xFFFF, 0);
}

static bool r36sCh340Setup(int fd, int baud)
{
    int version = r36sCh340Version(fd);
    if (version < 0) return false;
    int val = r36sCh340BaudValue(baud);
    if (version > 0x27) val |= 0x80;             // send short packets at once
    return r36sFtdiControl(fd, 0xA1, 0, 0)                               // serial init
        && r36sFtdiControl(fd, 0x9A, 0x1312, val)                        // baud rate
        && (version < 0x30 || r36sFtdiControl(fd, 0x9A, 0x2518, 0xC3))   // 8N1, RX + TX on
        && r36sCh340Modem(fd, true);
}

// Find an FT232R (0403:6001) or CH340 (1a86:7523 / 1a86:5523) in /sys and open it through usbfs
static int r36sFtdiOpenDevice(QString &name, bool &isCh340)
{
    QDir sys("/sys/bus/usb/devices");
    for (const QString &d : sys.entryList(QDir::Dirs | QDir::NoDotAndDotDot))
    {
        auto readAttr = [&](const char *a) {
            QFile f(sys.filePath(d) + "/" + a);
            return f.open(QFile::ReadOnly) ? QString(f.readAll()).trimmed() : QString();
        };
        QString id = readAttr("idVendor") + ":" + readAttr("idProduct");
        if (id != "0403:6001" && id != "1a86:7523" && id != "1a86:5523")
            continue;
        isCh340 = id.startsWith("1a86");
        QString path = QString("/dev/bus/usb/%1/%2").arg(readAttr("busnum").toInt(), 3, 10, QChar('0'))
                                                    .arg(readAttr("devnum").toInt(), 3, 10, QChar('0'));
        int fd = ::open(path.toLatin1().constData(), O_RDWR);
        if (fd < 0)
            continue;
        unsigned int iface = 0;
        if (ioctl(fd, USBDEVFS_CLAIMINTERFACE, &iface) < 0)
        {
            ::close(fd);                         // a driver owns it (then it has a serial port anyway)
            continue;
        }
        name = (isCh340 ? "CH340 " : "FTDI ") + readAttr("product") + " at " + path;
        return fd;
    }
    return -1;
}

static void r36sFtdiStop()
{
    r36sFtdiRun = false;
    if (r36sFtdiThread.joinable())
        r36sFtdiThread.join();
    if (r36sFtdiFd >= 0)
    {
        unsigned int iface = 0;
        ioctl(r36sFtdiFd, USBDEVFS_RELEASEINTERFACE, &iface);
        ::close(r36sFtdiFd);
        r36sFtdiFd = -1;
    }
}

static bool r36sFtdiStart(int baud, QString &status)
{
    r36sFtdiStop();
    QString name;
    bool ch340 = false;
    int fd = r36sFtdiOpenDevice(name, ch340);
    if (fd < 0)
        return false;
    bool ok;
    if (ch340)
        ok = r36sCh340Setup(fd, baud);
    else
    {
        int value = 0, index = 0;
        r36sFtdiBaudValue(baud, value, index);
        ok = r36sFtdiControl(fd, 0, 0, 1)                  // reset
          && r36sFtdiControl(fd, 3, value, index)          // baud rate
          && r36sFtdiControl(fd, 4, 8, 1)                  // 8 data bits, no parity, 1 stop bit
          && r36sFtdiControl(fd, 2, 0, 1)                  // no flow control
          && r36sFtdiControl(fd, 9, 2, 1);                 // latency timer 2 ms (R36S: short USB waits)
    }
    if (!ok)
    {
        unsigned int iface = 0;
        ioctl(fd, USBDEVFS_RELEASEINTERFACE, &iface);
        ::close(fd);
        status = "Arduino: found " + name + " but could not set it up (" + QString(strerror(errno)) + ")";
        return true;
    }
    // Pulse DTR to restart the Nano, so its header line is sent again
    if (ch340)
    {
        r36sCh340Modem(fd, false);
        QThread::msleep(50);
        r36sCh340Modem(fd, true);
    }
    else
    {
        r36sFtdiControl(fd, 1, 0x0101, 1);
        QThread::msleep(50);
        r36sFtdiControl(fd, 1, 0x0100, 1);
    }


    r36sFtdiFd = fd;
    r36sFtdiName = name;
    r36sFtdiRun = true;
      r36sFtdiThread = std::thread([fd, ch340]() {
        unsigned char buf[512];
        while (r36sFtdiRun)
        {
            struct usbdevfs_bulktransfer b;
            b.ep = ch340 ? 0x82 : 0x81;
            b.len = sizeof(buf);
            b.timeout = 200;
            b.data = buf;
            int n = ioctl(fd, USBDEVFS_BULK, &b);
                        // R36S: rest between reads so the R36S USB port isn't kept busy nonstop (that slowed
            // the Tactrix reads). The FTDI chip holds incoming bytes; the Nano sends ~20 bytes per 20 ms.
            if (!ch340)
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            if (n < 0)
            {
                if (errno == ETIMEDOUT) continue;
                break;                               // unplugged; reopened on next Logging on
            }
             QByteArray data;
            if (ch340)
                data.append(reinterpret_cast<const char*>(buf), n);   // CH340: plain data
            else
            {
                // Every 64-byte USB packet starts with 2 FTDI status bytes
                for (int p = 0; p < n; p += 64)
                {
                    int end = qMin(p + 64, n);
                    if (end - p > 2)
                        data.append(reinterpret_cast<const char*>(buf + p + 2), end - p - 2);
                }
            }
            if (!data.isEmpty())
            {
                std::lock_guard<std::mutex> lock(r36sFtdiMutex);
                r36sFtdiIn.append(data);
                if (r36sFtdiIn.size() > 8192) r36sFtdiIn.clear();
            }
        }
        r36sFtdiRun = false;
    });

    // Main-thread timer: hand received lines to the parser
    static QTimer *pump = nullptr;
    if (!pump)
    {
        pump = new QTimer(qApp);
        QObject::connect(pump, &QTimer::timeout, []() {
            QByteArray data;
            {
                std::lock_guard<std::mutex> lock(r36sFtdiMutex);
                data.swap(r36sFtdiIn);
            }
            if (data.isEmpty()) return;
            r36sArduinoBuffer.append(data);
            int nl;
            while ((nl = r36sArduinoBuffer.indexOf('\n')) >= 0)
            {
                r36sArduinoLine(r36sArduinoBuffer.left(nl));
                r36sArduinoBuffer.remove(0, nl + 1);
            }
            if (r36sArduinoBuffer.size() > 4096) r36sArduinoBuffer.clear();
        });
        pump->start(30);
    }
    status = "Arduino: reading " + name + " directly (no serial driver) at " + QString::number(baud);
    return true;
}

// Pick the Arduino's port: the one set in log_setup.txt, or with "auto" the first
// USB serial port that is not the OBD cable (Arduino / CH340 / FTDI chips first).
static QString r36sArduinoFindPort(const QString &setting)
{
    if (setting.toLower() != "auto")
        return setting;
    QString fallback;
    for (const QSerialPortInfo &p : QSerialPortInfo::availablePorts())
    {
        QString path = p.systemLocation();
        if (path == r36sArduinoEcuPort || !(path.contains("ttyUSB") || path.contains("ttyACM")))
            continue;
        quint16 vid = p.hasVendorIdentifier() ? p.vendorIdentifier() : 0;
        if (vid == 0x2341 || vid == 0x2A03 || vid == 0x1A86 || vid == 0x0403)
            return path;
        if (fallback.isEmpty())
            fallback = path;
    }
    return fallback;
}

// Called from r36sApplyLogSetup (connect and Logging on): read the arduino_ settings,
// make sure the Arduino values exist, open the port if needed. Returns a status line.
QStringList r36sArduinoUpdate(FileActions::LogValuesStructure *lv, const QString &protocol)
{
    QString portSetting, baud = "115200";
    QString lm2Setting;                          // R36S: jack
    QString aemSetting;                          // R36S: AEM on the jack
    bool jackBaudGiven = false;    
    r36sJackBaud = 19200;
    QString channelsPath = QDir(R36S_FILES_DIR).filePath("arduino_channels.txt");
    r36sArduinoUnits.clear();
    QFile f(QDir(R36S_FILES_DIR).filePath("log_setup.txt"));
    if (f.open(QFile::ReadOnly | QFile::Text))
    {
        QTextStream in(&f);
        while (!in.atEnd())
        {
            QString line = in.readLine().trimmed();
            if (line.startsWith('#')) continue;
            int eq = line.indexOf('=');
            if (eq < 0) continue;
            QString kind = line.left(eq).trimmed().toLower();
            QString val = line.mid(eq + 1).trimmed();
            if (kind == "arduino_port") portSetting = val;
            else if (kind == "arduino_baud") baud = val;
                        else if (kind == "lm2") lm2Setting = val.toLower();                          // R36S: jack
            else if (kind == "jack_baud") { r36sJackBaud = val.toInt() > 0 ? val.toInt() : 19200; jackBaudGiven = true; }
            else if (kind == "aem") aemSetting = val.toLower();                          // R36S: jack
            else if (kind == "arduino_channels")
                channelsPath = QDir::isAbsolutePath(val) ? val : QDir(R36S_FILES_DIR).filePath(val);
            else if (kind == "arduino_units")
                for (const QString &pair : val.split(',', Qt::SkipEmptyParts))
                {
                    int c = pair.indexOf(':');
                    if (c > 0) r36sArduinoUnits.insert(pair.left(c).trimmed(), pair.mid(c + 1).trimmed());
                }
        }
    }

    // R36S: Tactrix 2.5 mm jack
    QStringList jackNotes;
    r36sJackMode = R36S_JACK_OFF;
    r36sJackBuffer.clear();
    if (portSetting.toLower() == "jack")
        r36sJackMode = R36S_JACK_ARDUINO;
    else if (lm2Setting == "jack")
    {
        r36sJackMode = R36S_JACK_LM2;
        r36sArduinoLv = lv;
        r36sArduinoProtocol = protocol;
        r36sJackAddValue(lv, "LM2_LAMBDA", "Wideband Lambda (LM-2)", "lambda", "0.000");
        r36sJackAddValue(lv, "LM2_AFR", "Wideband AFR (LM-2)", "AFR", "0.00");
        r36sJackAddValue(lv, "LM2_STATUS", "Wideband Status (LM-2)", "code", "0");
        jackNotes << "LM-2: reading the Tactrix AUX at " + QString::number(r36sJackBaud) + " (status 0 = ok, 4 = warming up)";
        QString ecfNote = r36sEcf1Setup(lv);     // R36S: ECF-1 values when ecf1 = on
        if (!ecfNote.isEmpty()) jackNotes << ecfNote;
    }
    else if (aemSetting == "jack")
    {
        r36sJackMode = R36S_JACK_AEM;
        if (!jackBaudGiven)
            r36sJackBaud = 9600;                 // AEM serial is 9600 8N1
        r36sArduinoLv = lv;
        r36sArduinoProtocol = protocol;
        r36sAemBuffer.clear();
        r36sAemLastLine.invalidate();
        r36sJackAddValue(lv, "AEM_AFR", "Wideband AFR (AEM)", "AFR", "0.00");
        r36sJackAddValue(lv, "AEM_LAMBDA", "Wideband Lambda (AEM)", "lambda", "0.000");
        jackNotes << "AEM: reading the Tactrix AUX at " + QString::number(r36sJackBaud);
    }

    if (portSetting.isEmpty())
    {
        if (r36sArduinoPort) { r36sArduinoPort->close(); }
        r36sFtdiStop();
        return jackNotes << "Arduino: off (add  arduino_port = auto  to log_setup.txt to use it)";
    }

    r36sArduinoLv = lv;
    r36sArduinoProtocol = protocol;
    r36sArduinoLoadChannels(channelsPath);
    if (r36sArduinoChannelOrder.isEmpty())       // no channel file: the old built-in columns
        for (const R36SArduinoColumn &c : R36S_ARDUINO_COLUMNS) r36sArduinoAddColumn(lv, c.col);
    for (const QString &c : r36sArduinoChannelOrder) r36sArduinoAddColumn(lv, c);
    for (const QString &c : r36sArduinoColumns) r36sArduinoAddColumn(lv, c);

    if (r36sJackMode == R36S_JACK_ARDUINO)       // R36S: the Nano's CSV comes through the Tactrix jack
    {
        if (r36sArduinoPort) { r36sArduinoPort->close(); }
        r36sFtdiStop();
        r36sArduinoColumns.clear();
        r36sArduinoBuffer.clear();
        return QStringList() << "Arduino: reading the Tactrix AUX at " + QString::number(r36sJackBaud);
    }


    if (!r36sArduinoPort)
    {
        r36sArduinoPort = new QSerialPort(qApp);
        QObject::connect(r36sArduinoPort, &QSerialPort::readyRead, []() {
            r36sArduinoBuffer.append(r36sArduinoPort->readAll());
            int nl;
            while ((nl = r36sArduinoBuffer.indexOf('\n')) >= 0)
            {
                r36sArduinoLine(r36sArduinoBuffer.left(nl));
                r36sArduinoBuffer.remove(0, nl + 1);
            }
            if (r36sArduinoBuffer.size() > 4096) r36sArduinoBuffer.clear();
        });
        QObject::connect(r36sArduinoPort, &QSerialPort::errorOccurred, [](QSerialPort::SerialPortError e) {
            if (e == QSerialPort::ResourceError) r36sArduinoPort->close();   // unplugged; reopened on next Logging on
        });
        // Values go to -- if the Nano stops sending
        QTimer *stale = new QTimer(qApp);
        QObject::connect(stale, &QTimer::timeout, []() {
            if (!r36sArduinoLv || !r36sArduinoLastLine.isValid() || r36sArduinoLastLine.elapsed() < 1500) return;
            for (const QString &c : r36sArduinoColumns)
            {
                int j = r36sArduinoIndex(r36sArduinoLv, c);
                if (j >= 0) r36sArduinoLv->log_value.replace(j, "--");
            }
        });
        stale->start(500);
    }
    if (r36sArduinoPort->isOpen())
        return QStringList() << "Arduino: reading " + r36sArduinoPort->portName();
    if (r36sFtdiRun)
        return QStringList() << "Arduino: reading " + r36sFtdiName + " directly";

    QString port = r36sArduinoFindPort(portSetting);
    if (port.isEmpty())
    {
        // No serial port for the Nano (no FTDI / CH340 driver on the R36S): talk to the chip directly
        QString status;
        r36sArduinoColumns.clear();
        r36sArduinoBuffer.clear();
        if (r36sFtdiStart(baud.toInt() > 0 ? baud.toInt() : 115200, status))
            return QStringList() << (status.isEmpty() ? "Arduino: reading " + r36sFtdiName + " directly at " + baud : status);
        return QStringList() << "Arduino: no USB serial port, FTDI or CH340 chip found besides the OBD cable (" + r36sArduinoEcuPort + ")";
    }
    r36sArduinoPort->setPortName(port);
    r36sArduinoPort->setBaudRate(baud.toInt() > 0 ? baud.toInt() : 115200);
    r36sArduinoColumns.clear();                  // wait for the header after the Nano restarts
    r36sArduinoBuffer.clear();
    if (!r36sArduinoPort->open(QIODevice::ReadOnly))
        return QStringList() << "Arduino: could not open " + port + " (" + r36sArduinoPort->errorString() + ")";
    return QStringList() << "Arduino: reading " + port + " at " + baud;
}
// ===== end R36S Arduino =====

// ===== R36S: AEM / Innovate wideband through a USB serial adapter (PC) =====
// log_setup.txt:  aem = auto   or  aem = /dev/ttyUSB0      (aem = jack is the Tactrix AUX instead)
//                 lm2 = auto   or  lm2 = /dev/ttyUSB0      (lm2 = jack is the Tactrix AUX instead)
// Uses the system's serial driver, so it is for the PC: the R36S has no driver for USB serial
// adapters (its Arduino over USB is read directly from the FTDI / CH340 chip instead).
static QSerialPort *r36sWbPort = nullptr;
static int r36sWbDevice = 0;                     // 0 off, 1 AEM, 2 LM-2 / MTX
static QByteArray r36sWbMtsBuffer;
 
static QString r36sWidebandUsbUpdate(FileActions::LogValuesStructure *lv, const QString &protocol)
{
    QString aem, lm2;
    QFile f(QDir(R36S_FILES_DIR).filePath("log_setup.txt"));
    if (f.open(QFile::ReadOnly | QFile::Text))
    {
        QTextStream in(&f);
        while (!in.atEnd())
        {
            QString t = in.readLine().trimmed();
            if (t.startsWith('#')) continue;
            int eq = t.indexOf('=');
            if (eq < 0) continue;
            QString kind = t.left(eq).trimmed().toLower(), val = t.mid(eq + 1).trimmed();
            if (kind == "aem") aem = val;
            else if (kind == "lm2") lm2 = val;
        }
    }
    QString setting;
    int dev = 0;
    if (!aem.isEmpty() && aem.toLower() != "jack") { dev = 1; setting = aem; }
    else if (!lm2.isEmpty() && lm2.toLower() != "jack") { dev = 2; setting = lm2; }
    QString name = dev == 1 ? "AEM" : "LM-2";
 
    if (!r36sWbPort)
    {
        r36sWbPort = new QSerialPort(qApp);
        QObject::connect(r36sWbPort, &QSerialPort::readyRead, []() {
            QByteArray data = r36sWbPort->readAll();
            if (!r36sArduinoLv) return;
            if (r36sWbDevice == 1) r36sAemFeed(r36sArduinoLv, data);
            else if (r36sWbDevice == 2) r36sMtsFeed(r36sArduinoLv, r36sWbMtsBuffer, data);
        });
        QObject::connect(r36sWbPort, &QSerialPort::errorOccurred, [](QSerialPort::SerialPortError e) {
            if (e == QSerialPort::ResourceError) r36sWbPort->close();   // unplugged; reopened on next Logging on
        });
        // Values go to -- if the wideband stops sending (the feeds check the time)
        QTimer *stale = new QTimer(qApp);
        QObject::connect(stale, &QTimer::timeout, []() {
            if (!r36sArduinoLv) return;
            if (r36sWbDevice == 1) r36sAemFeed(r36sArduinoLv, QByteArray());
            else if (r36sWbDevice == 2) r36sMtsFeed(r36sArduinoLv, r36sWbMtsBuffer, QByteArray());
        });
        stale->start(500);
    }
    if (r36sWbPort->isOpen() && dev == r36sWbDevice && r36sWbPort->portName() == QSerialPortInfo(r36sArduinoFindPort(setting)).portName())
        return name + ": reading " + r36sWbPort->portName() + " (USB)";
    r36sWbPort->close();
    r36sWbDevice = dev;
    if (dev == 0)
        return QString();
 
    r36sArduinoLv = lv;
    r36sArduinoProtocol = protocol;
    if (dev == 1)
    {
        r36sAemBuffer.clear();
        r36sAemLastLine.invalidate();
        r36sJackAddValue(lv, "AEM_AFR", "Wideband AFR (AEM)", "AFR", "0.00");
        r36sJackAddValue(lv, "AEM_LAMBDA", "Wideband Lambda (AEM)", "lambda", "0.000");
    }
    else
    {
        r36sWbMtsBuffer.clear();
        r36sJackLastPacket.invalidate();
        r36sJackAddValue(lv, "LM2_LAMBDA", "Wideband Lambda (LM-2)", "lambda", "0.000");
        r36sJackAddValue(lv, "LM2_AFR", "Wideband AFR (LM-2)", "AFR", "0.00");
        r36sJackAddValue(lv, "LM2_STATUS", "Wideband Status (LM-2)", "code", "0");
        r36sEcf1Setup(lv);                       // R36S: ECF-1 values when ecf1 = on
        if (r36sEcf1) name = "ECF-1";
    }
    QString port = r36sArduinoFindPort(setting);
    if (port.isEmpty())
        return name + ": no USB serial port found (USB widebands are for the PC; the R36S has no driver for USB serial adapters)";
    int baud = dev == 1 ? 9600 : 19200;          // AEM 9600 8N1, Innovate MTS 19200 8N1
    r36sWbPort->setPortName(port);
    r36sWbPort->setBaudRate(baud);
    r36sWbPort->setDataBits(QSerialPort::Data8);
    r36sWbPort->setParity(QSerialPort::NoParity);
    r36sWbPort->setStopBits(QSerialPort::OneStop);
    r36sWbPort->setFlowControl(QSerialPort::NoFlowControl);
    if (!r36sWbPort->open(QIODevice::ReadOnly))
        return name + ": could not open " + port + " (" + r36sWbPort->errorString() + ")";
    return name + ": reading " + port + " at " + QString::number(baud) + " (USB)";
}
// ===== end R36S USB wideband =====

// ===== R36S: math channels and warnings =====
// log_setup.txt:
//   math = Name | formula | unit     e.g.  math = AFR Error | [Wideband AFR (Arduino)] / [A/F Sensor #1] | ratio
//   warn = Name > limit   (or <)     e.g.  warn = Coolant Temperature > 220
// A math channel is added to the log values like an Arduino value (never asked from the ECU),
// so it can be shown in a box, logged to CSV, get min/max and a warning, and be graphed.
// Simple channels made on the Math tab are written as  Name | [A] op [B]  with Name = "A op B".
#include <QRegularExpression>

static int r36sDecimals(FileActions::LogValuesStructure *lv, int j)
{
    QStringList c = lv->log_value_units.at(j).split(",");
    if (c.length() < 4) return 2;
    QStringList f = c.at(3).split(".");
    return f.length() > 1 ? f.at(1).count('0') : 0;
}

static QString r36sMathOpText(QChar op) { return op == '*' ? QString("x") : QString(op); }

static QString r36sMathAutoName(const QString &a, QChar op, const QString &b)
{
    return a + " " + r36sMathOpText(op) + " " + b;
}

// Split one math line (the text after "math =") into its parts
static R36SMathChannel r36sMathParse(const QString &text)
{
    R36SMathChannel m;
    QStringList parts = text.split('|');
    m.name = parts.value(0).trimmed();
    m.formula = parts.value(1).trimmed();
    m.unit = parts.value(2).trimmed();
    static const QRegularExpression simpleRe("^\\[([^\\]]+)\\]\\s*([-+*/])\\s*\\[([^\\]]+)\\]$");
    QRegularExpressionMatch mt = simpleRe.match(m.formula);
    if (mt.hasMatch() && parts.length() == 2)
    {
        QString a = mt.captured(1).trimmed(), b = mt.captured(3).trimmed();
        QChar op = mt.captured(2).at(0);
        if (m.name == r36sMathAutoName(a, op, b))
        {
            m.simple = true;
            m.a = a; m.b = b; m.op = op;
        }
    }
    return m;
}

// The log_setup.txt text for a simple channel
static QString r36sMathSimpleLine(const QString &a, QChar op, const QString &b)
{
    return r36sMathAutoName(a, op, b) + " | [" + a + "] " + QString(op) + " [" + b + "]";
}

// Make the math channels from the "math =" lines, in file order. A channel can use
// ECU/Arduino values and math channels above it. Names it can't find go to notFound.
static void r36sMathBuild(FileActions::LogValuesStructure *lv, const QString &protocol,
                          const QStringList &lines, QStringList &notFound)
{
    // Old channels are switched off first, so a formula only finds channels made above it
    for (int j = 0; j < lv->log_value_id.length(); j++)
        if (lv->log_value_protocol.at(j) == protocol && lv->log_value_ecu_byte_index.at(j) == "math")
        {
            lv->log_value_enabled.replace(j, "0");
            lv->log_value.replace(j, "--");
        }
    r36sMathChannels.clear();

    static const QRegularExpression nameRe("\\[([^\\]]*)\\]");
    for (const QString &line : lines)
    {
        R36SMathChannel m = r36sMathParse(line);
        if (m.name.isEmpty() || m.formula.isEmpty())
        {
            notFound.append("math = " + line + "   (needs  Name | formula)");
            continue;
        }
        if (r36sFindValue(lv, protocol, m.name) >= 0)
        {
            notFound.append("math = " + line + "   (the name " + m.name + " is already used)");
            continue;
        }

        // Find every [name] it uses
        m.valid = true;
        QRegularExpressionMatchIterator it = nameRe.globalMatch(m.formula);
        while (it.hasNext())
        {
            QString n = it.next().captured(1).trimmed();
            int j = r36sFindValue(lv, protocol, n);
            if (j < 0)
            {
                notFound.append("math " + m.name + ": [" + n + "]");
                m.valid = false;
                continue;
            }
            m.refs.insert(n.toLower(), j);
        }

        // Simple channels: unit and decimals from the two values
        if (m.simple && m.valid)
        {
            int ja = m.refs.value(m.a.toLower()), jb = m.refs.value(m.b.toLower());
            QString ua = r36sUnit(lv, ja), ub = r36sUnit(lv, jb);
            if (m.op == '+' || m.op == '-')
            {
                m.unit = ua.isEmpty() ? ub : ua;
                m.dec = qMax(r36sDecimals(lv, ja), r36sDecimals(lv, jb));
            }
            else if (m.op == '*')
                m.unit = ua.isEmpty() ? ub : (ub.isEmpty() ? ua : ua + "*" + ub);
            else
                m.unit = (ua == ub) ? QString("ratio") : (ub.isEmpty() ? ua : ua + "/" + ub);
        }
        m.unit.remove(',');   // a comma would break the units field

        // Its place in the log value lists (kept between reloads so indexes stay put)
        QString id = "MATH_" + m.name;
        int j = -1;
        for (int k = 0; k < lv->log_value_id.length(); k++)
            if (lv->log_value_id.at(k) == id && lv->log_value_protocol.at(k) == protocol) { j = k; break; }
        QString units = "conversion 0," + m.unit + ",x,0." + QString(m.dec, '0') + ",0,0,0";
        if (j < 0)
        {
            lv->log_value_protocol.append(protocol);
            lv->log_value_id.append(id);
            lv->log_value_name.append(m.name);
            lv->log_value_description.append("Math channel: " + m.formula);
            lv->log_value_ecu_byte_index.append("math");   // not requested from the ECU
            lv->log_value_ecu_bit.append("0");
            lv->log_value_target.append("1");
            lv->log_value_enabled.append("1");
            lv->log_value.append("--");
            lv->log_value_address.append("math");
            lv->log_value_length.append("1");
            lv->log_value_units.append(units);
            lv->log_value_storagetype.append("");
            lv->log_value_endian.append("big");
            j = lv->log_value_id.length() - 1;
        }
        else
        {
            lv->log_value_description.replace(j, "Math channel: " + m.formula);
            lv->log_value_units.replace(j, units);
            lv->log_value_enabled.replace(j, "1");
            lv->log_value.replace(j, "--");
        }
        m.index = j;
        r36sMathChannels.append(m);
    }
}

// Work out every math channel from the latest values (called after each ECU reply)
static void r36sMathUpdate(FileActions::LogValuesStructure *lv)
{
    for (const R36SMathChannel &m : r36sMathChannels)
    {
        if (m.index < 0 || m.index >= lv->log_value.length())
            continue;
        bool ok = m.valid;
        double v = 0;
        if (ok)
        {
            std::function<double(const QString &, bool &)> lookup = [lv, &m](const QString &n, bool &good) {
                good = false;
                int j = m.refs.value(n.trimmed().toLower(), -1);
                if (j < 0 || j >= lv->log_value.length())
                    return 0.0;
                return lv->log_value.at(j).toDouble(&good);   // "--" = no reading
            };
            v = r36sEvalMath(m.formula, lookup, ok);
        }
        if (!ok)
        {
            lv->log_value.replace(m.index, "--");   // left out of min/max and warnings
            continue;
        }
        QString text = QString::number(v, 'f', m.dec);
        lv->log_value.replace(m.index, text);
        double shown = text.toDouble();
        QHash<int, QPair<double, double> >::iterator mm = r36sMinMax.find(m.index);
        if (mm == r36sMinMax.end())
            r36sMinMax.insert(m.index, qMakePair(shown, shown));
        else
        {
            mm.value().first = qMin(mm.value().first, shown);
            mm.value().second = qMax(mm.value().second, shown);
        }
    }
}

// The math channel kept at a log value index, or nullptr
static const R36SMathChannel *r36sMathAt(int j)
{
    for (const R36SMathChannel &m : r36sMathChannels)
        if (m.index == j) return &m;
    return nullptr;
}

// "Coolant Temperature > 220" -> warning for that value. False if it can't be read.
static bool r36sWarnParse(FileActions::LogValuesStructure *lv, const QString &protocol, const QString &text)
{
    int pos = qMax(text.lastIndexOf('<'), text.lastIndexOf('>'));
    if (pos <= 0)
        return false;
    bool ok = false;
    double limit = text.mid(pos + 1).trimmed().toDouble(&ok);
    int j = r36sFindValue(lv, protocol, text.left(pos));
    if (!ok || j < 0)
        return false;
    r36sWarnings.insert(lv->log_value_id.at(j), R36SWarn{ text.at(pos), limit });
    return true;
}

// True when the value is past its warning limit ("--" never is)
static bool r36sWarnActive(FileActions::LogValuesStructure *lv, int j)
{
    QHash<QString, R36SWarn>::const_iterator w = r36sWarnings.constFind(lv->log_value_id.at(j));
    if (w == r36sWarnings.constEnd())
        return false;
    bool ok = false;
    double v = lv->log_value.at(j).toDouble(&ok);
    if (!ok)
        return false;
    return w.value().op == '>' ? v > w.value().limit : v < w.value().limit;
}
// ===== end R36S math channels and warnings =====


// Read log_setup.txt and set what is requested, shown and logged. Called on connect and when logging starts.
void r36sApplyLogSetup(FileActions::LogValuesStructure *lv, const QString &protocol, const QString &ecuid)
{
    if (!lv)
        return;
    QDir dir(R36S_FILES_DIR);
    if (!dir.exists())
    {
        // Not started through the R36S launcher: keep FastECU's own selection
        r36sDisplayIds = lv->lower_panel_log_value_id.mid(0, R36S_MAX_DISPLAY);
        return;
    }
    QString setupPath = dir.filePath("log_setup.txt");
    if (!QFile::exists(setupPath))
        r36sWriteTemplate(setupPath, lv, protocol);
    r36sFormulaStart(ecuid);   // R36S: math lines go to log_setups/<ECU ID>_Formula.txt

    QStringList display, logged, switches, notFound, notes;
    QList<QPair<QString, QString> > entries;   // (kind, key) in file order
    QStringList extraIds;
    QFile f(setupPath);
    if (f.open(QFile::ReadOnly | QFile::Text))
    {
        QTextStream in(&f);
        while (!in.atEnd())
        {
            QString line = in.readLine().trimmed();
            if (line.isEmpty() || line.startsWith('#'))
                continue;
            int eq = line.indexOf('=');
            if (eq < 0)
                continue;
            QString kind = line.left(eq).trimmed().toLower();
            QString key = line.mid(eq + 1).trimmed();
            if (key.isEmpty())
                continue;
            if (kind == "extended_ecu_id")
            {
                for (const QString &id : key.toUpper().remove(' ').split(',', Qt::SkipEmptyParts))
                    if (!extraIds.contains(id)) extraIds.append(id);
                continue;
            }
            entries.append(qMakePair(kind, key));
        }
    }

    // Extended values for extra ECU IDs must exist before names are matched
    r36sAddExtendedFor(lv, extraIds);

        notes << r36sArduinoUpdate(lv, protocol);   // R36S: Arduino values + port
    {
        QString wb = r36sWidebandUsbUpdate(lv, protocol);   // R36S: AEM / Innovate on a USB serial adapter (PC)
        if (!wb.isEmpty()) notes << wb;
    }        

    // R36S: math channels must exist before display/log/warn names are matched
    QStringList mathLines = r36sFormulaLines(ecuid);   // R36S: from log_setups/<ECU ID>_Formula.txt
    r36sMathBuild(lv, protocol, mathLines, notFound);
    r36sWarnings.clear();

    for (const QPair<QString, QString> &e : entries)
    {
        {
            QString kind = e.first;
            QString key = e.second;
            if (kind == "display" || kind == "log")
            {
                int j = r36sFindValue(lv, protocol, key);
                if (j < 0) { notFound.append(kind + " = " + key); continue; }
                QString id = lv->log_value_id.at(j);
                if (kind == "display" && display.length() < R36S_MAX_DISPLAY && !display.contains(id))
                    display.append(id);
                else if (!logged.contains(id) && !display.contains(id))
                    logged.append(id);
            }
            else if (kind == "switch")
            {
                int j = r36sFindSwitch(lv, protocol, key);
                if (j < 0) { notFound.append(kind + " = " + key); continue; }
                if (!switches.contains(lv->log_switch_id.at(j)))
                    switches.append(lv->log_switch_id.at(j));
            }

                        else if (kind == "warn")
            {
                if (!r36sWarnParse(lv, protocol, key))
                    notFound.append(kind + " = " + key);
            }

        }

    }

    if (display.isEmpty())
    {
        // Never leave the boxes empty
        display = r36sFallbackDisplay(lv, protocol);
        for (const QString &id : display)
            logged.removeAll(id);
        notes << "log_setup.txt has no usable display lines - showing defaults. Add display = ... lines to choose.";
    }

    // R36S: values a shown/logged math channel uses are logged too (and math channels
    // it uses, and theirs), so the math always has fresh inputs and the CSV shows them
    QStringList all = display + logged;
    r36sMathInputIds.clear();
    for (int i = 0; i < all.length(); i++)
    {
        int j = r36sFindValue(lv, protocol, all.at(i));
        const R36SMathChannel *m = j >= 0 ? r36sMathAt(j) : nullptr;
        if (!m)
            continue;
        for (int ref : m->refs)
        {
            QString id = lv->log_value_id.at(ref);
            if (!all.contains(id))
            {
                all.append(id);
                logged.append(id);
                r36sMathInputIds.append(id);
            }
        }
    }

    r36sDisplayIds = display;
    lv->lower_panel_log_value_id = display + logged;   // request + CSV order: display first, then log
    lv->lower_panel_switch_id = switches;

    int extCount = 0;
    for (int j = 0; j < lv->log_value_id.length(); j++)
        if (lv->log_value_protocol.at(j) == protocol && lv->log_value_ecu_byte_index.at(j) == "ext")
            extCount++;
    notes.prepend("Extended values loaded: " + QString::number(extCount) +
                  (extraIds.isEmpty() ? QString(" (for ECU ID ") + ecuid + ")"
                                      : QString(" (ECU ID ") + ecuid + " + extended_ecu_id " + extraIds.join(",") + ")"));

    if (!ecuid.isEmpty())
        r36sWriteAvailable(dir.filePath("available_parameters.txt"), lv, protocol, ecuid, notFound, notes);
}

// ---- 6-box panel (2 across, 3 down) ----
static void r36sPanelFitFonts(QWidget *panel)
{
    for (int i = 0; i < R36S_MAX_DISPLAY; i++)
    {
        QFrame *box = panel->findChild<QFrame*>("r36sBox" + QString::number(i));
        if (!box) continue;
        int h = box->height(), w = box->width();
        QLabel *title = box->findChild<QLabel*>("r36sTitle");
        QLabel *value = box->findChild<QLabel*>("r36sValue");
        QLabel *minmax = box->findChild<QLabel*>("r36sMinMax");
        int tpx = qBound(9, h * 17 / 100, 16);
        int mpx = tpx;   // R36S: min/max same size as the title
        int vpx = qBound(12, h * 40 / 100, 48);
        QFont vf("Arial");
        while (vpx > 12)
        {
            vf.setPixelSize(vpx);
            if (QFontMetrics(vf).horizontalAdvance("-8888.88") <= w * 80 / 100) break;
            vpx--;
        }
        QFont tf("Arial"); tf.setPixelSize(tpx); tf.setBold(true);
        QFont mf("Arial"); mf.setPixelSize(mpx);
        vf.setPixelSize(vpx);
        if (title) title->setFont(tf);
        if (minmax) minmax->setFont(mf);
        if (value) { value->setFont(vf); value->setProperty("r36s_unit_px", qMax(8, vpx * 45 / 100)); }
    }
}

class R36SPanelScaler : public QObject
{
public:
    explicit R36SPanelScaler(QObject *parent) : QObject(parent) {}
protected:
    bool eventFilter(QObject *obj, QEvent *event) override
    {
        if (event->type() == QEvent::Resize)
        {
            QWidget *panel = qobject_cast<QWidget*>(obj);
            QTimer::singleShot(0, panel, [panel]() { r36sPanelFitFonts(panel); });
        }
        return false;
    }
};

// R36S: box border, red background while its warning is on
static void r36sBoxStyle(QFrame *box, bool warn)
{
    if (box->property("r36s_warn").isValid() && box->property("r36s_warn").toBool() == warn)
        return;   // unchanged: don't restyle every update
    box->setProperty("r36s_warn", warn);
    box->setStyleSheet("QFrame#" + box->objectName() + "{border:1px solid palette(window-text);border-radius:5px;" +
                       (warn ? "background-color:#ff3030;" : "") + "}");
}
// ===== R36S: warning alarm sound =====
// R36S: a box turning red also sounds an alarm, so a warning is heard while driving.
// The sound is FastECU-Files/warning_alarm.wav. FastECU makes a two-tone beep there the first
// time; put your own .wav in its place (same name) to use a different sound.
// It plays with aplay (ALSA), on the R36S and the PC: no Qt Multimedia needed.
#include <QProcess>
#include <QElapsedTimer>
#include <QFile>
#include <QDataStream>
#include <QDir>
#include <QtMath>
static const int R36S_ALARM_REPEAT_MS = 1000;   // R36S: while a box stays red, sound again every 1 s
 
// R36S: the alarm file; made the first time (two short beeps, 0.6 s)
static QString r36sAlarmFile()
{
    // R36S: one alarm sound for every car: FastECU-Files/TuneManager/warning_alarm.wav
    // (R36S_FILES_DIR = FastECU-Files for None, or the active car's folder under TuneManager/,
    // with or without an owner). No TuneManager folder: FastECU-Files, as before.
    const QString filesDir = QDir::cleanPath(R36S_FILES_DIR);
    const int tmPos = filesDir.indexOf("/TuneManager/");
    QString alarmDir = (tmPos >= 0 ? filesDir.left(tmPos) : filesDir) + "/TuneManager";
    if (!QDir(alarmDir).exists())
        alarmDir = filesDir;
    const QString path = alarmDir + "/warning_alarm.wav";
    if (QFile::exists(path))
        return path;
    const int rate = 22050;
    QByteArray pcm;
    auto tone = [&pcm, rate](double hz, double sec) {
        const int n = int(rate * sec), fade = rate / 200;   // 5 ms fade in / out: no clicks
        for (int k = 0; k < n; k++)
        {
            double env = qMin(1.0, qMin(k, n - 1 - k) / double(fade));
            qint16 v = qint16(0.7 * 32767 * env * qSin(2 * M_PI * hz * k / rate));
            pcm.append(char(v & 0xff));
            pcm.append(char((v >> 8) & 0xff));
        }
    };
    auto gap = [&pcm, rate](double sec) { pcm.append(QByteArray(int(rate * sec) * 2, '\0')); };
    tone(988, 0.15); gap(0.07); tone(1319, 0.15); gap(0.07); tone(988, 0.15);
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly))
        return QString();
    QDataStream ds(&f);
    ds.setByteOrder(QDataStream::LittleEndian);
    ds.writeRawData("RIFF", 4); ds << quint32(36 + pcm.size()); ds.writeRawData("WAVE", 4);
    ds.writeRawData("fmt ", 4); ds << quint32(16) << quint16(1) << quint16(1) << quint32(rate)
                                   << quint32(rate * 2) << quint16(2) << quint16(16);
    ds.writeRawData("data", 4); ds << quint32(pcm.size());
    ds.writeRawData(pcm.constData(), pcm.size());
    return path;
}
 
// R36S: play the alarm, unless it is still playing
static void r36sAlarmPlay()
{
    static QProcess *player = nullptr;
    if (!player)
        player = new QProcess;
    if (player->state() != QProcess::NotRunning)
        return;
    const QString file = r36sAlarmFile();
    if (!file.isEmpty())
        player->start("aplay", QStringList() << "-q" << file);
}
 
// R36S: red box + alarm. Sounds as soon as a box turns red, then every 2 s while any box is red.
static void r36sBoxAlarm(QFrame *box, bool warn)
{
    static QElapsedTimer last;
    r36sBoxStyle(box, warn);
    const bool was = box->property("r36sRed").toBool();
    box->setProperty("r36sRed", warn);
    if (warn && (!was || !last.isValid() || last.elapsed() >= R36S_ALARM_REPEAT_MS))
    {
        r36sAlarmPlay();
        last.restart();
    }
}
// ===== end R36S warning alarm sound =====
static QWidget *r36sPanel(QWidget *area)
{
    QWidget *panel = area->findChild<QWidget*>("r36sPanel");
    if (panel)
        return panel;

    // Hide the old log box grid and the switch row; the panel replaces them
    if (QWidget *old = area->findChild<QWidget*>("r36sGridHost"))
        old->hide();
    QWidget *top = area->window();
    if (QWidget *sw = top->findChild<QWidget*>("switchBoxWidget"))
        sw->hide();

    panel = new QWidget(area);
    panel->setObjectName("r36sPanel");
    QGridLayout *grid = new QGridLayout(panel);
    grid->setContentsMargins(2, 2, 2, 2);
    grid->setSpacing(3);
    for (int i = 0; i < R36S_MAX_DISPLAY; i++)
    {
        QFrame *box = new QFrame(panel);
        box->setObjectName("r36sBox" + QString::number(i));
        r36sBoxStyle(box, false);
        QVBoxLayout *v = new QVBoxLayout(box);
        v->setContentsMargins(5, 2, 5, 2);
        v->setSpacing(0);
        QLabel *title = new QLabel(box);   title->setObjectName("r36sTitle");
        QLabel *value = new QLabel(box);   value->setObjectName("r36sValue");
        QLabel *minmax = new QLabel(box);  minmax->setObjectName("r36sMinMax");
        title->setAlignment(Qt::AlignLeft | Qt::AlignVCenter);
        value->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
        minmax->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
        // R36S: min / max use the theme's text colour (no fixed black: unreadable in Dark)
        value->setTextFormat(Qt::RichText);
        for (QLabel *l : {title, value, minmax})
            l->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        value->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Ignored);   // R36S: only the big number shrinks
        v->addWidget(title);
        v->addWidget(value, 1);
        v->addWidget(minmax);
        grid->addWidget(box, i / 2, i % 2);   // 2 across, 3 down
    }
    for (int r = 0; r < 3; r++) grid->setRowStretch(r, 1);
    for (int c = 0; c < 2; c++) grid->setColumnStretch(c, 1);

    if (QBoxLayout *outer = qobject_cast<QBoxLayout*>(area->layout()))
        outer->addWidget(panel, 1);
    panel->installEventFilter(new R36SPanelScaler(panel));

    area->hide();   // R36S: hidden until Logging is turned on (see r36sShowLogPanel)
    return panel;
}

// Titles/units for the 6 boxes (called when the selection changes)
void r36sPanelSetup(QWidget *area, FileActions::LogValuesStructure *lv, const QString &protocol)
{
    if (!area || !lv) return;
    QWidget *panel = r36sPanel(area);
    QStringList ids = r36sDisplayIds;
    if (ids.isEmpty())
        ids = lv->lower_panel_log_value_id.mid(0, R36S_MAX_DISPLAY);
    for (int i = 0; i < R36S_MAX_DISPLAY; i++)
    {
        QFrame *box = panel->findChild<QFrame*>("r36sBox" + QString::number(i));
        if (!box) continue;
        int index = -1;
        if (i < ids.length())
        {
            for (int j = 0; j < lv->log_value_id.length(); j++)
                if (lv->log_value_id.at(j) == ids.at(i) && lv->log_value_protocol.at(j) == protocol) { index = j; break; }
        }
        box->setProperty("r36s_index", index);
        box->findChild<QLabel*>("r36sTitle")->setText(index >= 0 ? lv->log_value_name.at(index) : QString());
        box->findChild<QLabel*>("r36sValue")->setText(index >= 0 ? "--" : QString());
        box->findChild<QLabel*>("r36sMinMax")->setText(QString());
        r36sBoxStyle(box, false);   // R36S: no warning until a value arrives
    }
    r36sPanelFitFonts(panel);
}

// Live values + min/max for the 6 boxes
void r36sPanelUpdate(QWidget *area, FileActions::LogValuesStructure *lv)
{
    if (!area || !lv) return;
    QWidget *panel = area->findChild<QWidget*>("r36sPanel");
    if (!panel) return;
    for (int i = 0; i < R36S_MAX_DISPLAY; i++)
    {
        QFrame *box = panel->findChild<QFrame*>("r36sBox" + QString::number(i));
        if (!box) continue;
        int j = box->property("r36s_index").toInt();
        if (j < 0 || j >= lv->log_value.length()) continue;
        r36sBoxAlarm(box, r36sWarnActive(lv, j));   // R36S: red + alarm sound while past its warning limit
        QLabel *value = box->findChild<QLabel*>("r36sValue");
        int upx = value->property("r36s_unit_px").toInt();
        if (upx <= 0) upx = 10;
        value->setText(lv->log_value.at(j) + " <span style=\"font-size:" + QString::number(upx) +
                       "px;\">" + r36sUnit(lv, j).toHtmlEscaped() + "</span>");
        QHash<int, QPair<double, double> >::const_iterator it = r36sMinMax.constFind(j);
        if (it != r36sMinMax.constEnd())
        {
            QString cur = lv->log_value.at(j);
            int dec = cur.contains('.') ? cur.length() - cur.indexOf('.') - 1 : 0;
            box->findChild<QLabel*>("r36sMinMax")->setText("min " + QString::number(it.value().first, 'f', dec) +
                                                           "   max " + QString::number(it.value().second, 'f', dec));
        }
    }
}
// ===== end R36S log setup / panel =====

// R36S: show the panel filling the screen when Logging starts, hide it when Logging stops.
// The divider stays at the top edge, so it can still be dragged down to shrink the panel.
#include <QMainWindow>
#include <QStatusBar>
#include <QMenuBar>
#include <QMenu>
#include <QAction>
#include <QScreen>

// If the window has grown past the screen (status bar pushed off the bottom), pull it back
static void r36sKeepWindowOnScreen(QWidget *win)
{
    if (!win || win->isMaximized() || win->isFullScreen() || !win->screen())
        return;
    QSize avail = win->screen()->availableGeometry().size();
    QSize now = win->size();
    if (now.width() > avail.width() || now.height() > avail.height())
        win->resize(qMin(now.width(), avail.width()), qMin(now.height(), avail.height()));
}

void r36sShowLogPanel(QWidget *area, bool show)
{
    if (!area)
        return;
    QWidget *win = area->window();
    if (!show)
    {
        area->hide();
        QTimer::singleShot(0, win, [win]() { r36sKeepWindowOnScreen(win); });
        return;
    }
    area->show();
    if (QSplitter *split = qobject_cast<QSplitter*>(area->parentWidget()))
    {
        QTimer::singleShot(0, split, [split, area, win]() {
            QList<int> sizes;
            for (int k = 0; k < split->count(); k++)
                sizes << (split->widget(k) == area ? split->height() : 0);
            split->setSizes(sizes);
            r36sKeepWindowOnScreen(win);
        });
    }
}

// R36S: tick/untick a menu item (e.g. "Logging", "Log to file") without running its action
void r36sSetMenuChecked(QMenuBar *bar, const QString &text, bool checked)
{
    if (!bar)
        return;
    for (QMenu *menu : bar->findChildren<QMenu*>())
        for (QAction *action : menu->actions())
            if (!action->isSeparator() && !action->menu() && action->text() == text)
                action->setChecked(checked);
}


// R36S: CSV box in the status bar, right after the yellow/green/red connection box.
//   recording -> green "Logging CSV"   armed (Log to file on, Logging off) -> grey "CSV ready"   else hidden
void r36sShowCsvState(QMainWindow *win, bool armed, bool recording)
{
    if (!win)
        return;
    QStatusBar *bar = win->statusBar();
    QLabel *label = bar->findChild<QLabel*>("r36sCsvLabel");
    if (!label)
    {
        label = new QLabel(bar);
        label->setObjectName("r36sCsvLabel");
        label->setMargin(5);
        bar->insertWidget(1, label);   // 0 = connection box
    }
    label->setProperty("r36s_state", recording ? 2 : (armed ? 1 : 0));
    if (recording)
    {
        label->setText("Logging CSV");
        label->setStyleSheet("QLabel { background-color : green; color : white; }");
        label->show();
    }
    else if (armed)
    {
        label->setText("CSV ready");
        label->setStyleSheet("QLabel { background-color : grey; color : white; }");
        label->show();
    }
    else
        label->hide();
}

// R36S: true while a ROM read/write runs (set in MainWindow::start_ecu_operations)
bool r36sEcuBusy = false;

// R36S: called first in menu_action_triggered. Returns true when the action must be ignored:
//  - Logging, Log to file, Connect and Disconnect do nothing while a ROM read/write runs
bool r36sGuardAction(QMainWindow *win, QMenuBar *bar, const QString &action, bool loggingState, bool writeCsv)
{
    if (r36sEcuBusy && (action == "toggle_realtime" || action == "log_to_file" ||
                        action == "connect_to_ecu" || action == "disconnect_from_ecu"))
    {
        // undo the tick the key/click just changed
        if (action == "toggle_realtime") r36sSetMenuChecked(bar, "Logging", loggingState);
        if (action == "log_to_file")     r36sSetMenuChecked(bar, "Log to file", writeCsv);
        return true;
    }
    // R36S: (2026-12-11) Start while the CSV records now stops everything, CSV saved, so the
    // old "Stop CSV first (FN+Start)" rule is gone. See menu_action_triggered.
    Q_UNUSED(win);
    return false;
}


// Raw ECU bytes -> number, using RomRaider storagetype/endian (extended params are often float)
static double r36sRawValue(const QByteArray &data, int offset, int length, const QString &storagetype, const QString &endian)
{
    uint32_t raw = 0;
    bool little = (endian == "little");
    for (int k = 0; k < length && k < 4; k++)
    {
        uint8_t byte = (uint8_t)data.at(offset + (little ? (length - 1 - k) : k));
        raw = (raw << 8) | byte;
    }
    if (storagetype == "float" && length == 4)
    {
        float f;
        memcpy(&f, &raw, sizeof(f));
        return f;
    }
    if (storagetype == "int8")  return (int8_t)raw;
    if (storagetype == "int16") return (int16_t)raw;
    if (storagetype == "int32") return (int32_t)raw;
    return raw;
}
// ===== end R36S logging fixes =====


// ===== R36S: choose display / log / switch values on the device =====
#include <QDialog>
#include <QTabWidget>
#include <QComboBox>
#include <QListWidget>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QMessageBox>

#include <QDoubleSpinBox>
#include <QHBoxLayout>
#include <QGuiApplication>
#include <memory>

// ===== R36S: number box - D-pad friendly number control =====
// Up / Down change the digit left of the cursor ("I"); Left / Right pick the digit.
//   7000 with the cursor after the 7 steps by 1000, after the first 0 by 100 ...
// Right at the end adds a decimal place, Left at the end drops a trailing 0 decimal.
// When the box gets focus the cursor goes to a handy digit (rpm 7000 -> hundreds, 14.7 -> ones, 0.5 -> tenths).
// Any number can still be typed on the PC.
#include <QKeyEvent>
#include <QLineEdit>
class R36SNumberBox : public QDoubleSpinBox
{
public:
    explicit R36SNumberBox(QWidget *parent = nullptr) : QDoubleSpinBox(parent)
    {
        setDecimals(R36S_NUM_MAX_PLACES);
        setRange(-99999, 999999);
        setKeyboardTracking(false);
        setToolTip("Up / Down: change the digit left of the cursor\n"
                   "Left / Right: pick the digit   Right at the end: one more decimal");
    }
    // Show v with just the decimals it needs (0.0581 -> 4, 7000 -> 0)
    void setNumber(double v)
    {
        places = 0;
        while (places < R36S_NUM_MAX_PLACES &&
               qAbs(v * std::pow(10.0, places) - std::round(v * std::pow(10.0, places))) > 1e-6)
            places++;
        setValue(v);
        lineEdit()->setText(textFromValue(value()));
    }
    int places = 0;   // decimals shown
 
protected:
    static const int R36S_NUM_MAX_PLACES = 6;
 
    QString textFromValue(double v) const override
    {
        return QString::number(v, 'f', places);
    }
    double valueFromText(const QString &text) const override
    {
        return text.trimmed().toDouble();
    }
    QValidator::State validate(QString &text, int &) const override
    {
        static const QRegularExpression ok("^-?\\d*\\.?\\d*$");
        QString t = text.trimmed();
        if (!ok.match(t).hasMatch())
            return QValidator::Invalid;
        bool good = false;
        double v = t.toDouble(&good);
        if (!good)
            return QValidator::Intermediate;
        return (v < minimum() || v > maximum()) ? QValidator::Intermediate : QValidator::Acceptable;
    }
 
    // Power of ten of the digit left of the cursor (cursor after '.', or at the start: the digit next to it)
    int cursorPower() const
    {
        QString t = lineEdit()->text();
        int dot = t.indexOf('.');
        if (dot < 0) dot = t.size();
        int c = lineEdit()->hasSelectedText() ? lineEdit()->selectionStart() + lineEdit()->selectedText().size()
                                              : lineEdit()->cursorPosition();
        int i = c - 1;
        if (i >= 0 && i < t.size() && t.at(i) == '.') i--;
        if (i < 0 || i >= t.size() || !t.at(i).isDigit())
        {
            i = 0;
            while (i < t.size() && !t.at(i).isDigit()) i++;   // past a '-'
        }
        return i < dot ? dot - 1 - i : -(i - dot);
    }
    // Put the cursor just right of the digit with this power of ten
    void putCursor(int power)
    {
        QString t = lineEdit()->text();
        int dot = t.indexOf('.');
        if (dot < 0) dot = t.size();
        int first = (t.startsWith('-') ? 1 : 0);
        int i = power >= 0 ? dot - 1 - power : dot - power;
        i = qBound(first, i, t.size() - 1);
        lineEdit()->deselect();
        lineEdit()->setCursorPosition(i + 1);
    }
 
    void stepBy(int steps) override
    {
        int p = cursorPower();
        double v = value() + steps * std::pow(10.0, p);
        if (p < 0 && -p > places) places = -p;
        setValue(qBound(minimum(), std::round(v * 1e6) / 1e6, maximum()));
        lineEdit()->setText(textFromValue(value()));
        putCursor(p);
    }
    StepEnabled stepEnabled() const override
    {
        return StepUpEnabled | StepDownEnabled;
    }
 
    void keyPressEvent(QKeyEvent *e) override
    {
        QString t = lineEdit()->text();
        bool atEnd = lineEdit()->cursorPosition() >= t.size() && !lineEdit()->hasSelectedText();
        if (e->key() == Qt::Key_Right && atEnd && places < R36S_NUM_MAX_PLACES)
        {
            places++;
            lineEdit()->setText(textFromValue(value()));
            lineEdit()->setCursorPosition(lineEdit()->text().size());
            return;
        }
        if (e->key() == Qt::Key_Left && atEnd && places > 0 && t.endsWith('0'))
        {
            places--;
            lineEdit()->setText(textFromValue(value()));
            lineEdit()->setCursorPosition(lineEdit()->text().size());
            return;
        }
        QDoubleSpinBox::keyPressEvent(e);
        // never stop just after the '.', so every Left / Right press picks another digit
        if (e->key() == Qt::Key_Left || e->key() == Qt::Key_Right)
        {
            QString n = lineEdit()->text();
            int c = lineEdit()->cursorPosition();
            if (!lineEdit()->hasSelectedText() && c > 0 && n.at(c - 1) == '.')
                lineEdit()->setCursorPosition(e->key() == Qt::Key_Right ? qMin(c + 1, n.size()) : c - 1);
        }
    }
    void focusInEvent(QFocusEvent *e) override
    {
        QDoubleSpinBox::focusInEvent(e);
        // a handy digit: thousands step by 100, hundreds by 10, tens by 1, small numbers by their last digit
        double a = qAbs(value());
        int p = a >= 1000 ? 2 : a >= 100 ? 1 : a >= 10 ? 0 : -places;
        QTimer::singleShot(0, this, [this, p]() { putCursor(p); });
    }
    void fixup(QString &) const override {}
};
// ===== end R36S number box =====

static const int R36S_MATH_ROWS = 6;   // simple math channels on the Math tab


// R36S: a dropdown sized for a few characters, not its longest name, so rows fit the screen
// (the open list still shows the full names)
static void r36sNarrowCombo(QComboBox *cb, int chars)
{
    cb->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    cb->setMinimumContentsLength(chars);
}

// Rewrite the display/log/switch/warn/math lines of log_setup.txt; comments and other lines stay
static void r36sSaveLogSetup(const QStringList &display, const QStringList &logged, const QStringList &switches,
                             const QStringList &warns, const QStringList &maths)
{
    QString path = QDir(R36S_FILES_DIR).filePath("log_setup.txt");
    QStringList kept;
    QFile in(path);
    if (in.open(QFile::ReadOnly | QFile::Text))
    {
        QTextStream ts(&in);
        while (!ts.atEnd())
        {
            QString line = ts.readLine();
            QString t = line.trimmed();
            int eq = t.indexOf('=');
            QString kind = eq > 0 ? t.left(eq).trimmed().toLower() : QString();
            if (!t.startsWith('#') && (kind == "display" || kind == "log" || kind == "switch" ||
                                       kind == "warn" || kind == "math"))
                continue;
            kept.append(line);
        }
        in.close();
    }
    while (!kept.isEmpty() && kept.last().trimmed().isEmpty())
        kept.removeLast();
    QFile out(path);
    if (!out.open(QFile::WriteOnly | QFile::Text))
        return;
    QTextStream os(&out);
    for (const QString &l : kept) os << l << "\n";
    os << "\n";
    r36sFormulaSave(maths);   // R36S: math channels go to log_setups/<ECU ID>_Formula.txt
    for (const QString &n : display)  os << "display = " << n << "\n";
    for (const QString &n : logged)   os << "log = " << n << "\n";
    for (const QString &n : switches) os << "switch = " << n << "\n";
    for (const QString &n : warns)    os << "warn = " << n << "\n";
}

// ===== R36S: other lines of log_setup.txt (CSV viewer quick views, hidden values) =====
// The text after "kind =" of each such line, in file order
static QStringList r36sSetupLinesOf(const QString &kind)
{
    QStringList out;
    QFile f(QDir(R36S_FILES_DIR).filePath("log_setup.txt"));
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text))
        return out;
    while (!f.atEnd())
    {
        QString line = QString::fromUtf8(f.readLine()).trimmed();
        if (!line.startsWith('#') && line.contains('=') && line.section('=', 0, 0).trimmed().toLower() == kind)
            out << line.section('=', 1).trimmed();
    }
    return out;
}
 
// Put these "kind =" lines (under their note line) at the end of log_setup.txt, in place of the old ones
static bool r36sSetupLinesReplace(const QString &kind, const QStringList &values, const QString &note)
{
    QString path = QDir(R36S_FILES_DIR).filePath("log_setup.txt");
    QStringList kept;
    QFile f(path);
    if (f.open(QIODevice::ReadOnly | QIODevice::Text))
    {
        while (!f.atEnd())
        {
            QString raw = QString::fromUtf8(f.readLine());
            while (raw.endsWith('\n') || raw.endsWith('\r'))
                raw.chop(1);
            QString t = raw.trimmed();
            if (t == note)
                continue;
            if (!t.startsWith('#') && t.contains('=') && t.section('=', 0, 0).trimmed().toLower() == kind)
                continue;
            kept << raw;
        }
        f.close();
    }
    while (!kept.isEmpty() && kept.last().trimmed().isEmpty())
        kept.removeLast();
    if (!values.isEmpty())
    {
        kept << "" << note;
        for (const QString &v : values)
            kept << kind + " = " + v;
    }
    if (!f.open(QIODevice::WriteOnly | QIODevice::Text | QIODevice::Truncate))
        return false;
    QTextStream os(&f);
    for (const QString &l : kept)
        os << l << "\n";
    return true;
}
static const QString R36S_VIEW_NOTE = "# CSV viewer quick views (Edit > Quick views..., FN+Y)";
static const QString R36S_HIDE_NOTE = "# CSV viewer: values hidden from the list (Edit > View values)";
// ===== end R36S other lines of log_setup.txt =====
// R36S: the CSV viewer's quick view on screen (defined with the viewer, further down):
// saved before Save setup / Open setup, and shown again as the opened setup has it.
static void r36sCsvViewSaveNow();
static void r36sCsvViewsReloaded();

// ===== R36S: save / open log setups (FastECU-Files/log_setups) =====
// A setup holds the display / log / switch / warn / math lines of log_setup.txt.
// Name: [LoggingID]_[Purpose]_[NN].txt, NN = next free number for that ID and purpose.
// Save can replace an existing one (default: the one last opened or saved). Delete moves the
// file to log_setups/deleted, so a wrong delete can be undone on the PC.
#include <QDateTime>
#include <QPushButton>
#include <QVBoxLayout>
#include <QKeyEvent>
#include <QShortcut>
#include <algorithm>
 
static const QStringList R36S_SETUP_PURPOSES = {
    "Tuning", "Driving", "Cruise", "WOT pulls", "Boost", "Fuel-Flex", "Knock", "Idle", "Cold start", "Testing" };
 
static QString r36sLastSetup;   // file name last opened or saved (while FastECU runs)
 
static QString r36sSetupsDir()
{
    QDir(R36S_FILES_DIR).mkpath("log_setups");
    return QDir(R36S_FILES_DIR).filePath("log_setups");
}
 
// "WOT pulls" -> "WOT-pulls" in the file name (no spaces)
static QString r36sSetupFileBase(const QString &id, const QString &purpose)
{
    QString p = purpose;
    p.replace(' ', '-');
    return (id.isEmpty() ? QString("NoID") : id) + "_" + p + "_";
}
 
// Existing files for this ID and purpose, oldest number first
static QStringList r36sSetupFilesFor(const QString &id, const QString &purpose)
{
    QString base = r36sSetupFileBase(id, purpose);
    QStringList out;
    for (const QString &f : QDir(r36sSetupsDir()).entryList(QStringList() << base + "*.txt", QDir::Files, QDir::Name))
    {
        bool ok = false;
        f.mid(base.length()).chopped(4).toInt(&ok);
        if (ok) out << f;
    }
    return out;
}
 
static QString r36sNextSetupName(const QString &id, const QString &purpose)
{
    QString base = r36sSetupFileBase(id, purpose);
    int maxN = 0;
    for (const QString &f : r36sSetupFilesFor(id, purpose))
        maxN = qMax(maxN, f.mid(base.length()).chopped(4).toInt());
    // numbers in log_setups/deleted are not used again, so a deleted copy is never overwritten
    for (const QString &f : QDir(QDir(r36sSetupsDir()).filePath("deleted")).entryList(QStringList() << base + "*.txt", QDir::Files))
        maxN = qMax(maxN, f.mid(base.length()).chopped(4).toInt());
    return base + QString("%1").arg(maxN + 1, 2, 10, QLatin1Char('0')) + ".txt";
}
 
// Lines of one setup file: kind = value (display / log / switch / warn / math), plus the saved time
struct R36SSetupFile { QList<QPair<QString, QString> > lines; QString saved, id; int values = 0; };
 
static R36SSetupFile r36sReadSetupFile(const QString &path)
{
    R36SSetupFile s;
    QFile f(path);
    if (!f.open(QFile::ReadOnly | QFile::Text))
        return s;
    QTextStream in(&f);
    while (!in.atEnd())
    {
        QString t = in.readLine().trimmed();
        if (t.startsWith("# saved "))
        {
            QStringList w = t.mid(8).split("  ECU ID ");
            s.saved = w.value(0).trimmed();
            s.id = w.value(1).trimmed();
            continue;
        }
        if (t.isEmpty() || t.startsWith('#'))
            continue;
        int eq = t.indexOf('=');
        if (eq < 0)
            continue;
        QString kind = t.left(eq).trimmed().toLower();
        QString val = t.mid(eq + 1).trimmed();
        if (!val.isEmpty() && (kind == "display" || kind == "log" || kind == "switch" || kind == "warn" || kind == "math"))
        {
            s.lines.append(qMakePair(kind, val));
            if (kind == "display" || kind == "log" || kind == "switch")
                s.values++;
        }
    }
    return s;
}
 
static bool r36sWriteSetupFile(const QString &path, const QString &id, const QStringList &display, const QStringList &logged,
                               const QStringList &switches, const QStringList &warns, const QStringList &maths)
{
    QFile out(path);
    if (!out.open(QFile::WriteOnly | QFile::Text))
        return false;
    QTextStream os(&out);
    os << "# FastECU log setup " << QFileInfo(path).completeBaseName() << "\n";
    os << "# saved " << QDateTime::currentDateTime().toString("yyyy-MM-dd HH:mm") << "  ECU ID " << id << "\n";
    os << "# Open it from View > Logger Setup... > Open setup... (any ECU ID; values this ECU does not have are listed before it loads)\n\n";
    Q_UNUSED(maths);   // R36S: math channels are in log_setups/<ECU ID>_Formula.txt, not in setups
    for (const QString &n : display)  os << "display = " << n << "\n";
    for (const QString &n : logged)   os << "log = " << n << "\n";
    for (const QString &n : switches) os << "switch = " << n << "\n";
    for (const QString &n : warns)    os << "warn = " << n << "\n";
    // R36S: the CSV viewer's quick views and hidden values go with the setup
    for (const QString &v : r36sSetupLinesOf("view"))     os << "view = " << v << "\n";
    for (const QString &v : r36sSetupLinesOf("csv_hide")) os << "csv_hide = " << v << "\n";
    return true;
}
 
// Y / B question for the R36S (Yes = Y / Enter, No = B / Esc)
static bool r36sAskYesNo(QWidget *parent, const QString &title, const QString &text)
{
    // Yes is the default so Y (Enter) answers yes; B (Esc) is no
    return QMessageBox::question(parent, title, text + "\n\nY (Enter): yes     B (Esc): no",
                                 QMessageBox::Yes | QMessageBox::No, QMessageBox::Yes) == QMessageBox::Yes;
}
 
// Save: pick a purpose and New / Replace (Up / Down, Tab or Left / Right to move between them).
// Returns the full path, or "" when cancelled.
static QString r36sAskSetupName(QWidget *parent, const QString &id)
{
    QDialog d(parent);
    d.setWindowTitle("Save log setup");
    QVBoxLayout *lay = new QVBoxLayout(&d);
    lay->addWidget(new QLabel("Purpose:"));
    QComboBox *purpose = new QComboBox(&d);
    purpose->addItems(R36S_SETUP_PURPOSES);
    lay->addWidget(purpose);
    lay->addWidget(new QLabel("Save as:"));
    QComboBox *target = new QComboBox(&d);
    lay->addWidget(target);
    lay->addWidget(new QLabel("Up / Down: change     Left / Right: other choice\n"
                              "Y (Enter): save     B (Esc): cancel"));
 
    // Start on the purpose of the setup last opened or saved, if it was this ECU's
    for (int i = 0; i < R36S_SETUP_PURPOSES.length(); i++)
        if (!r36sLastSetup.isEmpty() && r36sLastSetup.startsWith(r36sSetupFileBase(id, R36S_SETUP_PURPOSES.at(i))))
            purpose->setCurrentIndex(i);
 
    auto fill = [&]() {
        target->clear();
        int pick = -1;
        for (const QString &f : r36sSetupFilesFor(id, purpose->currentText()))
        {
            R36SSetupFile s = r36sReadSetupFile(QDir(r36sSetupsDir()).filePath(f));
            target->addItem("Replace " + f.chopped(4) + "   (" + s.saved + ", " + QString::number(s.values) + " values)", f);
            if (f == r36sLastSetup)
                pick = target->count() - 1;
        }
        QString next = r36sNextSetupName(id, purpose->currentText());
        target->addItem("New " + next.chopped(4), next);
        target->setCurrentIndex(pick >= 0 ? pick : target->count() - 1);   // last one used, else New
    };
    QObject::connect(purpose, QOverload<int>::of(&QComboBox::currentIndexChanged), &d, [fill](int) { fill(); });
    fill();
 
    // Left / Right moves between the two choices (Up / Down changes the one you are on)
    struct Hop : QObject {
        QWidget *a, *b;
        Hop(QWidget *a, QWidget *b, QObject *p) : QObject(p), a(a), b(b) {}
        bool eventFilter(QObject *o, QEvent *e) override {
            if (e->type() == QEvent::KeyPress) {
                int k = static_cast<QKeyEvent*>(e)->key();
                if (k == Qt::Key_Left || k == Qt::Key_Right) { (o == a ? b : a)->setFocus(); return true; }
            }
            return false;
        }
    };
    Hop *hop = new Hop(purpose, target, &d);
    purpose->installEventFilter(hop);
    target->installEventFilter(hop);
 
    QDialogButtonBox *bb = new QDialogButtonBox(QDialogButtonBox::Save | QDialogButtonBox::Cancel);
    QObject::connect(bb, &QDialogButtonBox::accepted, &d, &QDialog::accept);
    QObject::connect(bb, &QDialogButtonBox::rejected, &d, &QDialog::reject);
    lay->addWidget(bb);
    target->setFocus();
    while (true)
    {
        if (d.exec() != QDialog::Accepted)
            return QString();
        QString f = target->currentData().toString();
        if (!target->currentText().startsWith("Replace ") ||
            r36sAskYesNo(&d, "Save log setup", "Replace " + f.chopped(4) + " with what is in the window now?"))
            return QDir(r36sSetupsDir()).filePath(f);
    }
}
 
// Open: list of saved setups, this ECU ID first, newest first. Y / Enter / double-click opens.
// X (right click) or Delete: move the highlighted one to log_setups/deleted.
static QString r36sAskSetupFile(QWidget *parent, const QString &id)
{
    QDialog d(parent);
    d.setWindowTitle("Open log setup");
    QVBoxLayout *lay = new QVBoxLayout(&d);
    QListWidget *list = new QListWidget(&d);
    lay->addWidget(list);
    lay->addWidget(new QLabel("Y (Enter): open     X (right-click, Delete key): delete     B (Esc): cancel"));
 
    auto fill = [&]() {
        struct Entry { QString file, saved; int values; bool mine; };
        QList<Entry> entries;
        for (const QString &f : QDir(r36sSetupsDir()).entryList(QStringList() << "*.txt", QDir::Files))
        {
            R36SSetupFile s = r36sReadSetupFile(QDir(r36sSetupsDir()).filePath(f));
            entries << Entry{ f, s.saved, s.values, !id.isEmpty() && f.startsWith(id + "_") };
        }
        std::sort(entries.begin(), entries.end(), [](const Entry &a, const Entry &b) {
            if (a.mine != b.mine) return a.mine;
            return a.saved > b.saved;
        });
        int row = qMax(0, list->currentRow());
        list->clear();
        for (const Entry &e : entries)
        {
            QListWidgetItem *it = new QListWidgetItem(e.file.chopped(4) + "    " + e.saved +
                                                      "    (" + QString::number(e.values) + " values)", list);
            it->setData(Qt::UserRole, e.file);
        }
        list->setCurrentRow(qMin(row, list->count() - 1));
    };
    fill();
    if (list->count() == 0)
    {
        QMessageBox::information(parent, "Open log setup", "No saved setups yet.\nUse Save setup... first.");
        return QString();
    }
 
    auto removeCurrent = [&]() {
        QListWidgetItem *it = list->currentItem();
        if (!it)
            return;
        QString f = it->data(Qt::UserRole).toString();
        if (!r36sAskYesNo(&d, "Delete log setup", "Delete " + f.chopped(4) + "?\n(It is moved to log_setups/deleted.)"))
            return;
        QDir dir(r36sSetupsDir());
        dir.mkpath("deleted");
        QString to = dir.filePath("deleted/" + f);
        QFile::remove(to);                         // an older deleted copy with the same name
        if (!QFile::rename(dir.filePath(f), to))
        {
            QMessageBox::warning(&d, "Delete log setup", "Could not move " + f);
            return;
        }
        if (r36sLastSetup == f)
            r36sLastSetup.clear();
        fill();
        if (list->count() == 0)
            d.reject();
    };
    // X on the R36S is a right click; Delete on the PC keyboard
    list->setContextMenuPolicy(Qt::CustomContextMenu);
    QObject::connect(list, &QListWidget::customContextMenuRequested, &d, [&](const QPoint &pos) {
        if (QListWidgetItem *it = list->itemAt(pos)) list->setCurrentItem(it);
        removeCurrent();
    });
    QShortcut *del = new QShortcut(QKeySequence(Qt::Key_Delete), list);
    QObject::connect(del, &QShortcut::activated, &d, [&]() { removeCurrent(); });
 
    QDialogButtonBox *bb = new QDialogButtonBox(QDialogButtonBox::Open | QDialogButtonBox::Cancel);
    QObject::connect(bb, &QDialogButtonBox::accepted, &d, &QDialog::accept);
    QObject::connect(bb, &QDialogButtonBox::rejected, &d, &QDialog::reject);
    QObject::connect(list, &QListWidget::itemActivated, &d, [&d](QListWidgetItem *) { d.accept(); });
    lay->addWidget(bb);
    d.resize(qMin(560, parent ? parent->width() : 560), 300);
    list->setFocus();
    if (d.exec() != QDialog::Accepted || !list->currentItem())
        return QString();
    return QDir(r36sSetupsDir()).filePath(list->currentItem()->data(Qt::UserRole).toString());
}
 
// Check a setup against this ECU, ask if something is missing, then write it into log_setup.txt.
// Returns true when it was loaded (the caller applies it).
static bool r36sLoadSetupFile(QWidget *parent, FileActions::LogValuesStructure *lv, const QString &protocol, const QString &path)
{
    R36SSetupFile s = r36sReadSetupFile(path);
    QStringList display, logged, switches, warns, maths, mathNames, missing;
    for (const QPair<QString, QString> &l : s.lines)
        if (l.first == "math")
        {
            maths << l.second;
            mathNames << l.second.section('|', 0, 0).trimmed().toLower();
        }
    int total = 0;
    for (const QPair<QString, QString> &l : s.lines)
    {
        const QString &k = l.first, &v = l.second;
        if (k == "display" || k == "log")
        {
            total++;
            if (r36sFindValue(lv, protocol, v) < 0 && !mathNames.contains(v.toLower()))
                missing << v;
            (k == "display" ? display : logged) << v;
        }
        else if (k == "switch")
        {
            total++;
            if (r36sFindSwitch(lv, protocol, v) < 0)
                missing << v;
            switches << v;
        }
        else if (k == "warn")
            warns << v;
    }
    if (total == 0)
    {
        QMessageBox::information(parent, "Open log setup", QFileInfo(path).fileName() + " has no values in it.");
        return false;
    }
    if (!missing.isEmpty())
    {
        QMessageBox box(parent);
        box.setWindowTitle("Open log setup");
        box.setText(QString("Found %1 of %2 values on this ECU.\nNot on this ECU (left out):\n  ")
                    .arg(total - missing.length()).arg(total) + missing.mid(0, 8).join("\n  ") +
                    (missing.length() > 8 ? QString("\n  ... and %1 more").arg(missing.length() - 8) : QString()));
        QPushButton *load = box.addButton("Load anyway", QMessageBox::AcceptRole);
        box.addButton(QMessageBox::Cancel);
        box.setDefaultButton(load);
        box.exec();
        if (box.clickedButton() != load)
            return false;
    }
        r36sFormulaMerge(maths);   // R36S: an older setup's math lines join this ECU's Formula file
    r36sSaveLogSetup(display, logged, switches, warns, r36sFormulaLines());   // other lines in log_setup.txt (ports etc.) stay
    // R36S: the setup's CSV viewer quick views / hidden values (setups saved before they existed keep the current ones)
    QStringList views, hides;
    for (const QPair<QString, QString> &l : s.lines)
    {
        if (l.first == "view") views << l.second;
        else if (l.first == "csv_hide") hides << l.second;
    }
    if (!views.isEmpty())
        r36sSetupLinesReplace("view", views, R36S_VIEW_NOTE);
    if (!hides.isEmpty())
        r36sSetupLinesReplace("csv_hide", hides, R36S_HIDE_NOTE);  
    r36sLastSetup = QFileInfo(path).fileName();
    return true;
}
// ===== end R36S save / open log setups =====

// ===== R36S: External tab - Arduino / wideband on USB, and the device on the Tactrix AUX =====
// Writes the same log_setup.txt lines you can type by hand:
//   arduino_port = auto | /dev/...   (Arduino on USB)     arduino_port = jack + jack_baud = 115200 (Arduino on AUX)
//   aem = auto | /dev/...            (AEM on USB, PC)     aem = jack (AEM on AUX)
//   lm2 = auto | /dev/...            (Innovate on USB, PC) lm2 = jack (Innovate on AUX)
struct R36SExternal
{
    QString jack = "off";                        // Tactrix AUX: off | arduino | aem | lm2
    QString usbDev = "off";                      // USB: off | arduino | aem | lm2
    QString usbPort = "auto";                    // auto or a port such as /dev/ttyUSB0
};
 
static R36SExternal r36sReadExternal()
{
    R36SExternal e;
    QString port, lm2, aem;
    bool ecf1 = false;                           // R36S: ecf1 = on (the Innovate device is an ECF-1)
    QFile f(QDir(R36S_FILES_DIR).filePath("log_setup.txt"));
    if (f.open(QFile::ReadOnly | QFile::Text))
    {
        QTextStream in(&f);
        while (!in.atEnd())
        {
            QString t = in.readLine().trimmed();
            if (t.startsWith('#')) continue;
            int eq = t.indexOf('=');
            if (eq < 0) continue;
            QString kind = t.left(eq).trimmed().toLower(), val = t.mid(eq + 1).trimmed();
            if (kind == "arduino_port") port = val;
            else if (kind == "lm2") lm2 = val;
            else if (kind == "aem") aem = val;
            else if (kind == "ecf1") ecf1 = (val.toLower() == "on" || val.toLower() == "yes" || val == "1");
        }
    }
    // Tactrix AUX: same order r36sArduinoUpdate() checks them in
    if (port.toLower() == "jack") e.jack = "arduino";
    else if (lm2.toLower() == "jack") e.jack = "lm2";
    else if (aem.toLower() == "jack") e.jack = "aem";
    // USB: Arduino first, then AEM, then Innovate (one USB device in this tab)
    if (!port.isEmpty() && port.toLower() != "jack") { e.usbDev = "arduino"; e.usbPort = port; }
    else if (!aem.isEmpty() && aem.toLower() != "jack") { e.usbDev = "aem"; e.usbPort = aem; }
    else if (!lm2.isEmpty() && lm2.toLower() != "jack") { e.usbDev = "lm2"; e.usbPort = lm2; }
    if (ecf1)                                    // the Innovate device is an ECF-1
    {
        if (e.jack == "lm2") e.jack = "ecf1";
        if (e.usbDev == "lm2") e.usbDev = "ecf1";
    }
    return e;
}
 
static void r36sSaveExternal(const R36SExternal &e)
{
    QString path = QDir(R36S_FILES_DIR).filePath("log_setup.txt");
    QStringList kept;
    QFile in(path);
    if (in.open(QFile::ReadOnly | QFile::Text))
    {
        QTextStream ts(&in);
        while (!ts.atEnd())
        {
            QString line = ts.readLine();
            QString t = line.trimmed();
            int eq = t.indexOf('=');
            QString kind = eq > 0 ? t.left(eq).trimmed().toLower() : QString();
            if (t.startsWith("# External tab"))
                continue;
            if (!t.startsWith('#') && (kind == "arduino_port" || kind == "lm2" || kind == "aem" || kind == "jack_baud" || kind == "ecf1"))
                continue;
            kept.append(line);
        }
        in.close();
    }
    QStringList dev;
    if (e.jack == "arduino") dev << "arduino_port = jack" << "jack_baud = 115200";
    else if (e.jack == "lm2") dev << "lm2 = jack";
    else if (e.jack == "aem") dev << "aem = jack";
    else if (e.jack == "ecf1") dev << "lm2 = jack" << "ecf1 = on";
    QString port = e.usbPort.isEmpty() ? QString("auto") : e.usbPort;
    auto family = [](const QString &d) { return d == "ecf1" ? QString("lm2") : d; };   // ECF-1 is an Innovate (lm2) too
    if (family(e.usbDev) != family(e.jack))      // the same device can't be on both
    {
        if (e.usbDev == "arduino") dev << "arduino_port = " + port;
        else if (e.usbDev == "aem") dev << "aem = " + port;
        else if (e.usbDev == "lm2") dev << "lm2 = " + port;
        else if (e.usbDev == "ecf1") dev << "lm2 = " + port << "ecf1 = on";
    }
    // Device lines go above the value lines (display / log / ...), so the file stays easy to read
    int at = kept.length();
    for (int i = 0; i < kept.length(); i++)
    {
        QString t = kept.at(i).trimmed();
        int eq = t.indexOf('=');
        QString kind = eq > 0 ? t.left(eq).trimmed().toLower() : QString();
        if (!t.startsWith('#') && (kind == "math" || kind == "display" || kind == "log" || kind == "switch" || kind == "warn"))
        { at = i; break; }
    }
    QStringList block;
    block << "# External tab (Logger Setup): device on USB / device on the Tactrix AUX (2.5 mm)";
    block << dev;
    if (at > 0 && !kept.at(at - 1).trimmed().isEmpty()) block.prepend("");
    block << "";
    for (int i = block.length() - 1; i >= 0; i--)
        kept.insert(at, block.at(i));
    for (int i = kept.length() - 1; i > 0; i--)   // no double blank lines after repeated saves
        if (kept.at(i).trimmed().isEmpty() && kept.at(i - 1).trimmed().isEmpty())
            kept.removeAt(i);
    while (!kept.isEmpty() && kept.first().trimmed().isEmpty())
        kept.removeFirst();
    while (!kept.isEmpty() && kept.last().trimmed().isEmpty())
        kept.removeLast();
    QFile out(path);
    if (!out.open(QFile::WriteOnly | QFile::Text))
        return;
    QTextStream os(&out);
    for (const QString &l : kept) os << l << "\n";
}
// ===== end R36S External tab helpers =====

// R36S: Logger Setup > Math > Formula... uses the CSV viewer's math builder (r36sMathEdit, further down)
#include <QShortcut>
static bool r36sMathEdit(QWidget *parent, QString &line, const QStringList &names, const QStringList &taken,
                         const std::function<QString(const QString &, bool &)> &test);
 
// R36S: the [names] in a formula that are not in use (case ignored), as "[name]"
static QStringList r36sMathMissing(const QString &formula, const QStringList &use)
{
    QStringList missing;
    static const QRegularExpression nameRe("\\[([^\\]]*)\\]");
    QRegularExpressionMatchIterator it = nameRe.globalMatch(formula);
    while (it.hasNext())
    {
        QString n = it.next().captured(1).trimmed();
        if (!use.contains(n, Qt::CaseInsensitive))
            missing << "[" + n + "]";
    }
    return missing;
}
 
// Window to pick the 6 boxes (with warning limits), extra CSV values, switches and simple
// math channels. tab: 0 Display, 1 Log, 2 Switches, 3 Math.
// Returns true when OK was pressed (log_setup.txt saved and applied).
bool r36sLogSetupDialog(QWidget *parent, FileActions::LogValuesStructure *lv, const QString &protocol, const QString &ecuid, int tab)
{
    if (!lv)
        return false;
    if (!QDir(R36S_FILES_DIR).exists())
    {
        QMessageBox::information(parent, "Logger Setup", "FastECU-Files is not available.\nStart FastECU with the R36S launcher or run-fastecu-pc.sh.");
        return false;
    }

    // What this ECU (and the Arduino) supports, known after Connect to ECU. Math channels are added separately.
    QStringList names, ardNames, switchNames;   // ECU values, then Arduino values at the bottom
    for (int j = 0; j < lv->log_value_id.length(); j++)
        if (lv->log_value_protocol.at(j) == protocol && lv->log_value_enabled.at(j) == "1" &&
            !lv->log_value_address.at(j).isEmpty() && lv->log_value_ecu_byte_index.at(j) != "math" &&
            !names.contains(lv->log_value_name.at(j)) && !ardNames.contains(lv->log_value_name.at(j)))
        {
                        // R36S: LM-2 / AEM values are only offered while that device is picked (Tactrix AUX or USB)
            const QString &vid = lv->log_value_id.at(j);
            if ((vid.startsWith("LM2_") && r36sJackMode != R36S_JACK_LM2 && r36sWbDevice != 2) ||
                (vid.startsWith("AEM_") && r36sJackMode != R36S_JACK_AEM && r36sWbDevice != 1) ||
                (vid.startsWith("ECF_") && (!r36sEcf1 || (r36sJackMode != R36S_JACK_LM2 && r36sWbDevice != 2))))
                continue;
            if (lv->log_value_ecu_byte_index.at(j) == "ard")
                ardNames.append(lv->log_value_name.at(j));
            else
                names.append(lv->log_value_name.at(j));
        }
    for (int j = 0; j < lv->log_switch_id.length(); j++)
        if (lv->log_switch_protocol.at(j) == protocol && lv->log_switch_enabled.at(j) == "1" &&
            !switchNames.contains(lv->log_switch_name.at(j)))
            switchNames.append(lv->log_switch_name.at(j));
    if (names.isEmpty())
    {
        QMessageBox::information(parent, "Logger Setup", "Connect to the ECU first, so FastECU knows which values it supports.");
        return false;
    }
    names.sort(Qt::CaseInsensitive);
    ardNames.sort(Qt::CaseInsensitive);
    names += ardNames;                           // Arduino values listed after all ECU values
    switchNames.sort(Qt::CaseInsensitive);

    // Math channels from log_setup.txt: simple ones go in the Math tab rows, formulas are read-only
    QList<R36SMathChannel> simpleIn, formulas;
    for (const R36SMathChannel &m : r36sMathChannels)
    {
        if (m.simple && simpleIn.length() < R36S_MATH_ROWS)
            simpleIn << m;
        else
            formulas << m;
    }

    // Current selection, as names
    auto valueName = [lv, protocol](const QString &id) {
        for (int j = 0; j < lv->log_value_id.length(); j++)
            if (lv->log_value_id.at(j) == id && lv->log_value_protocol.at(j) == protocol) return lv->log_value_name.at(j);
        return QString();
    };
    auto switchName = [lv, protocol](const QString &id) {
        for (int j = 0; j < lv->log_switch_id.length(); j++)
            if (lv->log_switch_id.at(j) == id && lv->log_switch_protocol.at(j) == protocol) return lv->log_switch_name.at(j);
        return QString();
    };
    QStringList curDisplay, curLogged, curSwitches;
    for (const QString &id : r36sDisplayIds) curDisplay << valueName(id);
    for (const QString &id : lv->lower_panel_log_value_id)
        if (!r36sDisplayIds.contains(id) && !r36sMathInputIds.contains(id))   // math inputs are added by themselves
            curLogged << valueName(id);
    for (const QString &id : lv->lower_panel_switch_id) curSwitches << switchName(id);

    // Warnings, by value name: they follow the value if it moves to another box
    std::shared_ptr<QHash<QString, R36SWarn> > warnByName = std::make_shared<QHash<QString, R36SWarn> >();
    for (QHash<QString, R36SWarn>::const_iterator it = r36sWarnings.constBegin(); it != r36sWarnings.constEnd(); ++it)
    {
        QString n = valueName(it.key());
        if (!n.isEmpty())
            warnByName->insert(n, it.value());
    }

    QDialog dlg(parent);
    dlg.setWindowTitle("Logger Setup");
      // R36S: never wider/taller than the screen (640 x 480 on the R36S)
    QScreen *scr = (parent && parent->screen()) ? parent->screen() : QGuiApplication::primaryScreen();
    QRect avail = scr->availableGeometry();
    dlg.setMaximumSize(avail.size());
    dlg.resize(qMin(600, avail.width() - 10), qMin(420, avail.height() - 10));
    QVBoxLayout *mainLayout = new QVBoxLayout(&dlg);
    QTabWidget *tabs = new QTabWidget(&dlg);
    mainLayout->addWidget(tabs);

    // ---- Math: up to 6 rows of  [value] [+ - x /] [value] ----
    static const QChar MATH_OPS[4] = { '+', '-', '*', '/' };
    QWidget *mathTab = new QWidget;
    QVBoxLayout *mathLayout = new QVBoxLayout(mathTab);
    QGridLayout *mathGrid = new QGridLayout;
    mathGrid->setColumnStretch(1, 1);
    mathGrid->setColumnStretch(3, 1);
    QList<QComboBox*> mathA, mathOp, mathB;
    for (int r = 0; r < R36S_MATH_ROWS; r++)
    {
        QComboBox *a = new QComboBox, *op = new QComboBox, *b = new QComboBox;
        a->addItem("(off)"); a->addItems(names); a->setMaxVisibleItems(12);
        b->addItem("(off)"); b->addItems(names); b->setMaxVisibleItems(12);
        op->addItems({ "+", "-", "x", "/" });
        r36sNarrowCombo(a, 8); r36sNarrowCombo(b, 8); r36sNarrowCombo(op, 1);
        if (r < simpleIn.length())
        {
            const R36SMathChannel &m = simpleIn.at(r);
            if (a->findText(m.a) < 0) a->addItem(m.a);   // e.g. Arduino not connected: keep it anyway
            if (b->findText(m.b) < 0) b->addItem(m.b);
            a->setCurrentIndex(a->findText(m.a));
            b->setCurrentIndex(b->findText(m.b));
            for (int k = 0; k < 4; k++) if (MATH_OPS[k] == m.op) op->setCurrentIndex(k);
        }
        mathGrid->addWidget(new QLabel(QString::number(r + 1)), r, 0);
        mathGrid->addWidget(a, r, 1);
        mathGrid->addWidget(op, r, 2);
        mathGrid->addWidget(b, r, 3);
        mathA << a; mathOp << op; mathB << b;
    }
    mathLayout->addLayout(mathGrid);
    QLabel *mathNote = new QLabel("Pick two values and a sign. The result can be shown in a box or logged; "
                                  "both values are logged with it.");
    mathNote->setWordWrap(true);
    mathLayout->addWidget(mathNote);
    // R36S: formulas (any number of values, numbers, brackets). Formula... = the CSV viewer's math builder
    QHBoxLayout *formulaHead = new QHBoxLayout;
    QLabel *formulaTitle = new QLabel("Formulas (log_setups/" + r36sFormulaId(ecuid) + "_Formula.txt):");
    formulaTitle->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);   // a long ECU ID never widens the window
    formulaHead->addWidget(formulaTitle, 1);
    QPushButton *formulaNew = new QPushButton("Formula...");
    formulaNew->setAutoDefault(false);
    formulaHead->addWidget(formulaNew);
    mathLayout->addLayout(formulaHead);
    QListWidget *fl = new QListWidget;
    mathLayout->addWidget(fl, 1);
    QLabel *formulaKeys = new QLabel("On a formula: Y (Enter) = Edit, X (right-click / Delete) = Delete. Saved with OK.");
    formulaKeys->setWordWrap(true);
    mathLayout->addWidget(formulaKeys);
 
    // Names of the Math rows, and of all math channels, as they stand in the window right now
    auto mathRowNames = [mathA, mathOp, mathB]() {
        QStringList out;
        for (int r = 0; r < mathA.length(); r++)
            if (mathA.at(r)->currentIndex() > 0 && mathB.at(r)->currentIndex() > 0)
            {
                QString n = r36sMathAutoName(mathA.at(r)->currentText(), MATH_OPS[mathOp.at(r)->currentIndex()], mathB.at(r)->currentText());
                if (!out.contains(n)) out << n;
            }
        return out;
    };
    auto mathNames = [mathRowNames, &formulas]() {   // R36S: &formulas - Formula... changes the list
        QStringList out = mathRowNames();
        for (const R36SMathChannel &m : formulas)
            if (!out.contains(m.name)) out << m.name;
        return out;
    };
 
    // R36S: what formula i may use: ECU / Arduino values, the Math rows and the formulas above it
    // (the logger works them out in that order). taken = names it can't have.
    auto formulaUsable = [&](int i, QStringList &taken) {
        QStringList use = names + mathRowNames();
        taken = use;
        for (int k = 0; k < formulas.length(); k++)
        {
            if (k < i) use << formulas.at(k).name;
            if (k != i) taken << formulas.at(k).name;
        }
        return use;
    };
    // R36S: test line in the builder: live values while Logging, else a check of the signs and brackets
    auto formulaTester = [lv, protocol](const QStringList &use) {
        return [lv, protocol, use](const QString &f, bool &ok) -> QString {
            ok = false;
            QStringList missing = r36sMathMissing(f, use);
            if (!missing.isEmpty())
                return "Not found: " + missing.join(", ") + ". Pick it from Value (a formula can use the Math rows and the formulas above it).";
            bool live = false;
            std::function<double(const QString &, bool &)> liveValue = [lv, protocol](const QString &n, bool &g) {
                int j = r36sFindValue(lv, protocol, n);
                g = j >= 0 && j < lv->log_value.length();
                return g ? lv->log_value.at(j).toDouble(&g) : 0.0;   // "--" = no reading
            };
            double v = r36sEvalMath(f, liveValue, live);
            if (live)
            {
                ok = true;
                return "Now (live): " + QString::number(v, 'g', 6);
            }
            bool good = false;   // not logging: every value a different made-up number, so (A - B) is not 0
            std::function<double(const QString &, bool &)> madeUp = [use](const QString &n, bool &g) {
                g = true;
                int k = 0;
                while (k < use.size() && use.at(k).compare(n.trimmed(), Qt::CaseInsensitive) != 0) k++;
                return 2.0 + k;
            };
            r36sEvalMath(f, madeUp, good);
            if (!good)
                return "Can't work this out: check the brackets and signs.";
            ok = true;
            return "Looks right. The live result shows here while Logging.";
        };
    };
    auto fillFormulas = [&](int select) {
        fl->clear();
        for (int i = 0; i < formulas.length(); i++)
        {
            const R36SMathChannel &m = formulas.at(i);
            QStringList taken;
            bool found = r36sMathMissing(m.formula, formulaUsable(i, taken)).isEmpty();
            fl->addItem(m.name + " = " + m.formula + (m.unit.isEmpty() ? QString() : "   [" + m.unit + "]") +
                        (found ? QString() : QString("   (not found - shows --)")));
        }
        if (formulas.isEmpty())
            fl->addItem("(no formulas yet: press Formula...)");
        fl->setCurrentRow(qBound(0, select, fl->count() - 1));
    };
    fillFormulas(0);

    // ---- Display: one dropdown per box, plus its warning (off / < / >, limit) ----
    QWidget *displayTab = new QWidget;
    QFormLayout *form = new QFormLayout(displayTab);
    QList<QComboBox*> boxes, warnOps;
    QList<R36SNumberBox*> warnLimits;
    QStringList startMath = mathNames();
    for (int i = 0; i < R36S_MAX_DISPLAY; i++)
    {
        QComboBox *cb = new QComboBox;
        cb->addItem("(empty)");
        cb->addItems(names);
        cb->addItems(startMath);
        cb->setMaxVisibleItems(12);
        int k = i < curDisplay.length() ? cb->findText(curDisplay.at(i)) : -1;
        cb->setCurrentIndex(k > 0 ? k : 0);

        r36sNarrowCombo(cb, 10);
        QComboBox *op = new QComboBox;
        op->addItems({ "off", "<", ">" });
        r36sNarrowCombo(op, 3);
        op->setToolTip("Box turns red while the value is below (<) or above (>) the limit");
        R36SNumberBox *limit = new R36SNumberBox;   // R36S: Up/Down change the digit at the cursor
        limit->setFixedWidth(95);

        QWidget *row = new QWidget;
        QHBoxLayout *h = new QHBoxLayout(row);
        h->setContentsMargins(0, 0, 0, 0);
        h->addWidget(cb, 1);
        h->addWidget(op);
        h->addWidget(limit);
        form->addRow(QString("Box %1 (%2, row %3)").arg(i + 1).arg(i % 2 == 0 ? "left" : "right").arg(i / 2 + 1), row);
        boxes << cb; warnOps << op; warnLimits << limit;
    }
    tabs->addTab(displayTab, "Display");

    // Show the warning of the value now in box i
    auto loadWarn = [boxes, warnOps, warnLimits, warnByName](int i) {
        QComboBox *op = warnOps.at(i);
        R36SNumberBox *limit = warnLimits.at(i);
        QSignalBlocker b1(op), b2(limit);
        bool has = boxes.at(i)->currentIndex() > 0;
        QHash<QString, R36SWarn>::const_iterator w = warnByName->constFind(boxes.at(i)->currentText());
        if (has && w != warnByName->constEnd())
        {
            op->setCurrentIndex(w.value().op == '<' ? 1 : 2);
            limit->setNumber(w.value().limit);
        }
        else
            op->setCurrentIndex(0);
        op->setEnabled(has);
        limit->setEnabled(has && op->currentIndex() > 0);
    };
    // Keep the warning of the value in box i after op/limit changed
    auto storeWarn = [boxes, warnOps, warnLimits, warnByName](int i) {
        QString n = boxes.at(i)->currentText();
        warnLimits.at(i)->setEnabled(boxes.at(i)->currentIndex() > 0 && warnOps.at(i)->currentIndex() > 0);
        if (boxes.at(i)->currentIndex() <= 0)
            return;
        if (warnOps.at(i)->currentIndex() == 0)
            warnByName->remove(n);
        else
            warnByName->insert(n, R36SWarn{ warnOps.at(i)->currentIndex() == 1 ? QChar('<') : QChar('>'), warnLimits.at(i)->value() });
    };
    for (int i = 0; i < R36S_MAX_DISPLAY; i++)
    {
        loadWarn(i);
        QObject::connect(boxes.at(i), QOverload<int>::of(&QComboBox::currentIndexChanged), &dlg, [loadWarn, i](int) { loadWarn(i); });
        QObject::connect(warnOps.at(i), QOverload<int>::of(&QComboBox::currentIndexChanged), &dlg, [storeWarn, i](int) { storeWarn(i); });
        QObject::connect(warnLimits.at(i), QOverload<double>::of(&QDoubleSpinBox::valueChanged), &dlg, [storeWarn, i](double) { storeWarn(i); });
    }

    // Log / Switches: tap a row to select or unselect it (highlighted = on)
    auto makeList = [](const QStringList &items, const QStringList &selected) {
        QListWidget *list = new QListWidget;
        list->setSelectionMode(QAbstractItemView::MultiSelection);
        list->addItems(items);
        for (int r = 0; r < list->count(); r++)
            list->item(r)->setSelected(selected.contains(list->item(r)->text()));
        return list;
    };
    QListWidget *logList = makeList(names + startMath, curLogged);
    QListWidget *switchList = makeList(switchNames, curSwitches);
    tabs->addTab(logList, "Log to CSV");
    tabs->addTab(switchList, "Switches");
    tabs->addTab(mathTab, "Math");
        // ---- External: device on USB, and the device on the Tactrix AUX (2.5 mm) input ----
    const R36SExternal extStart = r36sReadExternal();
    QWidget *extTab = new QWidget;
    QVBoxLayout *extLayout = new QVBoxLayout(extTab);
    QFormLayout *extForm = new QFormLayout;
    QComboBox *usbCombo = new QComboBox;         // device on USB
    usbCombo->addItem("Off", "off");
    usbCombo->addItem("Arduino Nano (CSV, 115200)", "arduino");
    usbCombo->addItem("AEM UEGO (PC) (text, 9600)", "aem");
    usbCombo->addItem("Innovate LM-2 / MTX (PC) (MTS, 19200)", "lm2");
    usbCombo->addItem("Innovate ECF-1 (PC) (MTS, 19200)", "ecf1");
    usbCombo->setCurrentIndex(qMax(0, usbCombo->findData(extStart.usbDev)));
    QComboBox *usbPortCombo = new QComboBox;     // which USB port
    usbPortCombo->addItem("Auto (first USB serial)", "auto");
    for (const QSerialPortInfo &pi : QSerialPortInfo::availablePorts())
        if (usbPortCombo->findData(pi.systemLocation()) < 0)
            usbPortCombo->addItem(pi.systemLocation() +
                                  (pi.description().isEmpty() ? QString() : "  (" + pi.description() + ")"),
                                  pi.systemLocation());
    if (usbPortCombo->findData(extStart.usbPort) < 0)
        usbPortCombo->addItem(extStart.usbPort, extStart.usbPort);   // set by hand, not plugged in now
    usbPortCombo->setCurrentIndex(qMax(0, usbPortCombo->findData(extStart.usbPort)));
    r36sNarrowCombo(usbPortCombo, 20);
    QComboBox *jackCombo = new QComboBox;        // device on the Tactrix AUX
    jackCombo->addItem("Off", "off");
    jackCombo->addItem("Arduino Nano (CSV, 115200)", "arduino");
    jackCombo->addItem("AEM UEGO (text, 9600)", "aem");
    jackCombo->addItem("Innovate LM-2 / MTX (MTS, 19200)", "lm2");
    jackCombo->addItem("Innovate ECF-1 (MTS, 19200)", "ecf1");
    jackCombo->setCurrentIndex(qMax(0, jackCombo->findData(extStart.jack)));
    extForm->addRow("USB:", usbCombo);
    extForm->addRow("USB port:", usbPortCombo);
    extForm->addRow("Tactrix AUX (2.5 mm):", jackCombo);
    extLayout->addLayout(extForm);
    QLabel *extInfo = new QLabel;
    extInfo->setWordWrap(true);
    extLayout->addWidget(extInfo);
    QPushButton *extApply = new QPushButton("Apply (adds the device's values to the lists)");
    extLayout->addWidget(extApply);
    QLabel *extNote = new QLabel("One device on each. (PC) = PC only: the R36S has no driver for USB serial adapters "
                                 "(its Arduino on USB is read straight from the FTDI / CH340 chip). "
                                 "If Logging is on, turn it off and on to switch devices.");
    extNote->setWordWrap(true);
    extLayout->addWidget(extNote);
    extLayout->addStretch(1);
    auto devText = [](const QString &d, bool aux) -> QString {
        if (d == "arduino")
            return aux ? "Arduino Nano CSV through the AUX module (Tactrix channel 9 at 115200). Values: the Nano's columns (Arduino)."
                       : "Arduino Nano CSV on its USB cable or adapter at 115200. Values: the Nano's columns (Arduino).";
        if (d == "aem")
            return QString("AEM serial out at 9600, one value per line. ") +
                   (aux ? "Ring = AEM blue, sleeve = AEM black ground, tip not used. Meter blue to ground first: "
                          "negative or 0 V idle is OK, a steady +5 V is not. "
                        : "Through an RS-232 serial-to-USB adapter. ") +
                    "X-Series: set the gauge to lambda. Legacy 30-4110 sends AFR (lambda = AFR / 14.7). "
                   "Values: Wideband Lambda / AFR (AEM).";
        if (d == "lm2")
            return QString("Innovate MTS at 19200") + (aux ? " (Innovate serial cable to the Tactrix AUX). "
                                                           : " (Innovate serial cable through a serial-to-USB adapter). ") +
                   "Values: Wideband Lambda / AFR / Status (LM-2). Status 0 = ok, 4 = warming up.";
        if (d == "ecf1")
            return QString("Innovate MTS at 19200 from the ECF-1 OUT port") +
                   (aux ? " (Innovate serial cable to the Tactrix AUX). "
                        : " (Innovate serial cable through a serial-to-USB adapter). ") +
                   "Values: Ethanol Content / Fuel Temperature / Fuel Pressure (ECF-1), and its O2 sensor as "
                   "Wideband Lambda / AFR / Status (LM-2). Pressure scale: ecf1_press_max in log_setup.txt "
                   "(default 140 = psi at 5 V).";
        return QString();
    };
    auto extUpdate = [jackCombo, usbCombo, usbPortCombo, extInfo, devText]() {
        QString u = usbCombo->currentData().toString(), j = jackCombo->currentData().toString();
        usbPortCombo->setEnabled(u != "off");
        QStringList lines;
        if (u != "off") lines << "USB: " + devText(u, false);
        if (j != "off") lines << "Tactrix AUX: " + devText(j, true);
        extInfo->setText(lines.isEmpty() ? QString("Nothing picked.") : lines.join("\n"));
    };
    // The same device can't be on USB and on the Tactrix AUX: picking it on one turns the other off
    // (ECF-1 and LM-2 / MTX are both the Innovate stream, one lm2 line, so they count as the same device)
    auto sameDev = [](const QVariant &a, const QVariant &b) {
        auto fam = [](const QString &d) { return d == "ecf1" ? QString("lm2") : d; };
        return a.toString() != "off" && fam(a.toString()) == fam(b.toString());
    };
    QObject::connect(usbCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), &dlg, [usbCombo, jackCombo, extUpdate, sameDev](int) {
        if (sameDev(usbCombo->currentData(), jackCombo->currentData()))
            jackCombo->setCurrentIndex(0);
        extUpdate();
    });
    QObject::connect(jackCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), &dlg, [usbCombo, jackCombo, extUpdate, sameDev](int) {
        if (sameDev(jackCombo->currentData(), usbCombo->currentData()))
            usbCombo->setCurrentIndex(0);
        extUpdate();
    });
    extUpdate();
    tabs->addTab(extTab, "External");

    // R36S: values shown in the boxes are always logged, so on the Log to CSV tab they are
    // highlighted and locked (can't be unselected). Changing a box updates the list right away.
    logList->setStyleSheet("QListWidget::item:selected:!enabled { background-color: #8fb4d9; color: #303030; }");
    auto syncLog = [boxes, logList]() {
        QStringList shown;
        for (QComboBox *cb : boxes)
            if (cb->currentIndex() > 0)
                shown << cb->currentText();
        for (int r = 0; r < logList->count(); r++)
        {
            QListWidgetItem *item = logList->item(r);
            bool isShown = shown.contains(item->text());
            if (isShown)
            {
                item->setFlags(item->flags() & ~Qt::ItemIsEnabled);
                item->setSelected(true);
                item->setToolTip("Shown in a box - always logged");
            }
            else if (!(item->flags() & Qt::ItemIsEnabled))
            {
                item->setFlags(item->flags() | Qt::ItemIsEnabled);   // left a box: stays logged until unselected
                item->setToolTip(QString());
            }
        }
    };
    for (QComboBox *cb : boxes)
        QObject::connect(cb, QOverload<int>::of(&QComboBox::currentIndexChanged), logList, [syncLog](int) { syncLog(); });
    syncLog();

    // R36S: a math row changed - its new name is offered in the boxes and the Log to CSV list right away
    auto refreshMath = [boxes, logList, names, mathNames, syncLog, loadWarn]() {
        QStringList items = names + mathNames();
        for (int i = 0; i < boxes.length(); i++)
        {
            QComboBox *cb = boxes.at(i);
            QString cur = cb->currentIndex() > 0 ? cb->currentText() : QString();
            {
                QSignalBlocker block(cb);
                cb->clear();
                cb->addItem("(empty)");
                cb->addItems(items);
                int k = cur.isEmpty() ? 0 : cb->findText(cur);
                cb->setCurrentIndex(k > 0 ? k : 0);
            }
            loadWarn(i);
        }
        QStringList selected;
        for (int r = 0; r < logList->count(); r++)
            if (logList->item(r)->isSelected() && (logList->item(r)->flags() & Qt::ItemIsEnabled))
                selected << logList->item(r)->text();
        logList->clear();
        logList->addItems(items);
        for (int r = 0; r < logList->count(); r++)
            logList->item(r)->setSelected(selected.contains(logList->item(r)->text()));
        syncLog();
    };
    for (int r = 0; r < R36S_MATH_ROWS; r++)
        for (QComboBox *cb : { mathA.at(r), mathOp.at(r), mathB.at(r) })
            QObject::connect(cb, QOverload<int>::of(&QComboBox::currentIndexChanged), &dlg, [refreshMath](int) { refreshMath(); });
 
    // R36S: Formula... = new formula; Y (Enter) on one = edit; X / Delete = delete. Kept in this
    // window until OK (then saved to the Formula file with the rest), Cancel drops the changes.
    auto formulaEdit = [&](int i) {   // i == formulas.length(): a new formula
        QStringList taken;
        QStringList use = formulaUsable(i, taken);
        QString line;
        if (i < formulas.length())
        {
            const R36SMathChannel &m = formulas.at(i);
            line = m.name + " | " + m.formula + (m.unit.isEmpty() ? QString() : " | " + m.unit);
        }
        if (!r36sMathEdit(&dlg, line, use, taken, formulaTester(use)))
            return;
        R36SMathChannel m = r36sMathParse(line);
        if (i < formulas.length()) formulas[i] = m;
        else formulas << m;
        fillFormulas(i);
        refreshMath();
    };
    auto formulaDelete = [&](int i) {
        if (i < 0 || i >= formulas.length())
            return;
        QMessageBox q(QMessageBox::Question, "Delete formula",
                      "Delete " + formulas.at(i).name + "?\n\nY (Enter) = Yes    B (Esc) = No",
                      QMessageBox::Yes | QMessageBox::No, &dlg);
        q.setDefaultButton(QMessageBox::Yes);
        if (q.exec() != QMessageBox::Yes)
            return;
        formulas.removeAt(i);
        fillFormulas(i);
        refreshMath();
    };
    auto formulaEditCurrent = [&]() {
        formulaEdit(formulas.isEmpty() ? 0 : fl->currentRow());
    };
    QObject::connect(formulaNew, &QPushButton::clicked, &dlg, [&]() { formulaEdit(formulas.length()); });
    for (int k : { int(Qt::Key_Return), int(Qt::Key_Enter) })
    {
        QShortcut *enter = new QShortcut(QKeySequence(k), fl, nullptr, nullptr, Qt::WidgetShortcut);
        QObject::connect(enter, &QShortcut::activated, &dlg, formulaEditCurrent);
    }
    QObject::connect(fl, &QListWidget::itemDoubleClicked, &dlg, formulaEditCurrent);
    fl->setContextMenuPolicy(Qt::CustomContextMenu);
    QObject::connect(fl, &QListWidget::customContextMenuRequested, &dlg, [&]() { formulaDelete(fl->currentRow()); });
    QShortcut *formulaDel = new QShortcut(QKeySequence::Delete, fl, nullptr, nullptr, Qt::WidgetShortcut);
    QObject::connect(formulaDel, &QShortcut::activated, &dlg, [&]() { formulaDelete(fl->currentRow()); });
 
    tabs->setCurrentIndex(qBound(0, tab, 4));

    // R36S: ECU data per row (K-line): what the ticked values cost, and the safe limit
    QHash<QString, int> r36sBytesOf;            // value name -> bytes the ECU sends for it
    for (int j = 0; j < lv->log_value_id.length(); j++)
        if (lv->log_value_protocol.at(j) == protocol && lv->log_value_enabled.at(j) == "1"
            && !lv->log_value_address.at(j).isEmpty()
            && lv->log_value_ecu_byte_index.at(j) != "ard" && lv->log_value_ecu_byte_index.at(j) != "math"
            && !r36sBytesOf.contains(lv->log_value_name.at(j)))
            r36sBytesOf.insert(lv->log_value_name.at(j), qBound(1, lv->log_value_length.at(j).toInt(), 4));
    QHash<QString, QString> r36sSwitchAddrOf;   // switch name -> its byte's address (8 switches can share one)
    for (int j = 0; j < lv->log_switch_id.length(); j++)
        if (lv->log_switch_protocol.at(j) == protocol && !r36sSwitchAddrOf.contains(lv->log_switch_name.at(j)))
            r36sSwitchAddrOf.insert(lv->log_switch_name.at(j), lv->log_switch_address.at(j));
    auto r36sReplyBytes = [boxes, logList, switchList, r36sBytesOf, r36sSwitchAddrOf]() {
        QSet<QString> vals, sw;
        for (QComboBox *cb : boxes)
            if (cb->currentIndex() > 0)
                vals.insert(cb->currentText());
        for (QListWidgetItem *it : logList->selectedItems())
            vals.insert(it->text());
        int bytes = 0;
        for (const QString &v : vals)
            bytes += r36sBytesOf.value(v, 0);          // math / AUX values cost nothing on the K-line
        for (QListWidgetItem *it : switchList->selectedItems())
        {
            const QString a = r36sSwitchAddrOf.value(it->text());
            if (!a.isEmpty())
                sw.insert(a);
        }
        return bytes + sw.size();
    };
    QLabel *r36sMeter = new QLabel;
    r36sMeter->setWordWrap(true);
    auto r36sMeterUpdate = [r36sMeter, r36sReplyBytes]() {
        const int b = r36sReplyBytes();
        const double rows = 480.0 / (b + 6);
        if (b <= R36S_SAFE_REPLY_BYTES)
        {
            r36sMeter->setText(QString("ECU data per row: %1 bytes, about %2 rows a second.")
                               .arg(b).arg(rows, 0, 'f', 1));
            r36sMeter->setStyleSheet("color: #1a7f1a;");
        }
        else
        {
            r36sMeter->setText(QString("ECU data per row: %1 bytes, about %2 rows a second (slower past %3; "
                                       "fewer values = faster rows, a 4-byte value counts 4).")
                               .arg(b).arg(rows, 0, 'f', 1).arg(R36S_SAFE_REPLY_BYTES));
            r36sMeter->setStyleSheet("color: #c06000; font-weight: bold;");
        }
    };
    for (QComboBox *cb : boxes)
        QObject::connect(cb, QOverload<int>::of(&QComboBox::currentIndexChanged), &dlg, [r36sMeterUpdate](int) { r36sMeterUpdate(); });
    QObject::connect(logList, &QListWidget::itemSelectionChanged, &dlg, r36sMeterUpdate);
    QObject::connect(switchList, &QListWidget::itemSelectionChanged, &dlg, r36sMeterUpdate);
    r36sMeterUpdate();
    mainLayout->addWidget(r36sMeter);
 
    QLabel *note = new QLabel("Highlighted rows are logged. Light rows are shown in a box and always logged. "
                              "A box turns red past its warning limit. Fewer values = faster updates.");
    note->setWordWrap(true);
    mainLayout->addWidget(note);
    QDialogButtonBox *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    // R36S: save what is in this window as a named setup, or open one (FastECU-Files/log_setups)
    QPushButton *saveSetup = buttons->addButton("Save setup...", QDialogButtonBox::ActionRole);
    QPushButton *openSetup = buttons->addButton("Open setup...", QDialogButtonBox::ActionRole);
    mainLayout->addWidget(buttons);
 
    QStringList display, logged, switches, warns, maths;
    // What the window shows now, as log_setup.txt lines (used by OK and by Save setup)
    auto collect = [&]() {
        display.clear(); logged.clear(); switches.clear(); warns.clear(); maths.clear();
        for (int r = 0; r < R36S_MATH_ROWS; r++)
            if (mathA.at(r)->currentIndex() > 0 && mathB.at(r)->currentIndex() > 0)
            {
                QString line = r36sMathSimpleLine(mathA.at(r)->currentText(), MATH_OPS[mathOp.at(r)->currentIndex()], mathB.at(r)->currentText());
                if (!maths.contains(line)) maths << line;
            }
        for (const R36SMathChannel &m : formulas)
            maths << (m.simple ? r36sMathSimpleLine(m.a, m.op, m.b)
                               : m.name + " | " + m.formula + (m.unit.isEmpty() ? QString() : " | " + m.unit));
        for (QComboBox *cb : boxes)
            if (cb->currentIndex() > 0 && !display.contains(cb->currentText()))
                display << cb->currentText();
        for (int r = 0; r < logList->count(); r++)
            if (logList->item(r)->isSelected() && !display.contains(logList->item(r)->text()))
                logged << logList->item(r)->text();
        for (int r = 0; r < switchList->count(); r++)
            if (switchList->item(r)->isSelected())
                switches << switchList->item(r)->text();
        for (const QString &n : display)   // warnings are kept for values shown in a box
        {
            QHash<QString, R36SWarn>::const_iterator w = warnByName->constFind(n);
            if (w != warnByName->constEnd())
                warns << n + " " + QString(w.value().op) + " " + QString::number(w.value().limit, 'g', 10);
        }
    };
    bool loadedSetup = false;
        int reopenTab = -1;              // open the window again on this tab after applying
    QObject::connect(extApply, &QPushButton::clicked, &dlg, [&]() {
        reopenTab = tabs->currentIndex();
        dlg.accept();
    });
    QObject::connect(saveSetup, &QPushButton::clicked, &dlg, [&]() {
        collect();
        if (display.isEmpty() && logged.isEmpty())
        {
            QMessageBox::information(&dlg, "Save log setup", "Nothing is selected to save.");
            return;
        }
        QString path = r36sAskSetupName(&dlg, ecuid);
        if (path.isEmpty())
            return;
        r36sCsvViewSaveNow();   // R36S: the CSV viewer's quick view on screen goes in as it is now
        if (r36sWriteSetupFile(path, ecuid, display, logged, switches, warns, maths))

        {
            r36sLastSetup = QFileInfo(path).fileName();
            QMessageBox::information(&dlg, "Save log setup", "Saved " + QFileInfo(path).fileName());
        }
        else
            QMessageBox::warning(&dlg, "Save log setup", "Could not write " + path);
    });
    QObject::connect(openSetup, &QPushButton::clicked, &dlg, [&]() {
        QString path = r36sAskSetupFile(&dlg, ecuid);
        if (path.isEmpty())
            return;
        r36sCsvViewSaveNow();   // R36S: the CSV viewer's quick view on screen is saved first
        if (r36sLoadSetupFile(&dlg, lv, protocol, path))
        {
            loadedSetup = true;   // log_setup.txt now holds the opened setup
            r36sCsvViewsReloaded();   // R36S: the CSV viewer shows the opened setup's quick view
 
            reopenTab = tabs->currentIndex();   // keep Logger Setup open, showing the opened setup
            dlg.accept();
        }
    });
 
    if (dlg.exec() != QDialog::Accepted)
        return false;
 
    if (!loadedSetup)
    {
        collect();
        r36sSaveLogSetup(display, logged, switches, warns, maths);
    }
    R36SExternal ext;
    ext.jack = jackCombo->currentData().toString();
    ext.usbDev = usbCombo->currentData().toString();
    ext.usbPort = usbPortCombo->currentData().toString();
    if (ext.jack != extStart.jack || ext.usbDev != extStart.usbDev || ext.usbPort != extStart.usbPort)
        r36sSaveExternal(ext);
    r36sApplyLogSetup(lv, protocol, ecuid);
    r36sResetMinMax();
    if (reopenTab >= 0)
        r36sLogSetupDialog(parent, lv, protocol, ecuid, reopenTab);   // same window again, with the new lists
    return true;
}

// ===== end R36S choose values =====



void MainWindow::kline_listener()
{
    QByteArray received;

    //serial->change_port_speed("10400");
    serial->change_port_speed("125000");

    while (haltech_ic7_display_on)
    {
        received = serial->read_serial_data(receive_timeout);
        //emit LOG_D(parse_message_to_hex(received), true, true);
        //delay(5);
    }
}

void MainWindow::canbus_listener()
{
    QByteArray received;

    while (haltech_ic7_display_on)
    {
        received = serial->read_serial_data(receive_timeout);
        //emit LOG_D(parse_message_to_hex(received), true, true);
        //delay(5);
    }
}

bool MainWindow::ecu_init()
{
    if (serial->is_serial_port_open())
    {
        if (!ecu_init_complete)
        {
            if (configValues->flash_protocol_selected_make == "Subaru")
            {
                if (configValues->flash_protocol_selected_log_transport == "CAN" || configValues->flash_protocol_selected_log_transport == "iso15765")
                    ssm_can_init();
                else if (configValues->flash_protocol_selected_log_transport == "K-Line")
                    //serial->fast_init(output);
                    ssm_kline_init();
                else if (configValues->flash_protocol_selected_log_transport == "SSM")
                    ssm_init();
            }
        }
    }
    else
    {
        //emit LOG_D("Connection is not ready!", true, true);
        ecu_init_complete = false;
        ecuid.clear();
    }
    //emit LOG_D("ECU ID check complete", true, true);

    return ecu_init_complete;
}

void MainWindow::ssm_init()
{
    QByteArray output;
    QByteArray received;

    serial->reset_connection();
    serial->set_serial_port_baudrate("1953");
    serial->set_serial_port_parity(QSerialPort::EvenParity);
    serial->open_serial_port();

    emit LOG_D("Using SSM1 protocol", true, true);

    emit LOG_D("Issue read cmd...", true, true);
    received.clear();
    output.clear();
    output.append((uint8_t)0x78);
    output.append((uint8_t)0x12);
    output.append((uint8_t)0x34);
    output.append((uint8_t)0x00);
    serial->write_serial_data_echo_check(output);
    //delay(1000);
    for (int i = 0; i < 10; i++)
    {
        received.append(serial->read_serial_data(500));
    }
    emit LOG_D("Received: " + parse_message_to_hex(received), true, true);
    //if (received.length() > 0)
    //    emit LOG_D("Something received " + parse_message_to_hex(received), true, true);
    //else
    //    emit LOG_D("No response...", true, true);


    emit LOG_D("Issue init cmd...", true, true);
    received.clear();
    output.clear();
    output.append((uint8_t)0x00);
    output.append((uint8_t)0x46);
    output.append((uint8_t)0x48);
    output.append((uint8_t)0x49);
    serial->write_serial_data(output);

    emit LOG_D("Init sent, delaying 2s...", true, true);
    //delay(2000);
    for (int i = 0; i < 2; i++)
    {
        received.append(serial->read_serial_data(500));
    }
    emit LOG_D("Received: " + parse_message_to_hex(received), true, true);
    //emit LOG_D("Checking response...";
    //received = serial->read_serial_data(receive_timeout);
    received.clear();
    output.clear();
    output.append((uint8_t)0x12);
    output.append((uint8_t)0x00);
    output.append((uint8_t)0x00);
    output.append((uint8_t)0x00);
    serial->write_serial_data(output);
    received.append(serial->read_serial_data(500));

    if (received.length() > 0)
    {
        emit LOG_D("Something received " + parse_message_to_hex(received), true, true);

        if (received.length() == (uint8_t)received.at(3) + 5)
        {
            ecu_init_complete = true;
            ecuid = parse_ecuid(received);
            emit LOG_D("ECU ID: " + ecuid, true, true);
            parse_log_value_list(received, "SSM");
            if (ecuid == "")
                set_status_bar_label(true, false, "");
            else
                set_status_bar_label(true, true, ecuid);

            received = serial->read_serial_data(100);
            while(received.length() > 0)
            {
                ecu_init_complete = true;
                ecuid = parse_ecuid(received);
                parse_log_value_list(received, "SSM");

                received = serial->read_serial_data(100);
                while(received.length() > 0)
                {
                    received = serial->read_serial_data(100);
                }
            }
        }
    }
    else
        emit LOG_D("No response...", true, true);

}

void MainWindow::ssm_kline_init()
{
    QByteArray output;
    QByteArray received;
    int loopcount = 0;

    //emit LOG_D("ECU K-Line INIT";
    if (!ecu_init_started)
    {
        ecu_init_started = true;
 
        // R36S: the Tactrix USB was pulled while logging: the stop request (A8 00) never reached the
        // ECU, so it was still streaming logging replies when Connect ran, and the init read took a
        // piece of one as the init reply (ECU ID 5563006822 / 682200F9, gauges lost, resume-pc.log
        // 14:23:52 / 14:24:51). Ask it to stop first and throw away what is still coming in.
        output.clear();
        output.append((uint8_t)0xA8);
        output.append((uint8_t)0x00);
        output.append((uint8_t)0x00);
        output.append((uint8_t)0x00);
        output.append((uint8_t)0x07);
        serial->write_serial_data_echo_check(add_ssm_header(output, false));
        delay(200);
        int r36sFlushed = 0;
        for (int i = 0; i < 10; i++)
        {
            QByteArray junk = serial->read_serial_data(50);
            if (junk.isEmpty())
                break;
            r36sFlushed += junk.length();
        }
        if (r36sFlushed)
            emit LOG_D("K-Line SSM init: threw away " + QString::number(r36sFlushed) + " bytes the ECU was still sending", true, true);
 
        emit LOG_D("K-Line SSM init with BF", true, true);
        output.clear();
        output.append((uint8_t)0xBF);
        serial->write_serial_data_echo_check(add_ssm_header(output, false));
        emit LOG_D("K-Line SSM init sent", true, true);
        delay(200);
        received = serial->read_serial_data(serial_read_short_timeout);
        emit LOG_D("K-Line SSM init response: " + parse_message_to_hex(received), true, true);
        // R36S: skip whole frames that are not the init reply (80 f0 10 LL ff ...). After a disconnect
        // while logging the ECU can still be sending logging replies (80 f0 10 LL e8 ...); taking one
        // as the init gave a wrong ECU ID (3F8000..) and the wrong log parameters.
        int r36sSkipped = 0;
        while (received.length() >= 5 && !((uint8_t)received.at(0) == 0x80 && (uint8_t)received.at(4) == 0xff) && loopcount < 40)
        {
            if ((uint8_t)received.at(0) == 0x80)
            {
                const int frameLen = (uint8_t)received.at(3) + 5;
                if (received.length() < frameLen)
                    received.append(serial->read_serial_data(50));
                if (received.length() >= frameLen)
                {
                    received.remove(0, frameLen);
                    r36sSkipped++;
                }
            }
            else
                received.remove(0, 1);
            if (received.length() < 5)
                received.append(serial->read_serial_data(50));
            loopcount++;
        }
        if (r36sSkipped)
            emit LOG_D("K-Line SSM init: skipped " + QString::number(r36sSkipped) + " frame(s) that were not the init reply", true, true);
        if (received.length() >= 5 && (uint8_t)received.at(4) != 0xff)
        {
            emit LOG_D("K-Line SSM init: no init reply yet, trying again", true, true);
            ecu_init_started = false;
            return;
        }
        loopcount = 0;
        while (received.length() < 4 && loopcount < 10)
        {
            received.append(serial->read_serial_data(50));
            loopcount++;
        }
        if (received.length() < 4)
        {
            ecu_init_started = false;   // R36S: nothing came: the next try sends BF again
            return;
        }
 
        emit LOG_D("SSM Init response header received", true, true);
        loopcount = 0;
        while (received.length() < (uint8_t)received.at(3) + 5 && loopcount < 10)
        {
            received.append(serial->read_serial_data(50));
            loopcount++;
        }
        if (received.length() < (uint8_t)received.at(3) + 5)
        {
            ecu_init_started = false;   // R36S: reply cut short: the next try sends BF again
            return;
        }
 
        emit LOG_D("ECU INIT length: " + QString::number((uint8_t)received.at(3)) + " " + QString::number(received.length()), true, true);
        // R36S: only a real init reply counts: 80 f0 10 LL ff, with the ECU ID and the list of
        // supported values (LL is 105 on the Forester; a reply under 40 bytes can't hold them).
        // Anything else (an empty read, a piece of a logging reply) is tried again.
        if (received.length() < 5 || (uint8_t)received.at(0) != 0x80 || (uint8_t)received.at(1) != 0xf0
                || (uint8_t)received.at(2) != 0x10 || (uint8_t)received.at(4) != 0xff || (uint8_t)received.at(3) < 40)
        {
            emit LOG_D("K-Line SSM init: that was not an init reply, trying again", true, true);
            ecu_init_started = false;
            return;
        }
        if (received.length() >= (uint8_t)received.at(3) + 5)
        {
            ecu_init_complete = true;
            //set_status_bar_label(true, true, ecuid);
            ecuid = parse_ecuid(received);
            emit LOG_D("ECU ID: " + ecuid, true, true);
            parse_log_value_list(received, "SSM");
            //emit LOG_D("ECU ID: " + ecuid, true, true);
            if (ecuid == "")
                set_status_bar_label(true, false, "");
            else
                set_status_bar_label(true, true, ecuid);
            return;
        }
        /*
        received.append(serial->read_serial_data(100));
        while(received.length() > 0)
        {
            //emit LOG_D("ECU ID: " + parse_ecuid(received), true, true);
            ecu_init_complete = true;
            //set_status_bar_label(true, true, ecuid);
            ecuid = parse_ecuid(received);
            parse_log_value_list(received, "SSM");

            received = serial->read_serial_data(100);
            while(received.length() > 0)
            {
                received = serial->read_serial_data(100);
            }
        }
*/
    }
    ecu_init_started = false;
}

void MainWindow::ssm_can_init()
{
    QByteArray output;
    QByteArray received;
    uint32_t control_unit_addr = 0;

    if (ecu_radio_button->isChecked())
        control_unit_addr = 0x7E0;
    else if (tcu_radio_button->isChecked())
        control_unit_addr = 0x7E1;

    const uint8_t cu_addr_b3 = (uint8_t)((control_unit_addr >> 24) & 0xFF);
    const uint8_t cu_addr_b2 = (uint8_t)((control_unit_addr >> 16) & 0xFF);
    const uint8_t cu_addr_b1 = (uint8_t)((control_unit_addr >> 8) & 0xFF);
    const uint8_t cu_addr_b0 = (uint8_t)(control_unit_addr & 0xFF);

    emit LOG_D(QString(Q_FUNC_INFO) + " " + configValues->flash_protocol_selected_log_protocol, true, true);

    if (configValues->flash_protocol_selected_log_protocol == "CAN")
        received = serial->read_serial_data(receive_timeout);
    else if (configValues->flash_protocol_selected_log_transport == "iso15765")
    {
        // Set serial port
        serial->reset_connection();
        serial->set_is_iso14230_connection(false);
        serial->set_add_iso14230_header(false);
        serial->set_is_can_connection(false);
        serial->set_is_iso15765_connection(true);
        serial->set_is_29_bit_id(false);
        serial->set_can_speed("500000");
        serial->set_iso15765_source_address(control_unit_addr);
        serial->set_iso15765_destination_address(0x7E8);
        // Open serial port
        serial->open_serial_port();

        output.clear();
        output.append(cu_addr_b3);
        output.append(cu_addr_b2);
        output.append(cu_addr_b1);
        output.append(cu_addr_b0);
        output.append((uint8_t)0x22);
        output.append((uint8_t)0xF1);
        output.append((uint8_t)0x82);
        serial->write_serial_data_echo_check(output);
        received = serial->read_serial_data(100);
        if (received.length() > 7 &&
            (uint8_t)received.at(4) == 0x62 &&
            (uint8_t)received.at(5) == 0xF1 &&
            (uint8_t)received.at(6) == 0x82)
        {
            ecu_init_complete = true;
            received = received.remove(0, 7);
            QString msg;
            for (int i = 0; i < received.length(); i++)
            {
                msg.append(QString("%1").arg((uint8_t)received.at(i),2,16,QLatin1Char('0')).toUpper());
            }
            emit LOG_D("ECU ID " + msg, true, true);
            set_status_bar_label(true, true, msg);
        }
    }
}

// R36S: K-line SSM logging stream. The Tactrix hands the ECU's back-to-back A8 replies over in
// pieces cut by timing, not at the frame edges: with a long reply (40+ values) most pieces start
// in the middle of a frame and the values were lost (CSV gaps of 2-3 s every 4 s, the screen
// stopping and starting). The pieces are joined here and whole frames taken out:
// 80 f0 10 <len> e8 <values> <checksum>, checksum = sum of the bytes before it.
static QByteArray r36sSsmRx;
 
static QList<QByteArray> r36sSsmFrames(QByteArray &buf)
{
    QList<QByteArray> out;
    for (;;)
    {
        int at = -1;
        for (int i = 0; i + 2 < buf.size(); i++)
            if ((uint8_t)buf.at(i) == 0x80 && (uint8_t)buf.at(i + 1) == 0xf0 && (uint8_t)buf.at(i + 2) == 0x10)
            {
                at = i;
                break;
            }
        if (at < 0)
        {
            if (buf.size() > 2)
                buf.remove(0, buf.size() - 2);     // keep a header that may be cut in two
            break;
        }
        if (at > 0)
            buf.remove(0, at);
        if (buf.size() < 4)
            break;
        const int len = (uint8_t)buf.at(3) + 5;
        if (buf.size() < len)
            break;                                  // the rest comes with the next read
        uint8_t sum = 0;
        for (int i = 0; i < len - 1; i++)
            sum += (uint8_t)buf.at(i);
        if (sum == (uint8_t)buf.at(len - 1))
        {
            out << buf.left(len);
            buf.remove(0, len);
        }
        else
            buf.remove(0, 1);                       // not a real frame start: look further on
    }
    if (buf.size() > 4096)
        buf.clear();
    return out;
}
 
void MainWindow::log_ssm_values()
{
    r36sSsmRx.clear();     // R36S: a new request: old stream bytes are not for it
    QByteArray output;    
    QByteArray received;
    uint16_t value_count = 0;
    Q_UNUSED(value_count);   // R36S: counted but not used (upstream code), keeps the build quiet
 
    if (ecu_init_complete)
    {
        if (!logging_state)
        {
            output.append((uint8_t)0xA8);
            output.append((uint8_t)0x00);
            output.append((uint8_t)0x00);
            output.append((uint8_t)0x00);
            output.append((uint8_t)0x07);

        }
        else
        {
            //emit LOG_D("Send log request";
            output.append((uint8_t)0xA8);
            output.append((uint8_t)0x01);
            // R36S: same value list is used to build request and parse reply
            QVector<int> log_indexes = r36sLogValueIndexes(logValues, protocol);
            for (int n = 0; n < log_indexes.length(); n++)
            {
                int j = log_indexes.at(n);
                value_count++;
                r36sAppendAddr(output, logValues->log_value_address.at(j), logValues->log_value_length.at(j));   // R36S
            }
            // R36S: switch bytes after the values (each byte holds up to 8 switches)
            QVector<uint32_t> switch_addrs = r36sSwitchAddresses(logValues, protocol);
            for (int n = 0; n < switch_addrs.length(); n++)
            {
                output.append((char)(uint8_t)(switch_addrs.at(n) >> 16));
                output.append((char)(uint8_t)(switch_addrs.at(n) >> 8));
                output.append((char)(uint8_t)switch_addrs.at(n));
            }
/*
            for (int i = 0; i < logValues->dashboard_log_value_id.length(); i++)
            {
                for (int j = 0; j < logValues->log_value_id.length(); j++)
                {
                    if (logValues->dashboard_log_value_id.at(i) == logValues->log_value_id.at(j) && logValues->log_value_protocol.at(j) == protocol)
                    {
                        value_count++;
                        //emit LOG_D(logValues->log_value_id.at(i) << "at" << logValues->log_value_address.at(i) << "enabled, length" << logValues->log_value_length.at(i), true, true);
                        r36sAppendAddr(output, logValues->log_value_address.at(j), logValues->log_value_length.at(j));   // R36S
                    }
                }
            }*/
        }
        serial->write_serial_data_echo_check(add_ssm_header(output, false));
        delay(10);
    }
}

void MainWindow::read_log_serial_data()
{
    QByteArray received;
    QList<QByteArray> r36sFrames;     // R36S: whole reply frames from this read
 
    if (!logparams_read_active)
    {
        logparams_read_active = true;
        //emit LOG_D("Read logger data from ECU", true, true);
        if (serial->get_use_openport2_adapter())
        {
            // R36S: join the Tactrix pieces and take whole frames out (see r36sSsmFrames)
            r36sSsmRx.append(serial->read_serial_data(100));
            r36sFrames = r36sSsmFrames(r36sSsmRx);

        }
        else
        {
            int loop_count = 0;
            while (received.length() < 3 && loop_count < 100)
            {
                received.append(serial->read_serial_data(10));
                loop_count++;
            }
            //emit LOG_D("Header data" << parse_message_to_hex(received), true, true);
            // R36S: look for the reply header without reading past an empty buffer,
            // and give up after ~1.5 s so a missing reply can't hang the screen
            QElapsedTimer sync_timer;
            sync_timer.start();
            while (sync_timer.elapsed() < 1500)
            {
                if (received.length() >= 3 && (uint8_t)received.at(0) == 0x80 && (uint8_t)received.at(1) == 0xf0 && (uint8_t)received.at(2) == 0x10)
                    break;
                if (received.length() >= 3)
                    received.remove(0, 1);
                received.append(serial->read_serial_data(50));
            }
            received.append(serial->read_serial_data(50));
            received.append(serial->read_serial_data(100));
            r36sFrames << received;
        }
 
        for (QByteArray received : r36sFrames)    // R36S: every whole frame (usually one)
        if (received.length() > 6 && (uint8_t)received.at(4) == 0xe8)
        {
            received.remove(0, 5);
            received.remove(received.length() - 1, 1);
            r36sLastEcuDataMs = QDateTime::currentMSecsSinceEpoch();   // R36S: the ECU answers (quiet check)
            if (r36sEcuQuietShown)   // R36S: answering again after the yellow notice: back to green
            {
                r36sEcuQuietShown = false;
                qDebug() << "ECU answering again";
                set_status_bar_label(true, true, ecuid);
                if (datalog_file_open)   // R36S: a recording CSV goes on in a new file (next row opens it)
                {
                    datalog_file_open = false;
                    datalog_file.close();
                }
                r36sResetMinMax();
            }
            parse_log_params(received, protocol);
            //emit LOG_D("Log params data:" << parse_message_to_hex(received), true, true);
        }
        else
        {
            //emit LOG_D("Log params get failed:" << parse_message_to_hex(received), true, true);
        }

        if (logging_state)
            r36sJackPoll(serial);   // R36S: Tactrix AUX bytes came in with the same Tactrix read (only while logging)

logparams_read_active = false;
        // R36S: Disconnect pressed during this read: do it now that no read is using the interface
        if (r36sDisconnectRequested)
        {
            r36sDisconnectRequested = false;
            disconnect_from_ecu();
        }
        // R36S: ECU quiet (yellow): ask it for the logging values again, now that the read is done
        if (r36sResendRequested)
        {
            r36sResendRequested = false;
            if (logging_state && ecu_init_complete)
            {
                qDebug() << "ECU quiet: asking for the logging values again";
                log_ssm_values();
            }
        }
        // R36S: Connect pressed during this read (Logging still on): same, now that the read is done
        if (r36sConnectRequested)
        {
            r36sConnectRequested = false;
            connect_to_ecu();
        }
    }
}

QString MainWindow::parse_log_params(QByteArray received, QString protocol)
{
    QString params;

    uint16_t log_value_index = 0;
    uint16_t value_index = 0;

    double timer_elapsed = log_speed_timer->elapsed();
    if (timer_elapsed < 1)
        timer_elapsed = 1;
    double data_received = received.length();
    double log_speed = 1000.0f / timer_elapsed * data_received;
    Q_UNUSED(value_index);   // R36S: unused in upstream code, keeps the build quiet
    Q_UNUSED(log_speed);

    //emit LOG_D((uint16_t)log_speed << "values read per second:" << data_received << "bytes at" << timer_elapsed << "milliseconds", true, true);

    if (!logging_request_active)
    {
        logging_request_active = true;
        //emit LOG_D("Log read count:" << logging_counter++, true, true);
        // R36S: walk the same list used for the request, byte offset advances by value length
        QVector<int> log_indexes = r36sLogValueIndexes(logValues, protocol);
        for (int n = 0; n < log_indexes.length(); n++)
        {
            int j = log_indexes.at(n);
            int log_value_length = qBound(1, logValues->log_value_length.at(j).toInt(), 4);
            if (log_value_index + log_value_length > received.length())
                break;

            QStringList conversion = logValues->log_value_units.at(j).split(",");
            if (conversion.length() < 4)
            {
                log_value_index += log_value_length;
                continue;
            }
            QString from_byte = conversion.at(2);
            QStringList format_str_lst = conversion.at(3).split(".");
            uint8_t format = 0;
            if (format_str_lst.length() > 1)
                format = format_str_lst.at(1).count(QRegularExpression("0"));

            double raw = r36sRawValue(received, log_value_index, log_value_length,
                                      logValues->log_value_storagetype.at(j),
                                      logValues->log_value_endian.at(j));
            float calc_float_value = r36sEvalExpr(from_byte, raw);
            QString calc_value = QString::number(calc_float_value, 'f', format);
            logValues->log_value.replace(j, calc_value);

            // R36S: min/max since logging started
            QHash<int, QPair<double, double> >::iterator mm = r36sMinMax.find(j);
            if (mm == r36sMinMax.end())
                r36sMinMax.insert(j, qMakePair((double)calc_float_value, (double)calc_float_value));
            else
            {
                mm.value().first = qMin(mm.value().first, (double)calc_float_value);
                mm.value().second = qMax(mm.value().second, (double)calc_float_value);
            }

            log_value_index += log_value_length;
        }

        // R36S: switch bytes follow the values, in the same order they were requested
        QVector<uint32_t> switch_addrs = r36sSwitchAddresses(logValues, protocol);
        QHash<uint32_t, uint8_t> switch_bytes;
        for (int n = 0; n < switch_addrs.length() && log_value_index < received.length(); n++)
            switch_bytes.insert(switch_addrs.at(n), (uint8_t)received.at(log_value_index++));
        for (int i = 0; i < logValues->lower_panel_switch_id.length(); i++)
        {
            for (int j = 0; j < logValues->log_switch_id.length(); j++)
            {
                if (logValues->log_switch_id.at(j) == logValues->lower_panel_switch_id.at(i) && logValues->log_switch_protocol.at(j) == protocol)
                {
                    bool ok = false;
                    uint32_t a = logValues->log_switch_address.at(j).toUInt(&ok, 16) & 0xFFFFFF;
                    if (ok && switch_bytes.contains(a))
                    {
                        int bit = logValues->log_switch_ecu_bit.at(j).toInt();
                        logValues->log_switch_state.replace(j, ((switch_bytes.value(a) >> bit) & 1) ? "1" : "0");
                    }
                    break;
                }
            }
        }
/*
        //emit LOG_D("indexOf " + logValues->log_value_id.indexOf(QString(logValues->dashboard_log_value_id.at(2)))+1, true, true);
        for (int i = 0; i < logValues->dashboard_log_value_id.length(); i++)
        {
            for (int j = 0; j < logValues->log_value_id.length(); j++)
            {
                //value_index = logValues->log_value_id.indexOf(QString(logValues->log_values_by_protocol.at(i)))+1;
                if (logValues->dashboard_log_value_id.at(i) == logValues->log_value_id.at(j) && logValues->log_value_protocol.at(j) == protocol)
                {
                    //emit LOG_D(logValues->log_value_name.at(j) << logValues->log_value_enabled.at(j), true, true);
                    if (logValues->log_value_enabled.at(j) == "1" && log_value_index < received.length())
                    {
                        QStringList conversion = logValues->log_value_units.at(j).split(",");
                        QString value_name = logValues->log_value_name.at(j);
                        QString unit = conversion.at(1);
                        QString from_byte = conversion.at(2);
                        QStringList format_str_lst = conversion.at(3).split(".");
                        uint8_t format = 0;
                        if (format_str_lst.length() > 1)
                            format = format_str_lst.at(1).count(QRegularExpression("0"));

                        //QString gauge_min = conversion.at(4);
                        //QString gauge_max = conversion.at(5);
                        //QString gauge_step = conversion.at(6);
                        QString value;
                        uint8_t log_value_length = logValues->log_value_length.at(j).toUInt();
                        for (uint8_t k = 0; k < log_value_length; k++)
                        {
                            value.append(QString::number((uint8_t)received.at(log_value_index + k)));
                        }
                        float calc_float_value = r36sEvalExpr(from_byte, value.toDouble());
                        QString calc_value = QString::number(calc_float_value, 'f', format);
                        logValues->log_value.replace(j, calc_value);

                        //emit LOG_D(QString::number(log_value_index) + ". " + value_name + ": " + calc_value + " " + unit + " from_byte: " + value + " via expr: " + from_byte, true, true);
                        //params.append(calc_value);
                        //params.append(", ");

                        log_value_index += log_value_length;
                    }
                }
            }
        }
*/
        //emit LOG_D(parse_message_to_hex(received), true, true);
        //emit LOG_D(" ", true, true);
        r36sMathUpdate(logValues);   // R36S: math channels from the values just read
        logging_request_active = false;
        log_to_file();
    }

    log_speed_timer->start();
    update_logbox_values(protocol);

    return params;
}

void MainWindow::parse_log_value_list(QByteArray received, QString protocol)
{
    uint16_t enabled_log_value_count = 0;
    uint16_t enabled_log_switch_count = 0;
    Q_UNUSED(enabled_log_value_count);   // R36S: counted but not used (upstream code), keeps the build quiet
    Q_UNUSED(enabled_log_switch_count);
    uint16_t log_value_count = logValues->log_value_id.length();
    uint16_t log_switch_count = logValues->log_switch_id.length();

    received.remove(0, 5);

    //emit LOG_D(parse_message_to_hex(received), true, true);

    logValues->log_values_by_protocol.clear();

    //emit LOG_D("Parsing log values list", true, true), true, true);
    for (int i = 0; i < log_value_count; i++)
    {
        if (logValues->log_value_protocol.at(i) == protocol)
        {
            logValues->log_values_by_protocol.append(logValues->log_value_name.at(i));

            // R36S: extended values are enabled by ECU ID match, not init capability bits
            if (logValues->log_value_ecu_byte_index.at(i) == "ext")
                continue;

            uint16_t ecu_byte_index = logValues->log_value_ecu_byte_index.at(i).toUInt();
            if (ecu_byte_index < received.length() && logValues->log_value_ecu_byte_index.at(i) != "No byte index")
            {
                //emit LOG_D("Value: " + logValues->log_value_id.at(i) + " " + logValues->log_value_name.at(i), true, true);
                uint8_t ecu_bit = logValues->log_value_ecu_bit.at(i).toUInt();
                uint16_t value = (uint8_t)received.at(ecu_byte_index);
                if (((value) & (1 << (ecu_bit))))
                {
                    logValues->log_value_enabled.replace(i, "1");
                    emit LOG_D("Byte: 0x" + QString::number(value, 16) + " - ECU byte index " + QString::number(ecu_byte_index) + " and bit " + QString::number(ecu_bit) +  " is enabled: " + logValues->log_value_id.at(i) + " " + logValues->log_value_name.at(i) + " " + logValues->log_value_enabled.at(i), true, true);
                    enabled_log_value_count++;
                }
                else
                {
                    logValues->log_value_enabled.replace(i, "0");
                    //emit LOG_D("Disabled: " + logValues->log_value_id.at(i) + " " + logValues->log_value_name.at(i) + " " + logValues->log_value_enabled.at(i), true, true);
                }
            }
            else
                logValues->log_value_enabled[i] = "0";

        }
    }
    //emit LOG_D("Log values list ready", true, true);

    //emit LOG_D("Parsing log switches list", true, true);
    for (int i = 0; i < log_switch_count; i++)
    {
        if (logValues->log_switch_protocol.at(i) == protocol)
        {
            // 'switch_byte_index' is byte index in SSM init response
            uint16_t switch_byte_index = logValues->log_switch_ecu_byte_index.at(i).toUInt();
            if (switch_byte_index < received.length())
            {
                uint8_t switch_bit = logValues->log_switch_ecu_bit.at(i).toUInt();
                //emit LOG_D("1 " + switch_byte_index, true, true);
                uint8_t value = (uint8_t)received.at(switch_byte_index);
                //emit LOG_D("2", true, true);
                if (((value) & (1 << (switch_bit))))
                {
                    logValues->log_switch_enabled.replace(i, "1");
                    //emit LOG_D("Switch: " + logValues->log_switch_id.at(i) + " " + logValues->log_switch_name.at(i) + " " + logValues->log_switch_enabled.at(i), true, true);
                    enabled_log_switch_count++;
                }
                else
                    logValues->log_switch_enabled.replace(i, "0");
            }
        }
    }
    // R36S: add RomRaider extended params (ecuparam) that match the connected ECU ID
    fileActions->add_extended_log_values(logValues, ecuid);

    fileActions->read_logger_conf(logValues, ecuid, false);
    //emit LOG_D("Log switches list ready", true, true);

    // R36S: what to show/log comes from FastECU-Files/log_setup.txt
    r36sArduinoSetEcuPort(serial_port);   // R36S: so the Arduino search skips the OBD cable
    r36sApplyLogSetup(logValues, protocol, ecuid);
    r36sResetMinMax();

    

    update_logboxes(protocol);
}

QByteArray MainWindow::add_ssm_header(QByteArray output, bool dec_0x100)
{
    uint8_t length = output.length();

    output.insert(0, (uint8_t)0x80);
    if (ecu_radio_button->isChecked())
    {
        emit LOG_D("Set target ID to ECU ", true, true);
        output.insert(1, (uint8_t)0x10);
    }
    else
    {
        emit LOG_D("Set target ID to TCU", true, true);
        output.insert(1, (uint8_t)0x18);
    }
    output.insert(2, (uint8_t)0xF0);
    output.insert(3, length);
    output.append(calculate_checksum(output, dec_0x100));

    emit LOG_D("Generated SSM message: " + parse_message_to_hex(output), true, true);

    return output;
}

uint8_t MainWindow::calculate_checksum(QByteArray output, bool dec_0x100)
{
    uint8_t checksum = 0;

    for (uint16_t i = 0; i < output.length(); i++)
    {
        checksum += (uint8_t)output.at(i);
    }
    if (dec_0x100)
        checksum = (uint8_t) (0x100 - checksum);

    return checksum;
}

// R36S: the CSV viewer (desktop 2) gets each row as it is written (defined further down)
void r36sCsvLiveStart(const QString &path, const QStringList &header);
void r36sCsvLiveRow(const QStringList &row);

void MainWindow::log_to_file(){
    if (write_datalog_to_file){
        if (!datalog_file_open){
            QDateTime dateTime = dateTime.currentDateTime();
            QString dateTimeString = dateTime.toString("yyyy-MM-dd_hh'h'mm'm'ss's'");

            QString log_file_name = configValues->datalog_files_directory;
            if (configValues->datalog_files_directory.at(configValues->datalog_files_directory.length() - 1) != '/')
                log_file_name.append("/");
            log_file_name.append("fastecu_" + (r36sLogId.isEmpty() ? QString() : r36sLogId + "_") + dateTimeString + ".csv");   // R36S: ECU ID in the name

            datalog_file.setFileName(log_file_name);
            if (!datalog_file.open(QIODevice::WriteOnly)) {
                QMessageBox::information(this, tr("Unable to open file"),
                datalog_file.errorString());
                return;
            }
            else
            {
                datalog_file_open = true;
                log_file_timer->start();
            }

            datalog_file_outstream.setDevice(&datalog_file);
            QStringList r36sHeader;   // R36S: the same header goes to the CSV viewer
            r36sHeader << "Time";
            datalog_file_outstream << "Time,";
            for (int j = 0; j < logValues->lower_panel_log_value_id.count() ; j++){
                QString name = logValues->log_value_name.value(logValues->log_value_id.indexOf(logValues->lower_panel_log_value_id.at(j), 0));
                datalog_file_outstream << name << ",";
                r36sHeader << name;
            }
            for (int j = 0; j < logValues->lower_panel_switch_id.count() /* R36S: switches from log_setup.txt */ ; j++){
                QString name = logValues->log_switch_name.value(logValues->log_switch_id.indexOf(logValues->lower_panel_switch_id.at(j),0));
                datalog_file_outstream << name << ",";
                r36sHeader << name;
            }
            datalog_file_outstream << "\n";
            r36sCsvLiveStart(log_file_name, r36sHeader);   // R36S
        }
        else{
            QStringList r36sRow;      // R36S: the same row goes to the CSV viewer
            QString time = QString::number(log_file_timer->elapsed() / 1000.0f);
            datalog_file_outstream << time << ",";
            r36sRow << time;
            for (int j = 0; j < logValues->lower_panel_log_value_id.count() ; j++){
                QString value = logValues->log_value.value(logValues->log_value_id.indexOf(logValues->lower_panel_log_value_id.at(j), 0));
                datalog_file_outstream << value << ",";
                r36sRow << value;
            }
            for (int j = 0; j < logValues->lower_panel_switch_id.count() /* R36S: switches from log_setup.txt */ ; j++){
                QString value = logValues->log_switch_state.value(logValues->log_switch_id.indexOf(logValues->lower_panel_switch_id.at(j), 0));
                datalog_file_outstream << value << ",";
                r36sRow << value;
            }
            datalog_file_outstream << "\n";
            // R36S: write to the card about once a second, so a crash or power cut loses at most a second
            static QElapsedTimer r36sFlushClock;
            if (!r36sFlushClock.isValid() || r36sFlushClock.elapsed() >= 1000) {
                datalog_file_outstream.flush();
                r36sFlushClock.restart();
            }
            r36sCsvLiveRow(r36sRow);   // R36S
        }
    }
}


// ===== R36S: Set value window (D-pad friendly) =====
// Opened by FN+A (key S) from MainWindow::set_value(). One scrolling row:
//   [operation] [ ] [ ] [ ] [ ] [ ] [ ]      (6 number spots, empty to start)
//   Left/Right   pick a spot (far left = operation)
//   Up/Down      operation:  =  +  -  x  /
//                number spot: (empty) 0 1 2 3 4 5 6 7 8 9 .
//                first spot also has '-' when the operation is '=' (set a negative value)
//   Empty spots are skipped, so  x .98   = 1000   x 1.27  are all fine.
//   There is only one '.': once placed, other spots skip it (scroll it off its own spot to move it).
//   Y / Enter = apply, B / Esc = cancel. On a keyboard you can also type 0-9 . = + - * /
// Returns the same text the old typing box did ("=1000", "+20", "-5", "*0.98", "/2"),
// so FastECU's own code does the math on every selected cell.
#include <QKeyEvent>
#include <QVBoxLayout>
#include <QGridLayout>
#include <QTableWidget>

class R36SSetValueDialog : public QDialog
{
public:
    explicit R36SSetValueDialog(QWidget *parent) : QDialog(parent)
    {
        setWindowTitle("Set value");
        resize(520, 280);   // fits the R36S 640 x 480 screen

        QVBoxLayout *main = new QVBoxLayout(this);
        main->addStretch(1);
        QGridLayout *grid = new QGridLayout;
        grid->setHorizontalSpacing(6);
        grid->setVerticalSpacing(0);
        for (int k = 0; k < POS; k++)
        {
            for (int r = 0; r < 3; r++)
            {
                QLabel *l = new QLabel(this);
                QFont f("Monospace");
                f.setStyleHint(QFont::TypeWriter);
                f.setBold(r == 1);
                f.setPixelSize(r == 1 ? 48 : 24);
                l->setFont(f);
                l->setAlignment(Qt::AlignCenter);
                l->setMinimumWidth(40);
                grid->addWidget(l, r, k + 1);
                cell[r][k] = l;
            }
        }
        grid->setColumnStretch(0, 1);
        grid->setColumnStretch(POS + 1, 1);
        main->addLayout(grid);
        main->addStretch(1);

        message = new QLabel(this);
        message->setAlignment(Qt::AlignCenter);
        message->setStyleSheet("color: #b00000;");
        main->addWidget(message);
        QLabel *help = new QLabel("Left/Right: move   Up/Down: change   Y: apply   B: cancel", this);
        help->setAlignment(Qt::AlignCenter);
        main->addWidget(help);
        refresh();
    }

    // The text FastECU's set_value() understands, empty if the number is not valid
    QString result() const
    {
        bool ok = false;
        double v = numberText().toDouble(&ok);
        if (!ok) return QString();
        static const char *ops[OPS] = { "=", "+", "-", "*", "/" };
        return QString(ops[pick[0]]) + QString::number(v, 'g', 12);
    }

protected:
    void keyPressEvent(QKeyEvent *e) override
    {
        int k = e->key();
        message->clear();
        if (k == Qt::Key_Escape) { reject(); return; }
        if (k == Qt::Key_Return || k == Qt::Key_Enter)
        {
            if (numberText().isEmpty()) { message->setText("Enter a number first"); return; }
            if (result().isEmpty())     { message->setText("Not a number"); return; }
            if (pick[0] == 4 && numberText().toDouble() == 0.0) { message->setText("Cannot divide by zero"); return; }
            accept();
            return;
        }
        if (k == Qt::Key_Left && pos > 0) pos--;
        else if (k == Qt::Key_Right && pos < POS - 1) pos++;
        else if (k == Qt::Key_Up || k == Qt::Key_Down)
        {
            int step = (k == Qt::Key_Up) ? 1 : -1;
            if (pos == 0) pick[0] = (pick[0] - step + OPS) % OPS;      // Up goes up the list  = + - x /
              else setSpot(pos, nextChoice(pos, step));   // Up: empty, 0..9, . (, -)  '.' skipped if already used
        }
        else if (k >= Qt::Key_0 && k <= Qt::Key_9)
        {
            if (pos == 0) pos = 1;
            setSpot(pos, k - Qt::Key_0 + 1);
            if (pos < POS - 1) pos++;
        }
        else if (k == Qt::Key_Period || k == Qt::Key_Comma)
        {
            if (pos == 0) pos = 1;
            setSpot(pos, DOT);
            if (pos < POS - 1) pos++;
        }
        else if (k == Qt::Key_Minus && pos == 1 && pick[0] == 0) { setSpot(1, MINUS); pos = 2; }
        else if (k == Qt::Key_Equal)    { pick[0] = 0; }
        else if (k == Qt::Key_Plus)     { pick[0] = 1; }
        else if (k == Qt::Key_Minus)    { pick[0] = 2; }
        else if (k == Qt::Key_Asterisk || k == Qt::Key_X) { pick[0] = 3; }
        else if (k == Qt::Key_Slash)    { pick[0] = 4; }
        else if (k == Qt::Key_Backspace || k == Qt::Key_Delete)
        {
            if (pos > 0) setSpot(pos, EMPTY);
        }
        else
        {
            QDialog::keyPressEvent(e);
            return;
        }
        refresh();
    }

private:
    static const int POS = 7;       // 0 = operation, 1..6 = number spots
    static const int OPS = 5;
    // number spot choices: 0 = empty, 1..10 = digits 0..9, 11 = '.', 12 = '-'
    static const int EMPTY = 0;
    static const int DOT = 11;
    static const int MINUS = 12;
    static const int CHOICES = 12;  // without '-'
    int pick[POS] = {1};            // operation starts at '+', number spots empty
    int pos = 0;
    QLabel *cell[3][POS];           // row 0 = what Up gives, 1 = current, 2 = what Down gives
    QLabel *message = nullptr;

    static QString opChar(int i) { static const char *c[OPS] = { "=", "+", "-", "x", "/" }; return c[(i + OPS) % OPS]; }
    static QString spotChar(int i, int n)
    {
        i = (i + n) % n;
        if (i == EMPTY) return QString();
        if (i == DOT)   return ".";
        if (i == MINUS) return "-";
        return QString::number(i - 1);
    }

    // '-' is only offered on the first spot while the operation is '='
    int choices(int p) const { return (p == 1 && pick[0] == 0) ? CHOICES + 1 : CHOICES; }

    // Is the '.' already used on some other spot?
    bool hasDotElsewhere(int p) const
    {
        for (int k = 1; k < POS; k++)
            if (k != p && pick[k] == DOT) return true;
        return false;
    }

    // Next choice for spot p going Up (+1) or Down (-1).
    // '.' is skipped when another spot already has it, so scrolling never steals it.
    int nextChoice(int p, int step) const
    {
        int n = choices(p);
        int v = (pick[p] + step + n) % n;
        if (v == DOT && hasDotElsewhere(p))
            v = (v + step + n) % n;
        return v;
    }

    // Only one '.': putting it somewhere empties the old one
    void setSpot(int p, int v)
    {
        pick[p] = v;
        if (v == DOT)
            for (int k = 1; k < POS; k++)
                if (k != p && pick[k] == DOT) pick[k] = EMPTY;
        if (v == MINUS && p != 1)
            pick[p] = EMPTY;
    }

    QString numberText() const   // empty spots are skipped
    {
        QString s;
        for (int k = 1; k < POS; k++) s += spotChar(pick[k], CHOICES + 1);
        return s;
    }

    void refresh()
    {
        if (pick[0] != 0 && pick[1] == MINUS)
            pick[1] = EMPTY;        // '-' only exists with '='
        for (int k = 0; k < POS; k++)
        {
            bool sel = (k == pos);
            QString up, now, down;
            if (k == 0)
            {
                up = opChar(pick[0] - 1); now = opChar(pick[0]); down = opChar(pick[0] + 1);
            }
            else
            {
                int n = choices(k);
                up = spotChar(nextChoice(k, 1), n); now = spotChar(pick[k], n); down = spotChar(nextChoice(k, -1), n);
                if (up.isEmpty())   up = "_";
                if (down.isEmpty()) down = "_";
            }
            bool empty = now.isEmpty();
            cell[0][k]->setText(sel ? up : QString());
            cell[1][k]->setText(empty ? "_" : now);
            cell[2][k]->setText(sel ? down : QString());
            cell[0][k]->setStyleSheet("QLabel { color: #808080; }");
            cell[2][k]->setStyleSheet("QLabel { color: #808080; }");
            QString style;
            if (sel)         style = "background-color: #2f7fd0; color: white; border-radius: 4px;";
            else if (k == 0) style = "color: #2f7fd0;";
            else if (empty)  style = "color: #b0b0b0;";
            else             style = "color: palette(text);";
            cell[1][k]->setStyleSheet("QLabel { " + style + " }");
        }
    }
};

// Called from MainWindow::set_value() instead of the old typing box
QString r36sSetValueDialog(QWidget *parent, QTableWidget *table, bool *ok)
{
    Q_UNUSED(table)
    R36SSetValueDialog dlg(parent);
    bool accepted = dlg.exec() == QDialog::Accepted;
    if (ok) *ok = accepted;
    return accepted ? dlg.result() : QString();
}

// ===== R36S CSV viewer (desktop 2) =====
// Newest log opens by itself. While "Log to file" records, rows arrive straight from
// log_to_file (no waiting for the card), the newest row sits on the centre marker and the
// graphs scroll; only the rows in view are kept. When the recording stops, the finished log
// is read back from the card in full. Each graph side (A left, B right) is scaled to the whole log's min/max,
// so it never changes while you move or zoom; live, it only widens when a new extreme arrives.
// Keys: up/down list, left/right move (hold = faster), Enter (Y) or a click (A) = pick graph
// for the highlighted value, Space (Select) = older logs, +/- (R2/L2) = zoom, Esc (B) = close.
#include <QPainter>
#include <QMouseEvent>
#include <QFileInfo>
#include <QMap>
#include <QPointer>
#include <cfloat>
#include <functional>

// ===== R36S: math channels in the CSV viewer (shared with the logger) =====
// The "math =" lines of log_setup.txt are the ONE list of math channels. The logger works
// them out live; the CSV viewer works the same lines out from a log's columns. So a math
// channel built and checked on an old log works the same way while logging, and the other way
// round. A math channel that was recorded in the log is worked out again from its inputs when
// they are all in the log (an edited formula shows straight away); if not, the recorded column stays.
 
// The math lines for a CSV log: the Formula file of the ECU ID in its name
// (older logs without an ID: the logger's ID, else the last one logged)
static QStringList r36sMathFileLines(const QString &logPath)
{
    return r36sFormulaLines(r36sCsvLogId(logPath));
}
 
static bool r36sMathFileSave(const QStringList &maths, const QString &logPath)
{
    return r36sFormulaSave(maths, r36sCsvLogId(logPath));
}
 
// One math line as the CSV viewer works it out
struct R36SCsvCalc
{
    int col = -1;                      // its column (a new one, or the recorded one)
    QString name, formula;
    QHash<QString, int> refs;          // lower-case [name] -> column
    bool plusMinus = false;            // only + and -: decimals follow the inputs
    bool hasPoint = false;             // a number like 0.5 in it
};
 
// Plan the math lines over a log's columns, in file order. A line can use the log's columns
// and the math lines above it. names = the columns (math columns are added to it).
// why gets one entry per line: empty = worked out on this log, else the reason it isn't.
static QVector<R36SCsvCalc> r36sCsvMathPlan(const QStringList &lines, QStringList &names, QStringList &why)
{
    QVector<R36SCsvCalc> out;
    why.clear();
    QHash<QString, int> byName;
    for (int k = 0; k < names.size(); k++)
        byName.insert(names.at(k).toLower(), k);
    static const QRegularExpression nameRe("\\[([^\\]]*)\\]");
    for (const QString &line : lines)
    {
        R36SMathChannel m = r36sMathParse(line);
        if (m.name.isEmpty() || m.formula.isEmpty())
        {
            why << "needs  Name | formula";
            continue;
        }
        R36SCsvCalc c;
        c.name = m.name;
        c.formula = m.formula;
        QString signs = m.formula;                 // the formula without the [names] (names can hold / )
        signs.remove(nameRe);
        c.plusMinus = !signs.contains('*') && !signs.contains('/');
        c.hasPoint = signs.contains('.');
        QStringList missing;
        QRegularExpressionMatchIterator it = nameRe.globalMatch(m.formula);
        while (it.hasNext())
        {
            QString n = it.next().captured(1).trimmed();
            int k = byName.value(n.toLower(), -1);
            if (k < 0 || n.compare(m.name, Qt::CaseInsensitive) == 0)
            {
                if (!missing.contains("[" + n + "]"))
                    missing << "[" + n + "]";
                continue;
            }
            c.refs.insert(n.toLower(), k);
        }
        int own = byName.value(m.name.toLower(), -1);
        if (!missing.isEmpty())
        {
            why << (own >= 0 ? "recorded in this log; can't work it out again, not in the log: "
                             : "not in this log: ") + missing.join(", ");
            continue;
        }
        if (own >= 0)
            c.col = own;                   // recorded too: worked out again
        else
        {
            c.col = names.size();
            names << m.name;
            byName.insert(m.name.toLower(), c.col);
        }
        out << c;
        why << QString();
    }
    return out;
}
 
struct R36SCsvData
{
    QString path;
    QStringList names;                 // columns after Time (math columns at the end)
    QVector<double> time;
    QVector<QVector<float> > cols;
    QVector<float> lo, hi;             // whole-log min/max per column
    QVector<int> dec;                  // decimals seen per column
    double t0 = 0;                     // time of the first row (kept when old rows are dropped)
    int baseCols = 0;                  // columns that come from the file (the rest are math)
    QVector<R36SCsvCalc> calc;         // math lines worked out here
    QVector<char> isCalc;              // per column: 1 = worked out here
 
    void clear() { path.clear(); names.clear(); time.clear(); cols.clear(); lo.clear(); hi.clear(); dec.clear(); t0 = 0;
                   baseCols = 0; calc.clear(); isCalc.clear(); }
 
    // Live: drop the oldest rows, keeping the min/max already seen
    int trimTo(int keep)
    {
        int drop = rows() - keep;
        if (drop <= 0)
            return 0;
        time.remove(0, drop);
        for (QVector<float> &c : cols)
            c.remove(0, drop);
        return drop;
    }
    int rows() const { return time.size(); }
 
    void setNames(const QStringList &header)   // header starts with Time
    {
        names.clear();
        for (int i = 1; i < header.size(); i++)
        {
            QString n = header.at(i).trimmed();
            if (!n.isEmpty())
                names << n;
        }
        baseCols = names.size();
        time.clear();
        cols = QVector<QVector<float> >(baseCols);
        lo = QVector<float>(baseCols, FLT_MAX);
        hi = QVector<float>(baseCols, -FLT_MAX);
        dec = QVector<int>(baseCols, 0);
        addCalc();
    }
 
    // The math columns from log_setup.txt (columns past baseCols are dropped and made again)
    void addCalc()
    {
        names = names.mid(0, baseCols);
        QStringList why;
        calc = r36sCsvMathPlan(r36sMathFileLines(path), names, why);
        cols.resize(names.size());
        lo.resize(baseCols);
        hi.resize(baseCols);
        lo.resize(names.size());
        hi.resize(names.size());
        dec.resize(names.size());
        isCalc = QVector<char>(names.size(), 0);
        for (const R36SCsvCalc &c : calc)
        {
            isCalc[c.col] = 1;
            lo[c.col] = FLT_MAX;               // min / max of a math column: from its own values only
            hi[c.col] = -FLT_MAX;
            dec[c.col] = 0;
        }
    }
 
    // Work out the math columns for one row
    void calcRow(int r)
    {
        for (const R36SCsvCalc &c : calc)
        {
            std::function<double(const QString &, bool &)> lookup = [this, &c, r](const QString &n, bool &good) {
                int k = c.refs.value(n.trimmed().toLower(), -1);
                good = k >= 0 && r < cols.at(k).size();
                return good ? double(cols.at(k).at(r)) : 0.0;
            };
            bool ok = false;
            double v = r36sEvalMath(c.formula, lookup, ok);
            QVector<float> &out = cols[c.col];
            while (out.size() <= r)
                out.append(0.0f);
            if (!ok)                                  // divide by zero: repeat the last value
            {
                out[r] = r > 0 ? out.at(r - 1) : 0.0f;
                continue;
            }
            out[r] = float(v);
            lo[c.col] = qMin(lo.at(c.col), out.at(r));
            hi[c.col] = qMax(hi.at(c.col), out.at(r));
            int d = 3;
            if (c.plusMinus)
            {
                d = c.hasPoint ? 2 : 0;
                for (int k : c.refs)
                    d = qMax(d, dec.at(k));
            }
            dec[c.col] = d;
        }
    }
 
    // Math lines changed: work them out again over the rows kept (used while live)
    void recalc()
    {
        addCalc();
        for (const R36SCsvCalc &c : calc)
            cols[c.col] = QVector<float>(rows(), 0.0f);
        for (int r = 0; r < rows(); r++)
            calcRow(r);
    }
 
    void addRow(const QStringList &f)          // f starts with Time
    {
        if (f.isEmpty() || names.isEmpty())
            return;
        bool ok = false;
        double t = f.at(0).trimmed().toDouble(&ok);
        if (!ok)
            return;
        if (time.isEmpty() && t0 == 0)
            t0 = t;
        time.append(t);
        for (int k = 0; k < names.size(); k++)
        {
            if (isCalc.value(k))
            {
                cols[k].append(0.0f);                  // filled in by calcRow below
                continue;
            }
            QString s = k + 1 < f.size() ? f.at(k + 1).trimmed() : QString();
            float v = s.toFloat(&ok);
            if (!ok)
                v = cols[k].isEmpty() ? 0.0f : cols[k].last();   // "--" or missing: repeat last
            else
            {
                int dot = s.indexOf('.');
                if (dot >= 0)
                    dec[k] = qMax(dec[k], qMin(3, s.length() - dot - 1));
                lo[k] = qMin(lo[k], v);
                hi[k] = qMax(hi[k], v);
            }
            cols[k].append(v);
        }
        calcRow(time.size() - 1);
    }
};
 
static bool r36sCsvLoad(const QString &path, R36SCsvData &d)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text))
        return false;
    d.clear();
    d.path = path;
    d.setNames(QString::fromLatin1(f.readLine()).trimmed().split(','));
    while (!f.atEnd())
    {
        QString line = QString::fromLatin1(f.readLine()).trimmed();
        if (!line.isEmpty())
            d.addRow(line.split(','));
    }
    return true;
}

static R36SCsvData r36sCsvLive;                 // the recording in progress (or the last one)
static QElapsedTimer r36sCsvLiveClock;          // time since the last live row
static int r36sCsvLiveKeep = 600;               // rows kept while live (the viewer's window)
struct R36SCsvPick { int graph; char side; int color; };
static QHash<QString, R36SCsvPick> r36sCsvPicks;   // graph/side/colour picked by hand, by column name

static bool r36sCsvLiveActive()
{
    return r36sCsvLiveClock.isValid() && r36sCsvLiveClock.elapsed() < 1500;   // no row for 1.5 s = stopped
}

// Every fastecu_*.csv, newest first (the date is in the name)
static QStringList r36sCsvLogList()
{
    QStringList dirs;
    dirs << R36S_FILES_DIR + "datalogs";
    if (!r36sCsvLive.path.isEmpty())
        dirs << QFileInfo(r36sCsvLive.path).absolutePath();
    // R36S: sorted by the date in the name, not the whole name, so logs with and without an ECU ID
    // mix right, and a saved dyno pull (its log's date) comes just after its log, never first
    static const QRegularExpression dateRe("(\\d{4}-\\d{2}-\\d{2}_\\d{2}h\\d{2}m\\d{2}s)");
    QMap<QString, QString> byDate;   // date + (1 = log, 0 = dyno pull) + name -> path
    QStringList seen;
    for (const QString &dir : dirs)
    {
        QDir d(dir);
        for (const QString &f : d.entryList(QStringList() << "fastecu_*.csv", QDir::Files))
            if (!seen.contains(f))
            {
                seen << f;
                QString key = dateRe.match(f).captured(1) + (f.startsWith("fastecu_Dyno_Pull") ? "0" : "1") + f;
                byDate.insert(key, d.filePath(f));
            }
    }
    QStringList out;
    for (auto it = byDate.constEnd(); it != byDate.constBegin();)
    {
        --it;
        out << it.value();
    }
    return out;
}

// Names on the display = ... lines of log_setup.txt, in order
static QStringList r36sCsvDisplayNames()
{
    QStringList out;
    QFile f(R36S_FILES_DIR + "log_setup.txt");
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text))
        return out;
    while (!f.atEnd())
    {
        QString line = QString::fromUtf8(f.readLine()).trimmed();
        if (line.startsWith('#') || !line.contains('='))
            continue;
        if (line.section('=', 0, 0).trimmed().toLower() == "display")
            out << line.section('=', 1).trimmed();
    }
    return out;
}

// The 6 line colours offered in the picker (all readable on FastECU's light background)
static const int R36S_CSV_COLORS = 6;
// R36S: dotted line steps, as a part of the window. D-pad = window / 100, FN + D-pad = window / 10.
static const int R36S_CSV_STEP_DIV = 100;
static QColor r36sCsvColor(int c)
{
    static const char *col[R36S_CSV_COLORS] = { "#1f6fd1", "#d1495b", "#2a9d4b", "#e07b00", "#7b4fc9", "#0f8b8d" };
    return QColor(col[((c % R36S_CSV_COLORS) + R36S_CSV_COLORS) % R36S_CSV_COLORS]);
}

// A plain widget that hands its painting and clicks to a callback
class R36SPaintBox : public QWidget
{
public:
    std::function<void(QPainter &, const QRect &)> onPaint;
    std::function<void(const QPoint &)> onClick;
    std::function<void(const QPoint &, int)> onWheel;   // R36S: whole wheel notches, + = away from you
    explicit R36SPaintBox(QWidget *parent) : QWidget(parent) { setFocusPolicy(Qt::NoFocus); }
protected:
    void paintEvent(QPaintEvent *) override { QPainter p(this); if (onPaint) onPaint(p, rect()); }
    void mousePressEvent(QMouseEvent *e) override { if (e->button() == Qt::LeftButton && onClick) onClick(e->pos()); }
    void wheelEvent(QWheelEvent *e) override
    {
        if (!onWheel)
            return QWidget::wheelEvent(e);
        wheelRest += e->angleDelta().y();
        int notches = wheelRest / 120;          // one notch = 120 (a mouse wheel; the R36S right stick sends the same)
        wheelRest -= notches * 120;
#if QT_VERSION >= QT_VERSION_CHECK(5, 15, 0)
        QPoint at = e->position().toPoint();
#else
        QPoint at = e->pos();
#endif
        if (notches)
            onWheel(at, notches);
        e->accept();
    }
private:
    int wheelRest = 0;
};

// ===== R36S: Math window (CSV viewer: FN+A / S / M, or X = right-click) =====
// The same math channels as Logger Setup > Math (the "math =" lines of log_setup.txt).
// A math line is  Name | formula | unit. The formula can use any number of values:
//     [A/F Correction #1] + [A/F Learning #1]
//     [Wideband Lambda (AEM)] * (14.7 - 0.0581 * [Ethanol Content (Arduino)])
// It is built with the D-pad (pick a value, a sign, a number) or typed on the PC, and tested
// on the open log as you go. Saved math is used by the logger the next time Logging starts.
#include <QContextMenuEvent>
#include <QListWidget>
#include <QLineEdit>
#include <QFormLayout>
#include <QDialogButtonBox>
#include <QMessageBox>
#include <QShortcut>
 
// The name used when Name is left blank: the formula without the brackets ("A + B", "A x B")
static QString r36sMathNameFromFormula(const QString &formula)
{
    QString n = formula;
    n.remove('[').remove(']').replace('*', 'x');
    return n.simplified();
}
 
// A name the CSV header and log_setup.txt can hold
static QString r36sMathCleanName(QString n)
{
    n.remove(',').remove('|').remove('[').remove(']');
    return n.simplified();
}
 

// ===== R36S: on-screen keyboard (D-pad typing) =====
// A small keyboard for typing a name with the D-pad (the Arch R menu's keyboard can't be used
// from FastECU). D-pad = move, Y (Enter) / Select (Space) / A (click) = press the key,
// B (Esc) = cancel. Shift = capital for the next letter. Del = remove the last letter.
class R36SKeyboard : public QWidget
{
public:
    std::function<void(const QString &)> onKey;   // a character, or "Shift" / "Space" / "Del" / "Done"
    bool shift = false;
    explicit R36SKeyboard(QWidget *parent) : QWidget(parent)
    {
        setFocusPolicy(Qt::StrongFocus);
        setMinimumSize(420, 200);
        const char *rows[4] = { "1234567890", "qwertyuiop", "asdfghjkl#", "zxcvbnm./%" };
        for (int r = 0; r < 4; r++)
            for (int c = 0; c < 10; c++)
                keys << Key{ QString(QChar(rows[r][c])), r, c, 1 };
        keys << Key{ "Shift", 4, 0, 2 } << Key{ "Space", 4, 2, 4 } << Key{ "Del", 4, 6, 2 } << Key{ "Done", 4, 8, 2 };
    }
protected:
    struct Key { QString text; int row, col, width; };
    QList<Key> keys;
    int at = 10;                                  // starts on "q"
 
    QRect keyRect(const Key &k) const
    {
        double w = width() / 10.0, h = height() / 5.0;
        return QRect(int(k.col * w) + 2, int(k.row * h) + 2, int(k.width * w) - 4, int(h) - 4);
    }
    QString shown(const Key &k) const { return k.text.size() == 1 && shift ? k.text.toUpper() : k.text; }
 
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        for (int i = 0; i < keys.size(); i++)
        {
            QRect r = keyRect(keys.at(i));
            bool on = i == at;
            bool lit = keys.at(i).text == "Shift" && shift;
            p.setPen(palette().mid().color());
            p.setBrush(on ? palette().highlight() : (lit ? QColor("#cfe3ff") : palette().button()));
            p.drawRoundedRect(r, 4, 4);
            p.setPen(on ? palette().highlightedText().color() : palette().buttonText().color());
            p.drawText(r, Qt::AlignCenter, shown(keys.at(i)));
        }
    }
    // The key in that direction from the current one (by the key's centre)
    void step(int dr, int dc)
    {
        const Key &k = keys.at(at);
        int row = qBound(0, k.row + dr, 4);
        double centre = dr ? k.col + k.width / 2.0 : k.col + (dc > 0 ? k.width : -1) + 0.5;
        if (dc && (centre < 0 || centre > 10))
            centre = dc > 0 ? 0.5 : 9.5;          // wrap around the row
        for (int i = 0; i < keys.size(); i++)
            if (keys.at(i).row == row && centre >= keys.at(i).col && centre < keys.at(i).col + keys.at(i).width)
            { at = i; break; }
        update();
    }
    void press(int i)
    {
        if (i < 0 || i >= keys.size()) return;
        at = i;
        QString t = keys.at(i).text;
        if (t == "Shift") { shift = !shift; update(); return; }
        if (onKey) onKey(t.size() == 1 ? shown(keys.at(i)) : t);
        if (t.size() == 1 && shift) shift = false;   // capital for one letter
        update();
    }
    void keyPressEvent(QKeyEvent *e) override
    {
        switch (e->key())
        {
        case Qt::Key_Left:  step(0, -1); break;
        case Qt::Key_Right: step(0, 1); break;
        case Qt::Key_Up:    step(-1, 0); break;
        case Qt::Key_Down:  step(1, 0); break;
        case Qt::Key_Return: case Qt::Key_Enter: case Qt::Key_Space: press(at); break;
        case Qt::Key_Backspace: if (onKey) onKey("Del"); break;
        default:
            if (e->text().size() == 1 && e->text().at(0).isPrint() && onKey)   // a real keyboard types too
                onKey(e->text());
            else
                QWidget::keyPressEvent(e);
        }
    }
    void mousePressEvent(QMouseEvent *e) override
    {
        for (int i = 0; i < keys.size(); i++)
            if (keyRect(keys.at(i)).contains(e->pos())) { press(i); return; }
    }
};
 
// Type a short text with the on-screen keyboard. Returns false on Cancel (B / Esc).
static bool r36sKeyboardText(QWidget *parent, const QString &title, QString &text)
{
    QDialog dlg(parent);
    dlg.setWindowTitle(title);
    QVBoxLayout *lay = new QVBoxLayout(&dlg);
    QLineEdit *edit = new QLineEdit(text);
    edit->setFocusPolicy(Qt::NoFocus);           // the D-pad stays on the keys
    lay->addWidget(edit);
    R36SKeyboard *kb = new R36SKeyboard(&dlg);
    lay->addWidget(kb, 1);
    QLabel *keys = new QLabel("D-pad = move   Y (Enter) = press   Del = back   Done = OK   B (Esc) = Cancel");
    keys->setWordWrap(true);
    lay->addWidget(keys);
    kb->onKey = [&](const QString &k) {
        if (k == "Done") { dlg.accept(); return; }
        QString t = edit->text();
        if (k == "Del") t.chop(1);
        else if (k == "Space") t += ' ';
        else t += k;
        edit->setText(t);
    };
    kb->setFocus();
    dlg.resize(560, 300);
    if (dlg.exec() != QDialog::Accepted)
        return false;
    text = edit->text();
    return true;
}
// ===== end R36S on-screen keyboard =====
 
// ===== R36S: Save calibration as (name: ECU ID _ revision _ date _ time) =====
// Called from MainWindow::save_calibration_file_as() instead of the file dialog.
//     E2VG221D_V6_2026-11-19_14h07.bin
// ECU ID and revision can be typed with the on-screen keyboard; the revision starts at the
// next free V number for that ID in the folder; the date / time is always now (no seconds).
// Browse... (PC) opens the normal file dialog. Returns the full path, or "" on Cancel.
 
#include <QFileDialog>
 
// "E2VG221D_V6_..." -> 6 ; anything else -> 0
static int r36sCalRevisionOf(const QString &file, const QString &id)
{
    static const QRegularExpression re("^(.+?)_V(\\d+)_", QRegularExpression::CaseInsensitiveOption);
    QRegularExpressionMatch m = re.match(file);
    if (!m.hasMatch() || m.captured(1).compare(id, Qt::CaseInsensitive) != 0)
        return 0;
    return m.captured(2).toInt();
}
 
// Letters a file name can hold (no / \ : * ? " < > |, spaces become -)
static QString r36sCalCleanPart(QString s)
{
    s = s.trimmed();
    s.replace(' ', '-').replace('_', '-');
    static const QRegularExpression bad("[/\\\\:*?\"<>|]");
    s.remove(bad);
    return s;
}
 
QString r36sSaveCalibrationName(QWidget *parent, const QString &dir, const QString &romId, const QString &currentName)
{
    // ECU ID: the ROM's ID, else the first part of the current file name
    QString id = r36sCalCleanPart(romId);
    if (id.isEmpty())
        id = r36sCalCleanPart(QFileInfo(currentName).completeBaseName().section('_', 0, 0));
    if (id.isEmpty())
        id = "ROM";
    // Revision: one more than the highest V number for this ID (in the folder or the open file)
    auto nextRevision = [&dir](const QString &forId, const QString &current) {
        int top = r36sCalRevisionOf(QFileInfo(current).fileName(), forId);
        for (const QString &f : QDir(dir).entryList(QStringList() << "*.bin", QDir::Files))
            top = qMax(top, r36sCalRevisionOf(f, forId));
        return QString("V%1").arg(top + 1);
    };
 
    QDialog dlg(parent);
    dlg.setWindowTitle("Save calibration as");
    QVBoxLayout *lay = new QVBoxLayout(&dlg);
    QFormLayout *form = new QFormLayout;
    QLabel *folder = new QLabel(QDir(dir).absolutePath());
    folder->setWordWrap(true);
    QLineEdit *idEdit = new QLineEdit(id);
    QPushButton *idKeys = new QPushButton("Keyboard...");
    QHBoxLayout *idRow = new QHBoxLayout;
    idRow->addWidget(idEdit, 1);
    idRow->addWidget(idKeys);
    QLineEdit *revEdit = new QLineEdit(nextRevision(id, currentName));
    QPushButton *revDown = new QPushButton("-");
    QPushButton *revUp = new QPushButton("+");
    QPushButton *revKeys = new QPushButton("Keyboard...");
    revDown->setMaximumWidth(36);
    revUp->setMaximumWidth(36);
    QHBoxLayout *revRow = new QHBoxLayout;
    revRow->addWidget(revEdit, 1);
    revRow->addWidget(revDown);
    revRow->addWidget(revUp);
    revRow->addWidget(revKeys);
    QLabel *when = new QLabel;
    QLabel *preview = new QLabel;
    QFont bold = preview->font();
    bold.setBold(true);
    preview->setFont(bold);
    preview->setWordWrap(true);
    form->addRow("Folder", folder);
    form->addRow("ECU ID", idRow);
    form->addRow("Revision", revRow);
    form->addRow("Date / time", when);
    form->addRow("Saves as", preview);
    lay->addLayout(form);
    QLabel *keys = new QLabel("Y (Enter) = Save    B (Esc) = Cancel    L1 / R1 = next / previous    "
                              "Select (Space) = press the highlighted button");
    keys->setWordWrap(true);
    lay->addWidget(keys);
    QDialogButtonBox *buttons = new QDialogButtonBox(QDialogButtonBox::Save | QDialogButtonBox::Cancel);
    lay->addWidget(buttons);
    for (QPushButton *b : { idKeys, revDown, revUp, revKeys })
        b->setAutoDefault(false);
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
 
    auto stamp = []() { return QDateTime::currentDateTime().toString("yyyy-MM-dd_HH'h'mm"); };
    auto name = [=]() {
        QString i = r36sCalCleanPart(idEdit->text()), r = r36sCalCleanPart(revEdit->text());
        return (i.isEmpty() ? QString("ROM") : i) + (r.isEmpty() ? QString() : "_" + r) + "_" + stamp() + ".bin";
    };
    auto update = [=]() {
        when->setText(stamp() + "   (now, when you press Save)");
        preview->setText(name());
        buttons->button(QDialogButtonBox::Save)->setEnabled(!r36sCalCleanPart(idEdit->text()).isEmpty());
    };
    QObject::connect(idEdit, &QLineEdit::textChanged, &dlg, update);
    QObject::connect(revEdit, &QLineEdit::textChanged, &dlg, update);
    QTimer *tick = new QTimer(&dlg);               // keeps the shown time current
    tick->start(10000);
    QObject::connect(tick, &QTimer::timeout, &dlg, update);
    QObject::connect(idKeys, &QPushButton::clicked, &dlg, [=]() {
        QString t = idEdit->text();
        if (r36sKeyboardText(idEdit, "ECU ID", t)) idEdit->setText(t);
    });
    QObject::connect(revKeys, &QPushButton::clicked, &dlg, [=]() {
        QString t = revEdit->text();
        if (r36sKeyboardText(revEdit, "Revision", t)) revEdit->setText(t);
    });
    // - / + step the number in the revision (V6 -> V7; "V6-E85" -> "V7-E85")
    auto stepRev = [revEdit](int by) {
        QString t = revEdit->text();
        static const QRegularExpression num("\\d+");
        QRegularExpressionMatch m = num.match(t);
        if (!m.hasMatch()) { revEdit->setText(t.isEmpty() ? "V1" : t + "1"); return; }
        int n = qMax(0, m.captured(0).toInt() + by);
        revEdit->setText(t.left(m.capturedStart(0)) + QString::number(n) + t.mid(m.capturedEnd(0)));
    };
    QObject::connect(revDown, &QPushButton::clicked, &dlg, [=]() { stepRev(-1); });
    QObject::connect(revUp, &QPushButton::clicked, &dlg, [=]() { stepRev(1); });
    update();
    revEdit->setFocus();
    revEdit->selectAll();
 
    for (;;)
    {
        if (dlg.exec() != QDialog::Accepted)
            return QString();
        QString path = QDir(dir).filePath(name());
        if (!QFile::exists(path))
            return path;
        QMessageBox q(QMessageBox::Question, "Save calibration as",
                      QFileInfo(path).fileName() + " is already there.\nReplace it?\n\nY (Enter) = Yes    B (Esc) = No",
                      QMessageBox::Yes | QMessageBox::No, parent);
        q.setDefaultButton(QMessageBox::Yes);
        if (q.exec() == QMessageBox::Yes)
            return path;
    }
}
// ===== end R36S Save calibration as =====
 
// ===== R36S: ROM change log (Save calibration as, and plain Save) =====
// After Save calibration as, the new ROM (V2) is compared with the file it came from (V1: the ROM
// as opened, or as last saved), table by table with the definition. Comparing the two files (not
// tracking edits) also catches pasted tables, interpolation and undo. Only READS the ROM data.
//   <new ROM name>_changes.txt next to the new ROM, and a line in the car's notes (about.txt).
// A plain Save over V2 compares it with V1 again (V1's name is in the "From:" line of V2's
// change log), so the log and the notes entry always show everything since V1.
#include <QSaveFile>
#include <algorithm>
 
static int r36sRomStorageSize(const QString &t)
{
    if (t == "uint16" || t == "int16") return 2;
    if (t == "uint24" || t == "int24") return 3;
    if (t == "uint32" || t == "int32" || t == "float") return 4;
    return 1;
}
 
// Decimals from a definition format ("0.00", "#0.0", "%0.2f"); -1 = not given
static int r36sRomDecimals(const QString &format)
{
    QString f = format.trimmed();
    static const QRegularExpression pf("%[0-9]*\\.([0-9]+)f");
    QRegularExpressionMatch m = pf.match(f);
    if (m.hasMatch())
        return m.captured(1).toInt();
    int dot = f.indexOf('.');
    if (dot < 0)
        return f.isEmpty() ? -1 : 0;
    int n = 0;
    for (int i = dot + 1; i < f.size() && (f.at(i) == '0' || f.at(i) == '#'); i++)
        n++;
    return n;
}
 
static QString r36sRomNum(double v, int dec, bool sign = false)
{
    QString s = dec >= 0 ? QString::number(v, 'f', dec) : QString::number(v, 'g', 6);
    if (sign && v >= 0 && !s.startsWith('-'))
        s.prepend('+');
    if (sign && s.startsWith("-") && s.toDouble() == 0)   // "-0.0"
        s = "+" + s.mid(1);
    return s;
}
 
// How one table, axis or value is stored, and how its bytes become a number
struct R36SRomScale
{
    quint32 addr = 0;
    int ss = 1, startPos = 1, interval = 1, count = 0;
    QString type, endian, expr, units;
    int dec = -1;
    bool ok = false;
    quint32 cellAddr(int j, int romSize, bool wrx02) const
    {
        quint32 a = addr + quint32(j * ss * interval + (startPos - 1) * ss);
        if (wrx02 && quint32(romSize) < a)
            a -= 0x8000;                       // same as FastECU's reader
        return a;
    }
};
 
static R36SRomScale r36sRomScale(const QString &addr, const QString &type, const QString &endian, const QString &startPos,
                                 const QString &interval, const QString &expr, const QString &units, const QString &format, int count)
{
    R36SRomScale s;
    bool ok = false;
    s.addr = addr.trimmed().toUInt(&ok, 16);
    s.ok = ok && count > 0;
    s.type = type.trimmed();
    s.ss = r36sRomStorageSize(s.type);
    s.endian = endian.trimmed();
    int sp = startPos.trimmed().toInt(&ok, 16);
    s.startPos = ok && sp > 0 ? sp : 1;
    int iv = interval.trimmed().toInt(&ok, 16);
    s.interval = ok && iv > 0 ? iv : 1;
    s.expr = expr.trimmed();
    s.expr.replace("x", "[x]");               // FastECU expressions use x for the stored number
    s.units = units.trimmed();
    s.dec = r36sRomDecimals(format);
    s.count = count;
    return s;
}
 
// Value j of a scale in one ROM; false when it is past the end of the ROM
static bool r36sRomValue(const QByteArray &rom, const R36SRomScale &s, int j, bool wrx02, double &out)
{
    quint32 a = s.cellAddr(j, rom.size(), wrx02);
    if (quint64(a) + s.ss > quint64(rom.size()))
        return false;
    quint32 raw = 0;
    const bool little = s.endian == "little" && s.type != "float";   // FastECU reads floats big-endian
    for (int k = 0; k < s.ss; k++)
        raw = (raw << 8) | quint8(rom.at(int(a) + (little ? s.ss - 1 - k : k)));
    double x;
    if (s.type == "float")
    {
        float f;
        std::memcpy(&f, &raw, 4);
        x = f;
    }
    else if (s.type.startsWith("int"))
    {
        int bits = s.ss * 8;
        qint64 v = raw;
        if (bits < 64 && (raw >> (bits - 1)) & 1)
            v -= (qint64(1) << bits);
        x = double(v);
    }
    else
        x = double(raw);
    out = x;
    if (!s.expr.isEmpty())
    {
        std::function<double(const QString &, bool &)> lookup = [x](const QString &, bool &good) { good = true; return x; };
        bool ok = false;
        double v = r36sEvalMath(s.expr, lookup, ok);
        if (ok)
            out = v;
    }
    return true;
}
 
// Did any byte of value j change?
static bool r36sRomCellChanged(const QByteArray &v1, const QByteArray &v2, const R36SRomScale &s, int j, bool wrx02,
                               QVector<char> *known)
{
    quint32 a = s.cellAddr(j, v2.size(), wrx02);
    bool changed = false;
    for (int k = 0; k < s.ss; k++)
    {
        quint32 p = a + quint32(k);
        if (p >= quint32(v2.size()) || p >= quint32(v1.size()))
            break;
        if (known)
            (*known)[int(p)] = 1;
        if (v1.at(int(p)) != v2.at(int(p)))
            changed = true;
    }
    return changed;
}
 
// The change log text. checksum = bytes the checksum correction wrote (left out).
// tables / tableNames = how many tables changed and their names (for the notes line).
static QString r36sRomChangeText(const FileActions::EcuCalDefStructure *def, const QByteArray &v1, const QByteArray &v2,
                                 const QVector<char> &checksum, const QString &oldName, const QString &newName,
                                 int &tables, QStringList &tableNames, int &outsideBytes)
{
    tables = 0;
    outsideBytes = 0;
    tableNames.clear();
    QStringList head, ones, more, full;
    head << "FastECU change log";
    head << "New:   " + newName;
    head << "From:  " + oldName + "   (the file the ROM was opened from, or last saved as)";
    if (!def->DefinitionFileName.trimmed().isEmpty())
        head << "Definition: " + QFileInfo(def->DefinitionFileName).fileName();
    head << "Saved: " + QDateTime::currentDateTime().toString("yyyy-MM-dd hh:mm");
    head << "";
    if (v1.size() != v2.size())
    {
        head << QString("Can't compare: the files are not the same size (%1 and %2 bytes).").arg(v1.size()).arg(v2.size());
        tables = -1;                           // not compared
        return head.join("\n") + "\n";
    }
    const bool wrx02 = def->RomInfo.value(FileActions::FlashMethod) == "wrx02";
    QVector<char> known(v2.size(), 0);
    const int n = def->NameList.size();
    int nameW = 0;
    for (int i = 0; i < n; i++)
        nameW = qMax(nameW, def->NameList.at(i).trimmed().size());
    nameW = qMin(nameW, 40);
 
    for (int i = 0; i < n; i++)
    {
        const QString name = def->NameList.at(i).trimmed();
        const QString type = def->TypeList.value(i).trimmed();
        const int xs = qMax(1, def->XSizeList.value(i).trimmed().toInt());
        const int ys = qMax(1, def->YSizeList.value(i).trimmed().toInt());
        const bool blob = def->StorageTypeList.value(i).trimmed() == "bloblist";
        R36SRomScale data = r36sRomScale(def->AddressList.value(i), def->StorageTypeList.value(i), def->EndianList.value(i),
                                         def->StartPosList.value(i), def->IntervalList.value(i), def->FromByteList.value(i),
                                         def->UnitsList.value(i), def->FormatList.value(i), xs * ys);
        if (!data.ok || name.isEmpty())
            continue;
 
        // Selectable / bloblist / anything not a number table: compare the bytes, show the choice
        if (blob || (type != "1D" && type != "2D" && type != "3D"))
        {
            int bytes = blob ? def->SelectionsValueList.value(i).split(",").value(0).trimmed().size() / 2 : data.ss * xs * ys;
            bytes = qMax(1, bytes);
            bool changed = false;
            QString o, nw;
            for (int k = 0; k < bytes; k++)
            {
                quint32 p = data.addr + quint32(k);
                if (p >= quint32(v2.size()))
                    break;
                known[int(p)] = 1;
                if (v1.at(int(p)) != v2.at(int(p)))
                    changed = true;
                o += QString("%1").arg(quint8(v1.at(int(p))), 2, 16, QLatin1Char('0'));
                nw += QString("%1").arg(quint8(v2.at(int(p))), 2, 16, QLatin1Char('0'));
            }
            if (!changed)
                continue;
            QStringList sn = def->SelectionsNameList.value(i).split(","), sv = def->SelectionsValueList.value(i).split(",");
            auto choice = [&](const QString &hex) -> QString {
                for (int k = 0; k < sv.size(); k++)
                    if (sv.at(k).trimmed().compare(hex, Qt::CaseInsensitive) == 0 && !sn.value(k).trimmed().isEmpty())
                        return sn.value(k).trimmed() + " (" + hex + ")";
                return "0x" + hex;
            };
            ones << (name + ":").leftJustified(nameW + 2) + choice(o) + " -> " + choice(nw);
            full << "" << "[" + name + "]" << "type = selectable" << "before = " + choice(o) << "after = " + choice(nw);
            tables++;
            tableNames << name;
            continue;
        }
 
        // Axes (2D: the X scale; 3D: X and Y). Static axes can't change: only their labels are used.
        auto axis = [&](bool isX, int count, QStringList &labels, QStringList &oldLabels, QString &units, QString &change) {
            labels.clear();
            oldLabels.clear();
            change.clear();
            const QString st = (isX ? def->XScaleTypeList.value(i) : def->YScaleTypeList.value(i)).trimmed();
            units = (isX ? def->XScaleUnitsList.value(i) : def->YScaleUnitsList.value(i)).trimmed();
            if (count <= 1)
                return;
            if (st.startsWith("Static"))
            {
                labels = def->XScaleStaticDataList.value(i).split(",");
                for (QString &l : labels) l = l.trimmed();
                oldLabels = labels;
                return;
            }
            R36SRomScale ax = isX ? r36sRomScale(def->XScaleAddressList.value(i), def->XScaleStorageTypeList.value(i), def->XScaleEndianList.value(i),
                                                 def->XScaleStartPosList.value(i), def->XScaleIntervalList.value(i), def->XScaleFromByteList.value(i),
                                                 units, def->XScaleFormatList.value(i), count)
                                  : r36sRomScale(def->YScaleAddressList.value(i), def->YScaleStorageTypeList.value(i), def->YScaleEndianList.value(i),
                                                 def->YScaleStartPosList.value(i), def->YScaleIntervalList.value(i), def->YScaleFromByteList.value(i),
                                                 units, def->YScaleFormatList.value(i), count);
            if (!ax.ok)
                return;
            QStringList pts;
            int nChanged = 0;
            for (int j = 0; j < count; j++)
            {
                double a = 0, b = 0;
                bool ga = r36sRomValue(v1, ax, j, wrx02, a), gb = r36sRomValue(v2, ax, j, wrx02, b);
                labels << (gb ? r36sRomNum(b, ax.dec) : QString("?"));
                oldLabels << (ga ? r36sRomNum(a, ax.dec) : QString("?"));
                if (r36sRomCellChanged(v1, v2, ax, j, wrx02, &known) && ga && gb)
                {
                    nChanged++;
                    if (pts.size() < 8)
                        pts << QString("point %1: %2 -> %3").arg(j + 1).arg(r36sRomNum(a, ax.dec), r36sRomNum(b, ax.dec));
                }
            }
            if (nChanged > 0)
                change = QString("  %1 axis%2 changed: %3 of %4 points (%5%6). Cells below are compared by position.")
                             .arg(isX ? "X" : "Y").arg(units.isEmpty() ? QString() : " (" + units + ")")
                             .arg(nChanged).arg(count).arg(pts.join(", ")).arg(nChanged > pts.size() ? ", ..." : "");
        };
        QStringList xl, yl, xlOld, ylOld;
        QString xu, yu, xChange, yChange;
        axis(true, xs, xl, xlOld, xu, xChange);
        axis(false, ys, yl, ylOld, yu, yChange);
        for (int k = xl.size(); k < xs; k++) xl << QString("#%1").arg(k + 1);   // no axis in the definition: by position
        for (int k = yl.size(); k < ys; k++) yl << QString("#%1").arg(k + 1);
        for (int k = xlOld.size(); k < xs; k++) xlOld << xl.value(k);
        for (int k = ylOld.size(); k < ys; k++) ylOld << yl.value(k);
 
        // Cells
        QVector<char> ch(xs * ys, 0);
        QVector<double> o(xs * ys, 0), nw(xs * ys, 0);
        int nCh = 0;
        double dLo = 0, dHi = 0, dSum = 0;
        for (int j = 0; j < xs * ys; j++)
        {
            double a = 0, b = 0;
            const bool ga = r36sRomValue(v1, data, j, wrx02, a), gb = r36sRomValue(v2, data, j, wrx02, b);
            o[j] = a;                          // every cell: the full tables at the end of the file
            nw[j] = b;
            if (!r36sRomCellChanged(v1, v2, data, j, wrx02, &known) || !ga || !gb)
                continue;
            ch[j] = 1;
            double d = b - a;
            dLo = nCh ? qMin(dLo, d) : d;
            dHi = nCh ? qMax(dHi, d) : d;
            dSum += d;
            nCh++;
        }
        if (nCh == 0 && xChange.isEmpty() && yChange.isEmpty())
            continue;
        tables++;
        tableNames << name;
        const QString u = data.units.isEmpty() ? QString() : " " + data.units;
 
        // Full table, before and after, comma separated (for the PC Calibrator / a spreadsheet later)
        {
            full << "" << "[" + name + "]";
            full << "type = " + QString(xs * ys == 1 ? "1D" : (ys == 1 || xs == 1 ? "2D" : "3D"));
            if (xs * ys > 1)
                full << QString("size = %1 x %2   (columns x rows)").arg(xs).arg(ys);
            full << "units = " + data.units;
            if (xs > 1) full << "x axis = " + xu;
            if (ys > 1) full << "y axis = " + yu;
            auto table = [&](const QStringList &xlab, const QStringList &ylab, const QVector<double> &v) -> QStringList {
                QStringList rowsOut;
                if (xs * ys == 1)
                {
                    rowsOut << r36sRomNum(v[0], data.dec);
                    return rowsOut;
                }
                if (ys == 1 || xs == 1)            // 2D: axis row, then the values
                {
                    const QStringList &lab = ys == 1 ? xlab : ylab;
                    QStringList a, b;
                    a << (ys == 1 ? xu : yu);
                    b << data.units;
                    for (int j = 0; j < xs * ys; j++) { a << lab.value(j); b << r36sRomNum(v[j], data.dec); }
                    rowsOut << a.join(",") << b.join(",");
                    return rowsOut;
                }
                QStringList hdr;                   // 3D: x axis across, y axis down
                hdr << yu + " \\ " + xu;
                for (int x = 0; x < xs; x++) hdr << xlab.value(x);
                rowsOut << hdr.join(",");
                for (int y = 0; y < ys; y++)
                {
                    QStringList r;
                    r << ylab.value(y);
                    for (int x = 0; x < xs; x++) r << r36sRomNum(v[y * xs + x], data.dec);
                    rowsOut << r.join(",");
                }
                return rowsOut;
            };
            if (xs * ys == 1)
            {
                full << "before = " + table(xlOld, ylOld, o).value(0);
                full << "after = " + table(xl, yl, nw).value(0);
            }
            else
            {
                full << "before:" << table(xlOld, ylOld, o);
                full << "after:" << table(xl, yl, nw);
            }
        }
 
        if (xs * ys == 1)                      // 1D: one line
        {
            ones << (name + ":").leftJustified(nameW + 2) + r36sRomNum(o[0], data.dec) + " -> " + r36sRomNum(nw[0], data.dec) + u;
            continue;
        }
        const bool is2D = ys == 1 || xs == 1;
        more << "";
        if (nCh == 0)
            more << name + ": only the axis changed";
        else
            {
            const QString lo = r36sRomNum(dLo, data.dec, true), hi = r36sRomNum(dHi, data.dec, true);
            if (lo == hi)                      // every changed cell moved the same: "all +11.95"
                more << QString("%1: %2 of %3 %4 changed (all %5%6)").arg(name).arg(nCh).arg(xs * ys)
                            .arg(is2D ? "points" : "cells").arg(lo, u);
            else
                more << QString("%1: %2 of %3 %4 changed (%5 to %6%7, average %8)").arg(name).arg(nCh).arg(xs * ys)
                            .arg(is2D ? "points" : "cells")
                            .arg(lo, hi, u, r36sRomNum(dSum / nCh, data.dec < 0 ? -1 : data.dec + 1, true));
        }
        if (!xChange.isEmpty()) more << xChange;
        if (!yChange.isEmpty()) more << yChange;
        if (nCh == 0)
            continue;
        const bool most = nCh * 2 > xs * ys;   // most of it changed (e.g. a new map): the summary is enough
 
        if (is2D)
        {
            const QStringList &lab = ys == 1 ? xl : yl;
            const QString &lu = ys == 1 ? xu : yu;
            if (most)
                continue;
            for (int j = 0; j < xs * ys; j++)
                if (ch[j])
                    more << "  " + lab.value(j, QString("#%1").arg(j + 1)) + (lu.isEmpty() ? QString() : " " + lu) + ": " +
                            r36sRomNum(o[j], data.dec) + " -> " + r36sRomNum(nw[j], data.dec) + u;
            continue;
        }
 
        // 3D: where, then the change grid of only the rows / columns that changed
        QList<int> rows, cols;
        for (int y = 0; y < ys; y++)
            for (int x = 0; x < xs; x++)
                if (ch[y * xs + x])
                {
                    if (!rows.contains(y)) rows << y;
                    if (!cols.contains(x)) cols << x;
                }
        std::sort(rows.begin(), rows.end());
        std::sort(cols.begin(), cols.end());
        auto range = [](const QStringList &lab, const QList<int> &idx, const QString &unit) -> QString {
            QString a = lab.value(idx.first(), "?"), b = lab.value(idx.last(), "?");
            return (a == b ? a : a + "-" + b) + (unit.isEmpty() ? QString() : " " + unit);
        };
        more << "  where: " + range(yl, rows, yu) + ", " + range(xl, cols, xu);
        if (most)
            continue;
        if (cols.size() > 16 || rows.size() > 24)
        {
            more << "  (the changed part is too big to print here)";
            continue;
        }
        more << QString("  change (new minus old)%1:").arg(yu.isEmpty() && xu.isEmpty() ? QString()
                                                          : "  rows " + (yu.isEmpty() ? QString("-") : yu) + ", columns " + (xu.isEmpty() ? QString("-") : xu));
        int w = 5, rw = 4;
        for (int c : cols) w = qMax(w, xl.value(c, "?").size());
        for (int r : rows) rw = qMax(rw, yl.value(r, "?").size());
        for (int r : rows)
            for (int c : cols)
                if (ch[r * xs + c])
                    w = qMax(w, r36sRomNum(nw[r * xs + c] - o[r * xs + c], data.dec, true).size());
        QString line = "  " + QString(rw, ' ');
        for (int c : cols) line += " " + xl.value(c, "?").rightJustified(w + 1);
        more << line;
        for (int r : rows)
        {
            line = "  " + yl.value(r, "?").leftJustified(rw);
            for (int c : cols)
            {
                int j = r * xs + c;
                line += " " + (ch[j] ? r36sRomNum(nw[j] - o[j], data.dec, true) : QString(".")).rightJustified(w + 1);
            }
            more << line;
        }
    }
 
    // Bytes changed outside every table of the definition (not the checksums)
    QStringList ranges;
    for (int p = 0; p < v2.size(); p++)
    {
        if (v1.at(p) == v2.at(p) || known.at(p) || checksum.value(p))
            continue;
        int q = p;
        while (q + 1 < v2.size() && v1.at(q + 1) != v2.at(q + 1) && !known.at(q + 1) && !checksum.value(q + 1))
            q++;
        outsideBytes += q - p + 1;
        if (ranges.size() < 10)
            ranges << ("0x" + QString::number(p, 16).toUpper() + (p == q ? QString() : "-0x" + QString::number(q, 16).toUpper()));
        p = q;
    }
 
    QStringList out = head;
    if (tables == 0 && outsideBytes == 0)
        out << "No changes in the tables of the definition.";
    else
        out << QString("%1 table%2 changed%3").arg(tables).arg(tables == 1 ? "" : "s")
                   .arg(tableNames.isEmpty() ? QString() : ": " + tableNames.join(", "));
    if (!ones.isEmpty())
    {
        out << "" << "-- Single values --";
        out << ones;
    }
    if (!more.isEmpty())
    {
        out << "" << "-- Tables (\".\" = unchanged) --";
        out << more;
    }
    if (outsideBytes > 0)
        out << "" << QString("WARNING: %1 byte%2 changed outside known tables (%3%4). A table missing from the definition, or a patch?")
                        .arg(outsideBytes).arg(outsideBytes == 1 ? "" : "s").arg(ranges.join(", ")).arg(ranges.size() >= 10 ? ", ..." : "");
    if (!full.isEmpty())
    {
        out << "" << "" << "== Full tables, before and after (comma separated; 3D: x axis across, y axis down) ==";
        out << full;
    }
    return out.join("\n") + "\n";
}
 
// oldPath / oldRom = the file it came from; beforeChecksum = the ROM data before the checksum
// correction; def->FullRomData = what was written. resave = a plain Save over a ROM that already
// has a change log: its lines are replaced, and the status bar says so (no message window).
static void r36sRomChangeLogWrite(QWidget *parent, const FileActions::EcuCalDefStructure *def, const QString &oldPath,
                                  const QByteArray &oldRom, const QByteArray &beforeChecksum, const QString &newPath,
                                  bool resave, const QVector<int> &knownChecksum = QVector<int>())
{
    if (!def || oldRom.isEmpty() || QFileInfo(newPath).size() != def->FullRomData.size())
        return;                                // nothing to compare with, or the save didn't happen
    const QFileInfo nf(newPath), of(oldPath);
    if (nf.absoluteFilePath() == of.absoluteFilePath())
        return;                                // saved over the file it came from
    const QByteArray &v2 = def->FullRomData;
    QVector<char> checksum(v2.size(), 0);
    for (int p = 0; p < v2.size() && p < beforeChecksum.size(); p++)
        if (v2.at(p) != beforeChecksum.at(p))
            checksum[p] = 1;
    // R36S: checksum bytes written by earlier saves of this ROM (the "Checksum bytes:" line of its
    // change log). A plain Save only sees what the checksum fix changes this time; a byte it changed
    // at an earlier save would otherwise show up as "changed outside known tables".
    for (int p : knownChecksum)
        if (p >= 0 && p < v2.size())
            checksum[p] = 1;
 
    int tables = 0, outside = 0;
    QStringList names;
    QString text = r36sRomChangeText(def, oldRom, v2, checksum, of.fileName(), nf.fileName(), tables, names, outside);
    // R36S: remember the checksum bytes in the header, as ranges ("0xFFB8A-0xFFB8B"), for the next plain Save
    {
        QStringList ranges;
        for (int p = 0; p < checksum.size(); p++)
        {
            if (!checksum.at(p))
                continue;
            int q = p;
            while (q + 1 < checksum.size() && checksum.at(q + 1))
                q++;
            ranges << ("0x" + QString::number(p, 16).toUpper() + (q == p ? QString() : "-0x" + QString::number(q, 16).toUpper()));
            p = q;
        }
        const int headEnd = text.indexOf("\n\n");
        if (!ranges.isEmpty() && headEnd >= 0)
            text.insert(headEnd, "\nChecksum bytes: " + ranges.join(","));
    }
    const QString logName = nf.completeBaseName() + "_changes.txt";
    QSaveFile f(nf.absolutePath() + "/" + logName);
    bool wrote = f.open(QIODevice::WriteOnly | QIODevice::Text);
    if (wrote)
    {
        f.write(text.toUtf8());
        wrote = f.commit();
    }
 
    // The car's notes (Tune Manager's about.txt), kept short: the same heading Tune Manager makes, the
    // names of the tables that changed, the details file, and "Note: " to type the why in later
    static const QRegularExpression vre("_V(\\d+)_");
    QString vNew = vre.match(nf.fileName()).captured(1), vOld = vre.match(of.fileName()).captured(1);
    const QString since = vOld.isEmpty() ? of.fileName() : "V" + vOld;
    QStringList noteLines;
    QString summary;
    if (tables < 0)
    {
        summary = "not compared with " + of.fileName() + " (not the same size)";
        noteLines << summary;
    }
    else if (tables == 0 && outside == 0)
    {
        summary = "no table changes since " + since;
        noteLines << summary;
    }
    else
    {
        summary = QString("%1 table%2 changed since %3").arg(tables).arg(tables == 1 ? "" : "s").arg(since);
        // every name on its own line, under the first one; a long name is cut with "..." so it never
        // wraps in Tune Manager's small notes box (the full names are in the details file)
        for (int k = 0; k < names.size(); k++)
        {
            QString nm = names.at(k);
            if (nm.size() > 38)
                nm = nm.left(35) + "...";
            noteLines << (k == 0 ? QString("Changed: ") : QString(9, ' ')) + nm;
        }
        if (outside > 0)
        {
            noteLines << QString("WARNING: %1 bytes changed outside known tables").arg(outside);
            summary += QString(", %1 bytes outside known tables").arg(outside);
        }
    }
    noteLines << "see " + logName << "Note: " << "";   // blank line before the older entries
    bool noted = false;
    // The car this ROM belongs to: <car>/roms/<rom>.bin, with <car>/car.ini (Tune Manager's car folder);
    // else the active car FastECU was started with (FASTECU_FILES)
    QDir carDir = nf.absoluteDir();
    if (carDir.dirName() == "roms")
        carDir.cdUp();
    if (!carDir.exists("car.ini"))
        carDir = QDir(R36S_FILES_DIR);
    if (carDir.exists("car.ini"))
    {
        const QString notesPath = carDir.filePath("about.txt");
        QString notes;
        QFile in(notesPath);
        if (in.open(QIODevice::ReadOnly | QIODevice::Text))
            notes = QString::fromUtf8(in.readAll());
        else
            notes = "== " + carDir.dirName() + " ==\n\n== BUILD ==\nTurbo:\nInjectors:\nFuel:\nMAF:\nMods:\n\n== CHANGE LOG ==\n";
        in.close();
        QStringList lines = notes.split('\n');
        int at = -1;
        for (int k = 0; k < lines.size(); k++)
            if (lines.at(k).trimmed().startsWith("--") && lines.at(k).contains(nf.fileName()))
            {
                at = k;                        // this ROM's heading (Tune Manager's, or from an earlier save)
                break;
            }
        if (at < 0)
        {
            int log = -1;
            for (int k = 0; k < lines.size(); k++)
                if (lines.at(k).trimmed().startsWith("== CHANGE LOG"))
                    log = k;
            if (log < 0)
            {
                while (!lines.isEmpty() && lines.last().trimmed().isEmpty())
                    lines.removeLast();
                lines << "" << "== CHANGE LOG ==";
                log = lines.size() - 1;
            }
            // like Tune Manager's heading, without the date (it is in the name): fits the small notes box
            lines.insert(log + 1, "-- " + (vNew.isEmpty() ? QString() : "V" + vNew + "  ") + nf.fileName() + " --");
            at = log + 1;
        }
        // An earlier save already wrote this ROM's lines: replace them (from under the heading down to
        // its "see <name>_changes.txt" line). The "Note:" line, what you typed and the blank line stay.
        int see = -1;
        for (int k = at + 1; k < lines.size(); k++)
        {
            const QString t = lines.at(k).trimmed();
            if (t.startsWith("--") || t.startsWith("=="))
                break;                         // the next entry
            if (t == "see " + logName)
            {
                see = k;
                break;
            }
        }
        int add = noteLines.size();
        if (see > at)
        {
            for (int k = see; k > at; k--)
                lines.removeAt(k);
            add -= 2;                          // keep the old "Note: ..." line and the blank line
        }
        for (int k = 0; k < add; k++)   // indented under the heading (the blank line stays blank)
            lines.insert(at + 1 + k, noteLines.at(k).isEmpty() ? QString() : "   " + noteLines.at(k));
        QSaveFile out(notesPath);
        if (out.open(QIODevice::WriteOnly | QIODevice::Text))
        {
            out.write(lines.join("\n").toUtf8());
            noted = out.commit();
        }
    }
    if (resave)
    {
        if (QMainWindow *mw = qobject_cast<QMainWindow *>(parent))
            mw->statusBar()->showMessage("Saved. Change log: " + summary +
                                         (wrote ? QString() : "  (could not write " + logName + ")"), 8000);
        return;
    }
    QString msg = "Saved " + nf.fileName() + "\n\n" + summary + "\ndetails: " + logName;
    if (!wrote)
        msg += "\n\nCould not write " + logName;
    else if (noted)
        msg += "\n\nIn the car's notes too: type the why after \"Note:\" (Tune Manager > Notes).";
    QMessageBox::information(parent, "Save calibration as", msg + "\n\nY (Enter) = OK");
}

// Called by MainWindow::save_calibration_file_as() after the new file is written.
void r36sRomChangeLog(QWidget *parent, const FileActions::EcuCalDefStructure *def, const QString &oldPath,
                      const QByteArray &oldRom, const QByteArray &beforeChecksum, const QString &newPath)
{
    r36sRomChangeLogWrite(parent, def, oldPath, oldRom, beforeChecksum, newPath, false);
}

// Called by MainWindow::save_calibration_file() after a plain Save over path. If that ROM has a
// change log (it was made with Save calibration as), compare it again with the file in the log's
// "From:" line (in the same folder), so the log and the notes entry show everything since then.
// No change log yet: nothing happens (as before).
void r36sRomChangeLogResave(QWidget *parent, const FileActions::EcuCalDefStructure *def,
                            const QByteArray &beforeChecksum, const QString &path)
{
    if (!def || path.isEmpty())
        return;
    const QFileInfo nf(path);
    QFile log(nf.absolutePath() + "/" + nf.completeBaseName() + "_changes.txt");
    if (!log.open(QIODevice::ReadOnly | QIODevice::Text))
        return;
    QString from;
    QVector<int> knownChecksum;                // R36S: "Checksum bytes:" line of the earlier save
    while (!log.atEnd())
    {
        const QString line = QString::fromUtf8(log.readLine()).trimmed();
        if (line.startsWith("From:"))
        {
            from = line.mid(5).trimmed();
            int cut = from.indexOf("   (");     // "   (the file the ROM was opened from ...)"
            if (cut >= 0)
                from = from.left(cut).trimmed();
        }
        else if (line.startsWith("Checksum bytes:"))
        {
            for (const QString &r : line.mid(15).split(',', Qt::SkipEmptyParts))
            {
                bool ok1 = false, ok2 = false;
                const QStringList ab = r.trimmed().split('-');
                int a = ab.value(0).trimmed().toInt(&ok1, 16);
                int b = ab.size() > 1 ? ab.value(1).trimmed().toInt(&ok2, 16) : a;
                if (!ok1 || (ab.size() > 1 && !ok2) || b < a || b - a > 4096)
                    continue;
                for (int p = a; p <= b; p++)
                    knownChecksum << p;
            }
        }
        if (line.isEmpty())
            break;                             // end of the header
    }
    log.close();
    QMainWindow *mw = qobject_cast<QMainWindow *>(parent);
    if (from.isEmpty() || from == nf.fileName())
        return;
    const QString oldPath = nf.absolutePath() + "/" + from;
    QFile old(oldPath);
    if (!old.open(QIODevice::ReadOnly))
    {
        if (mw)
            mw->statusBar()->showMessage("Saved. Change log NOT updated: " + from + " is not in this folder any more", 8000);
        return;
    }
    const QByteArray oldRom = old.readAll();
     r36sRomChangeLogWrite(parent, def, oldPath, oldRom, beforeChecksum, path, true, knownChecksum);
}
// ===== end R36S ROM change log =====

// Edit one math line (Name | formula | unit). names = values it can use.
// test(formula, ok) = the result line shown under the formula. taken = names it can't have.
// Returns false on Cancel.
static bool r36sMathEdit(QWidget *parent, QString &line, const QStringList &names, const QStringList &taken,
                         const std::function<QString(const QString &, bool &)> &test)
{
    R36SMathChannel m = r36sMathParse(line);
    QDialog dlg(parent);
    dlg.setWindowTitle(line.isEmpty() ? "New math channel" : "Edit math channel");
    QVBoxLayout *lay = new QVBoxLayout(&dlg);
    QFormLayout *form = new QFormLayout;
 
    QLineEdit *name = new QLineEdit(m.name == r36sMathNameFromFormula(m.formula) ? QString() : m.name);
    name->setPlaceholderText("blank = the formula");
    QLineEdit *formula = new QLineEdit(m.formula);
    formula->setPlaceholderText("pick below, or type  [Value] + [Value] * 2");
    QComboBox *valueBox = new QComboBox;
    valueBox->addItems(names);
    QPushButton *addValue = new QPushButton("Add value");
    QHBoxLayout *valueRow = new QHBoxLayout;
    valueRow->addWidget(valueBox, 1);
    valueRow->addWidget(addValue);
    QHBoxLayout *signRow = new QHBoxLayout;
    QList<QPair<QString, QString> > signs = { {"+", "+"}, {"-", "-"}, {"x", "*"}, {"/", "/"}, {"(", "("}, {")", ")"} };
    QList<QPushButton *> signButtons;
    for (const QPair<QString, QString> &s : signs)
    {
        QPushButton *b = new QPushButton(s.first);
        b->setMinimumWidth(34);
        b->setProperty("token", s.second);
        signRow->addWidget(b);
        signButtons << b;
    }
    QPushButton *removeLast = new QPushButton("Remove last");
    signRow->addWidget(removeLast);
    R36SNumberBox *number = new R36SNumberBox;   // R36S: Up/Down change the digit at the cursor; any number can be typed on the PC
    number->setRange(0, 999999);
    number->setNumber(14.7);
    QComboBox *presets = new QComboBox;   // common numbers: picking one puts it in the number box
    presets->addItems(QStringList() << "14.7" << "100" << "1000" << "2" << "0.5" << "60" << "1.8" << "32"
                                    << "0.0581" << "6.89476" << "14.696" << "9.765" << "1" << "10");
    r36sNarrowCombo(presets, 6);
    QObject::connect(presets, QOverload<int>::of(&QComboBox::activated), number, [number, presets](int) {
        number->setNumber(presets->currentText().toDouble());
    });
    QPushButton *addNumber = new QPushButton("Add number");
    QHBoxLayout *numberRow = new QHBoxLayout;
    numberRow->addWidget(number, 1);
    numberRow->addWidget(presets);
    numberRow->addWidget(addNumber);
    QComboBox *unit = new QComboBox;
    unit->setEditable(true);
    unit->addItems(QStringList() << "" << "AFR" << "lambda" << "%" << "psi" << "kPa" << "ratio" << "g/rev"
                                 << "deg" << "F" << "C" << "V" << "rpm" << "ms" << "g/s");
    unit->setCurrentText(m.unit);
    QLabel *result = new QLabel;
    result->setWordWrap(true);
 
    // R36S: Keyboard... = type the name with the D-pad (starts from the formula name when Name is blank)
    QPushButton *nameKeys = new QPushButton("Keyboard...");
    nameKeys->setAutoDefault(false);
    QHBoxLayout *nameRow = new QHBoxLayout;
    nameRow->addWidget(name, 1);
    nameRow->addWidget(nameKeys);
    QObject::connect(nameKeys, &QPushButton::clicked, &dlg, [=]() {
        QString t = name->text().isEmpty() ? r36sMathNameFromFormula(formula->text()) : name->text();
        if (r36sKeyboardText(name, "Name", t))
            name->setText(t);
    });
    form->addRow("Name", nameRow);
    form->addRow("Formula", formula);
    form->addRow("Value", valueRow);
    form->addRow("Sign", signRow);
    form->addRow("Number", numberRow);
    form->addRow("Unit", unit);
    lay->addLayout(form);
    lay->addWidget(result);
    QLabel *keys = new QLabel("Y (Enter) = OK    B (Esc) = Cancel    Select (Space) = press the highlighted button");
    keys->setWordWrap(true);
    lay->addWidget(keys);
    QDialogButtonBox *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    lay->addWidget(buttons);
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
 
    // Put a value / sign / number where the cursor (the "I") is in the formula, not always at the end.
    // A cursor inside a [value] is moved to just after it, so a name is never split.
    auto add = [formula](const QString &token) {
        QString t = formula->text();
        int at = qBound(0, formula->cursorPosition(), t.size());
        int open = t.lastIndexOf('[', at - 1), close = t.lastIndexOf(']', at - 1);
        if (open > close)                                   // inside [ ... ]
        {
            int end = t.indexOf(']', at);
            at = end < 0 ? t.size() : end + 1;
        }
        QString left = t.left(at), right = t.mid(at);
        QString ins = token;
        if (!left.isEmpty() && !left.endsWith(' ')) ins.prepend(' ');
        if (!right.isEmpty() && !right.startsWith(' ')) ins.append(' ');
        formula->setText(left + ins + right);
        formula->setCursorPosition(left.size() + ins.size());
    };
    QObject::connect(addValue, &QPushButton::clicked, &dlg, [=]() {
        if (valueBox->currentIndex() >= 0) add("[" + valueBox->currentText() + "]");
    });
    QObject::connect(addNumber, &QPushButton::clicked, &dlg, [=]() {
        number->interpretText();   // a number typed on the PC
        add(number->text().trimmed());
    });
    for (QPushButton *b : signButtons)
        QObject::connect(b, &QPushButton::clicked, &dlg, [=]() { add(b->property("token").toString()); });
    // Remove the value / number / sign just left of the cursor
    QObject::connect(removeLast, &QPushButton::clicked, &dlg, [=]() {
        QString all = formula->text();
        int at = qBound(0, formula->cursorPosition(), all.size());
        QString t = all.left(at), right = all.mid(at);
        while (t.endsWith(' ')) t.chop(1);
        if (t.endsWith(']') && t.lastIndexOf('[') >= 0)
            t = t.left(t.lastIndexOf('['));                       // a whole [value]
        else if (!t.isEmpty() && (t.at(t.size() - 1).isDigit() || t.at(t.size() - 1) == '.'))
        {
            int i = t.size();
            while (i > 0 && (t.at(i - 1).isDigit() || t.at(i - 1) == '.')) i--;
            t = t.left(i);                                        // a whole number
        }
        else
            t.chop(1);                                            // a sign
        while (t.endsWith(' ')) t.chop(1);
        while (right.startsWith(' ')) right.remove(0, 1);
        QString joined = t.isEmpty() || right.isEmpty() ? t + right : t + " " + right;
        formula->setText(joined);
        formula->setCursorPosition(t.size() + (t.isEmpty() || right.isEmpty() ? 0 : 1));
    });

 
    // The result on the open log, and whether OK can be pressed
    auto check = [=]() {
        bool ok = false;
        QString f = formula->text().trimmed();
        QString text = f.isEmpty() ? QString("Pick a value to start.") : test(f, ok);
        QString n = r36sMathCleanName(name->text().isEmpty() ? r36sMathNameFromFormula(f) : name->text());
        bool clash = !n.isEmpty() && taken.contains(n, Qt::CaseInsensitive);
        if (clash)
            text = "The name \"" + n + "\" is already a logged value or another math channel: give it a Name.";
        result->setText(text);
        result->setStyleSheet(ok && !clash ? "color: #1a7f37;" : "color: #b42318;");
        buttons->button(QDialogButtonBox::Ok)->setEnabled(!f.isEmpty() && !n.isEmpty() && !clash);
    };
    QObject::connect(formula, &QLineEdit::textChanged, &dlg, check);
    QObject::connect(name, &QLineEdit::textChanged, &dlg, check);
    check();
    valueBox->setFocus();
 
    if (dlg.exec() != QDialog::Accepted)
        return false;
    QString f = formula->text().simplified();
    QString n = r36sMathCleanName(name->text().isEmpty() ? r36sMathNameFromFormula(f) : name->text());
    QString u = unit->currentText().trimmed().remove('|').remove(',');
    line = n + " | " + f + (u.isEmpty() ? QString() : " | " + u);
    return true;
}
 
// The Math window: every math line, and whether it works on this log. row = the marker's row.
// Returns true when the math lines were changed and saved; lastName = the one last added / edited.
static bool r36sCsvMathWindow(QWidget *parent, const R36SCsvData &d, int row, QString &lastName)
{
    QStringList lines = r36sMathFileLines(d.path);
    const QStringList base = d.names.mid(0, d.baseCols);
 
    QDialog dlg(parent);
    dlg.setWindowTitle("Math channels - " + r36sFormulaId(r36sCsvLogId(d.path)));
    QVBoxLayout *lay = new QVBoxLayout(&dlg);
    QLabel *about = new QLabel("The same math channels as Logger Setup > Math, kept per ECU ID in log_setups/" +
    r36sFormulaId(r36sCsvLogId(d.path)) + "_Formula.txt. Saved here, they show in this "
                               "viewer now and in the logger the next time Logging starts.");
    about->setWordWrap(true);
    lay->addWidget(about);
    QListWidget *list = new QListWidget;
    lay->addWidget(list, 1);
    QHBoxLayout *row1 = new QHBoxLayout;
    QPushButton *bNew = new QPushButton("New");
    QPushButton *bEdit = new QPushButton("Edit");
    QPushButton *bDelete = new QPushButton("Delete");
    QPushButton *bUp = new QPushButton("Move up");
    QPushButton *bDown = new QPushButton("Move down");
    for (QPushButton *b : { bNew, bEdit, bDelete, bUp, bDown })
    {
        b->setAutoDefault(false);
        row1->addWidget(b);
    }
    lay->addLayout(row1);
    QLabel *keys = new QLabel("On the list: Y (Enter) = Edit, X (right-click / Delete) = Delete.  "
                              "On a button: Select (Space) = press it, Y (Enter) = Save.  B (Esc) = Cancel");
    keys->setWordWrap(true);
    lay->addWidget(keys);
    QDialogButtonBox *buttons = new QDialogButtonBox(QDialogButtonBox::Save | QDialogButtonBox::Cancel);
    lay->addWidget(buttons);
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
 
    auto fill = [&](int select) {
        QStringList names = base, why;
        r36sCsvMathPlan(lines, names, why);
        list->clear();
        for (int i = 0; i < lines.size(); i++)
        {
            R36SMathChannel m = r36sMathParse(lines.at(i));
            QString text = m.name + "  =  " + m.formula + (m.unit.isEmpty() ? QString() : "   [" + m.unit + "]");
            QString w = why.value(i);
            text += "\n      " + (w.isEmpty() ? QString("works on this log") : w);
            QListWidgetItem *it = new QListWidgetItem(text, list);
            it->setForeground(w.isEmpty() ? QColor("#1a7f37") : QColor("#9a6700"));
        }
        if (lines.isEmpty())
            new QListWidgetItem("(no math channels yet: press New)", list);
        list->setCurrentRow(qBound(0, select, qMax(0, list->count() - 1)));
        bool any = !lines.isEmpty();
        bEdit->setEnabled(any);
        bDelete->setEnabled(any);
        bUp->setEnabled(any);
        bDown->setEnabled(any);
    };
 
    // What line i may use: the log's columns and the math lines above it
    auto usable = [&](int i, QStringList &taken) {
        QStringList names = base, why;
        r36sCsvMathPlan(lines.mid(0, i), names, why);
        taken = base;                                  // a math name can't be a logged value...
        for (int k = 0; k < lines.size(); k++)        // ...or another math channel
            if (k != i)
                taken << r36sMathParse(lines.at(k)).name;
        if (i < lines.size())
            taken.removeAll(r36sMathParse(lines.at(i)).name);
        return names;
    };
 
    // The result of a formula on this log: at the marker, and min / max over the log
    auto tester = [&d, row](const QStringList &names) {
        return [&d, row, names](const QString &formula, bool &ok) -> QString {
            ok = false;
            QHash<QString, int> refs;
            QStringList missing;
            static const QRegularExpression nameRe("\\[([^\\]]*)\\]");
            QRegularExpressionMatchIterator it = nameRe.globalMatch(formula);
            while (it.hasNext())
            {
                QString n = it.next().captured(1).trimmed();
                int k = -1;
                for (int j = 0; j < names.size() && k < 0; j++)
                    if (names.at(j).compare(n, Qt::CaseInsensitive) == 0)
                        k = d.names.indexOf(names.at(j));
                if (k < 0)
                    missing << "[" + n + "]";
                else
                    refs.insert(n.toLower(), k);
            }
            if (!missing.isEmpty())
                return "Not in this log: " + missing.join(", ") +
                       ". It still works while logging if the ECU / Arduino has that value.";
            if (d.rows() == 0)
            {
                ok = true;
                return "No rows in this log to test with.";
            }
            auto at = [&](int r, bool &good) {
                std::function<double(const QString &, bool &)> lookup = [&](const QString &n, bool &g) {
                    int k = refs.value(n.trimmed().toLower(), -1);
                    g = k >= 0 && r < d.cols.at(k).size();
                    return g ? double(d.cols.at(k).at(r)) : 0.0;
                };
                return r36sEvalMath(formula, lookup, good);
            };
            double lo = DBL_MAX, hi = -DBL_MAX;
            int good = 0;
            for (int r = 0; r < d.rows(); r++)
            {
                bool g = false;
                double v = at(r, g);
                if (!g) continue;
                good++;
                lo = qMin(lo, v);
                hi = qMax(hi, v);
            }
            if (good == 0)
                return "Can't work this out: check the brackets and signs (or it divides by zero).";
            ok = true;
            bool g = false;
            double now = at(qBound(0, row, d.rows() - 1), g);
            return QString("At the marker: %1     min %2     max %3   (this log)")
                .arg(g ? QString::number(now, 'g', 6) : QString("--"))
                .arg(QString::number(lo, 'g', 6)).arg(QString::number(hi, 'g', 6));
        };
    };
 
    bool changed = false;
    auto editAt = [&](int i) {                         // i == lines.size(): a new line
        QStringList taken;
        QStringList names = usable(i, taken);
        QString line = i < lines.size() ? lines.at(i) : QString();
        if (!r36sMathEdit(&dlg, line, names, taken, tester(names)))
            return;
        if (i < lines.size()) lines[i] = line;
        else lines << line;
        lastName = r36sMathParse(line).name;
        changed = true;
        fill(i);
    };
    auto deleteAt = [&](int i) {
        if (i < 0 || i >= lines.size())
            return;
        QMessageBox q(QMessageBox::Question, "Delete math channel",
                      "Delete " + r36sMathParse(lines.at(i)).name + "?\n\nY (Enter) = Yes    B (Esc) = No",
                      QMessageBox::Yes | QMessageBox::No, &dlg);
        q.setDefaultButton(QMessageBox::Yes);
        if (q.exec() != QMessageBox::Yes)
            return;
        lines.removeAt(i);
        changed = true;
        fill(i);
    };
    auto moveAt = [&](int i, int by) {
        int j = i + by;
        if (i < 0 || j < 0 || i >= lines.size() || j >= lines.size())
            return;
        lines.move(i, j);
        changed = true;
        fill(j);
    };
    QObject::connect(bNew, &QPushButton::clicked, &dlg, [&]() { editAt(lines.size()); });
    QObject::connect(bEdit, &QPushButton::clicked, &dlg, [&]() { editAt(list->currentRow()); });
    QObject::connect(bDelete, &QPushButton::clicked, &dlg, [&]() { deleteAt(list->currentRow()); });
    QObject::connect(bUp, &QPushButton::clicked, &dlg, [&]() { moveAt(list->currentRow(), -1); });
    QObject::connect(bDown, &QPushButton::clicked, &dlg, [&]() { moveAt(list->currentRow(), 1); });
    // Y (Enter) on the list = Edit (New when the list is empty); a double-click too
    auto editCurrent = [&]() { if (lines.isEmpty()) editAt(0); else editAt(list->currentRow()); };
    for (int k : { int(Qt::Key_Return), int(Qt::Key_Enter) })
    {
        QShortcut *enter = new QShortcut(QKeySequence(k), list, nullptr, nullptr, Qt::WidgetShortcut);
        QObject::connect(enter, &QShortcut::activated, &dlg, editCurrent);
    }
    QObject::connect(list, &QListWidget::itemDoubleClicked, &dlg, editCurrent);
    // X (right-click) or the Delete key on a line = Delete
    list->setContextMenuPolicy(Qt::CustomContextMenu);
    QObject::connect(list, &QListWidget::customContextMenuRequested, &dlg, [&]() { deleteAt(list->currentRow()); });
    QShortcut *del = new QShortcut(QKeySequence::Delete, list, nullptr, nullptr, Qt::WidgetShortcut);
    QObject::connect(del, &QShortcut::activated, &dlg, [&]() { deleteAt(list->currentRow()); });
 
    fill(0);
    list->setFocus();
    if (dlg.exec() != QDialog::Accepted || !changed)
        return false;
    if (!r36sMathFileSave(lines, d.path))
    {
        QMessageBox::warning(parent, "Math channels", "Could not write " + r36sFormulaPath(r36sCsvLogId(d.path)));
        return false;
    }
    return true;
}
// ===== end R36S Math window =====

// ===== R36S: CSV viewer View values (Edit > View values, FN+X) =====
// Values can be hidden from the CSV viewer's list. They stay in the log, can still be used in
// math, and come back with Move to View. Saved as  csv_hide = Name  lines in log_setup.txt
// (the logger ignores those lines). Hidden values are not graphed.
 
// The csv_hide = ... names of log_setup.txt
static QStringList r36sCsvHiddenNames()
{
    QStringList out;
    QFile f(R36S_FILES_DIR + "log_setup.txt");
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text))
        return out;
    while (!f.atEnd())
    {
        QString line = QString::fromUtf8(f.readLine()).trimmed();
        if (line.startsWith('#') || !line.contains('='))
            continue;
        if (line.section('=', 0, 0).trimmed().toLower() == "csv_hide")
            out << line.section('=', 1).trimmed();
    }
    return out;
}
 
// Write the hidden names back to log_setup.txt (at the end); every other line stays as it is
static bool r36sCsvHiddenSave(const QStringList &hidden)
{
    static const QString note = "# CSV viewer: values hidden from the list (Edit > View values)";
    QString path = R36S_FILES_DIR + "log_setup.txt";
    QStringList kept;
    QFile f(path);
    if (f.open(QIODevice::ReadOnly | QIODevice::Text))
    {
        while (!f.atEnd())
        {
            QString raw = QString::fromUtf8(f.readLine());
            while (raw.endsWith('\n') || raw.endsWith('\r'))
                raw.chop(1);
            QString t = raw.trimmed();
            if (t == note)
                continue;
            if (!t.startsWith('#') && t.contains('=') && t.section('=', 0, 0).trimmed().toLower() == "csv_hide")
                continue;
            kept << raw;
        }
        f.close();
    }
    while (!kept.isEmpty() && kept.last().trimmed().isEmpty())
        kept.removeLast();
    if (!hidden.isEmpty())
    {
        kept << "" << note;
        for (const QString &n : hidden)
            kept << "csv_hide = " + n;
    }
    if (!f.open(QIODevice::WriteOnly | QIODevice::Text | QIODevice::Truncate))
        return false;
    QTextStream os(&f);
    for (const QString &l : kept)
        os << l << "\n";
    return true;
}
 
// The View values window. names = this log's columns (math included). hidden = the saved hidden
// names (names from other logs are kept). openMath = the Math channels button was pressed.
// Returns true when OK or Math channels was pressed.
static bool r36sCsvViewValues(QWidget *parent, const QStringList &names, QStringList &hidden, bool &openMath)
{
    openMath = false;
    QStringList others;                        // hidden names that aren't in this log: kept as they are
    for (const QString &h : hidden)
    {
        bool here = false;
        for (const QString &n : names)
            if (n.compare(h, Qt::CaseInsensitive) == 0) { here = true; break; }
        if (!here) others << h;
    }
    QVector<char> inView(names.size(), 1);
    for (int k = 0; k < names.size(); k++)
        for (const QString &h : hidden)
            if (names.at(k).compare(h, Qt::CaseInsensitive) == 0) inView[k] = 0;
 
    QDialog dlg(parent);
    dlg.setWindowTitle("View values");
    QVBoxLayout *lay = new QVBoxLayout(&dlg);
    QHBoxLayout *cols = new QHBoxLayout;
    QVBoxLayout *leftCol = new QVBoxLayout, *midCol = new QVBoxLayout, *rightCol = new QVBoxLayout;
    QLabel *leftTitle = new QLabel, *rightTitle = new QLabel;
    QListWidget *left = new QListWidget, *right = new QListWidget;
    for (QListWidget *l : { left, right })
        l->setSelectionMode(QAbstractItemView::MultiSelection);   // click / Select = tick one, D-pad moves
    leftCol->addWidget(leftTitle);
    leftCol->addWidget(left, 1);
    rightCol->addWidget(rightTitle);
    rightCol->addWidget(right, 1);
    QPushButton *toView = new QPushButton("Move to View >");
    QPushButton *fromView = new QPushButton("< Remove from View");
    QPushButton *allIn = new QPushButton("Use all >>");
    QPushButton *allOut = new QPushButton("<< Remove all");
    QPushButton *math = new QPushButton("Math channels...");
    midCol->addStretch();
    for (QPushButton *b : { toView, fromView, allIn, allOut })
    {
        b->setAutoDefault(false);
        midCol->addWidget(b);
    }
    midCol->addSpacing(12);
    math->setAutoDefault(false);
    midCol->addWidget(math);
    midCol->addStretch();
    cols->addLayout(leftCol, 1);
    cols->addLayout(midCol);
    cols->addLayout(rightCol, 1);
    lay->addLayout(cols, 1);
    QLabel *keys = new QLabel("On a list: D-pad = move, Select (Space) / click = tick, Y (Enter) = move the ticked "
                              "(or the highlighted) to the other side.  L1 / R1 = next / previous.  "
                              "B (Esc) = Cancel.  On a button: Select = press it.");
    keys->setWordWrap(true);
    lay->addWidget(keys);
    QDialogButtonBox *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    lay->addWidget(buttons);
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
 
    // Both lists in log order; each item keeps its column number
    auto fill = [&]() {
        int lRow = left->currentRow(), rRow = right->currentRow();
        left->clear();
        right->clear();
        for (int k = 0; k < names.size(); k++)
        {
            QListWidgetItem *it = new QListWidgetItem(names.at(k), inView.at(k) ? right : left);
            it->setData(Qt::UserRole, k);
        }
        leftTitle->setText(QString("Recorded, not in view (%1)").arg(left->count()));
        rightTitle->setText(QString("View: in the list (%1)").arg(right->count()));
        left->setCurrentRow(qBound(0, lRow, left->count() - 1), QItemSelectionModel::NoUpdate);
        right->setCurrentRow(qBound(0, rRow, right->count() - 1), QItemSelectionModel::NoUpdate);
    };
    // Move the ticked items of one list (or the highlighted one when none is ticked)
    auto move = [&](QListWidget *from, char to) {
        QList<QListWidgetItem *> picked = from->selectedItems();
        if (picked.isEmpty() && from->currentItem())
            picked << from->currentItem();
        for (QListWidgetItem *it : picked)
            inView[it->data(Qt::UserRole).toInt()] = to;
        fill();
    };
    QObject::connect(toView, &QPushButton::clicked, &dlg, [&]() { move(left, 1); });
    QObject::connect(fromView, &QPushButton::clicked, &dlg, [&]() { move(right, 0); });
    QObject::connect(allIn, &QPushButton::clicked, &dlg, [&]() { inView.fill(1); fill(); });
    QObject::connect(allOut, &QPushButton::clicked, &dlg, [&]() { inView.fill(0); fill(); });
    QObject::connect(math, &QPushButton::clicked, &dlg, [&]() { openMath = true; dlg.accept(); });
    // Y (Enter) on a list = move to the other side (OK stays on the buttons)
    for (int key : { int(Qt::Key_Return), int(Qt::Key_Enter) })
    {
        QShortcut *l = new QShortcut(QKeySequence(key), left, nullptr, nullptr, Qt::WidgetShortcut);
        QObject::connect(l, &QShortcut::activated, &dlg, [&]() { move(left, 1); });
        QShortcut *r = new QShortcut(QKeySequence(key), right, nullptr, nullptr, Qt::WidgetShortcut);
        QObject::connect(r, &QShortcut::activated, &dlg, [&]() { move(right, 0); });
    }
    // Select (Space) = tick / untick only the highlighted value (Qt's own Space handling can tick two)
    for (QListWidget *l : { left, right })
    {
        QShortcut *tick = new QShortcut(QKeySequence(Qt::Key_Space), l, nullptr, nullptr, Qt::WidgetShortcut);
        QObject::connect(tick, &QShortcut::activated, &dlg, [l]() {
            if (QListWidgetItem *it = l->currentItem())
                it->setSelected(!it->isSelected());
        });
    }
    QObject::connect(left, &QListWidget::itemDoubleClicked, &dlg, [&]() { move(left, 1); });
    QObject::connect(right, &QListWidget::itemDoubleClicked, &dlg, [&]() { move(right, 0); });
 
    fill();
    right->setFocus();
    dlg.resize(620, 420);
    if (dlg.exec() != QDialog::Accepted)
        return false;
    hidden = others;
    for (int k = 0; k < names.size(); k++)
        if (!inView.at(k))
            hidden << names.at(k);
    return true;
}
// ===== end R36S View values =====

// ===== R36S: table view in the CSV viewer (map: Send To CSV Viewer, F8 = FN + D-pad right) =====
// A copy of a map, taken when it is sent (it does not follow later edits, like Send To Graph).
// The CSV viewer draws it above graph 1 with a dot where the log is at the dotted line, a fading
// trail of the last 2 s, and the value read between the cells. Which log value goes on each axis
// is asked the first time and kept per table in FastECU-Files/csv_tables.txt:
//     table = Base Timing Primary | x = Engine Speed | y = Engine Load (Relative)
struct R36SCsvTable
{
    QString title, xName, yName, zName;
    QVector<double> x, y;              // axis values (an axis with one value = not there)
    QStringList xText, yText;          // axis labels as the map shows them
    bool xNum = false, yNum = false;   // the axis holds numbers (not just labels)
    QVector<QVector<double> > z;       // z[row][col]
    int dec = 2;                       // decimals the map shows
    bool valid() const { return !z.isEmpty() && !z.first().isEmpty(); }
    bool useX() const { return x.size() > 1; }
    bool useY() const { return y.size() > 1; }
    bool oneRow() const { return !(useX() && useY()); }          // MAF scaling and other one-row tables
    // one-row tables: the axis, its labels and the values, whichever way the map holds them
    const QVector<double> &axis1() const { return useX() ? x : y; }
    const QStringList &text1() const { return useX() ? xText : yText; }
    bool num1() const { return useX() ? xNum : yNum; }
    int n1() const { return useX() ? z.value(0).size() : z.size(); }
    double v1(int i) const { return useX() ? z.value(0).value(i) : z.value(i).value(0); }
};
static R36SCsvTable r36sCsvTable;
// R36S: the table sent to each quick view this session (key = view name in lower case, "" = the
// display values). r36sCsvTable is always the one on screen: it goes in here when you leave a view
// and comes back when you return. Not saved: after a restart send the tables again (F8).
static QHash<QString, R36SCsvTable> r36sCsvViewTables;
 
struct R36SCsvPair { QString x, y; };     // log value names on the table's X and Y axis
 
static QMap<QString, R36SCsvPair> r36sCsvTablePairs()
{
    QMap<QString, R36SCsvPair> out;
    QFile f(R36S_FILES_DIR + "csv_tables.txt");
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text))
        return out;
    while (!f.atEnd())
    {
        QString line = QString::fromUtf8(f.readLine()).trimmed();
        if (line.startsWith('#') || line.section('=', 0, 0).trimmed().toLower() != "table")
            continue;
        QStringList parts = line.section('=', 1).split('|');
        QString name = parts.value(0).trimmed();
        R36SCsvPair p;
        for (int i = 1; i < parts.size(); i++)
        {
            QString k = parts.at(i).section('=', 0, 0).trimmed().toLower(), v = parts.at(i).section('=', 1).trimmed();
            if (k == "x") p.x = v;
            else if (k == "y") p.y = v;
        }
        if (!name.isEmpty())
            out.insert(name, p);
    }
    return out;
}
 
static bool r36sCsvTablePairsSave(const QMap<QString, R36SCsvPair> &pairs)
{
    QFile f(R36S_FILES_DIR + "csv_tables.txt");
    if (!f.open(QIODevice::WriteOnly | QIODevice::Text | QIODevice::Truncate))
        return false;
    QTextStream os(&f);
    os << "# CSV viewer table view: which log value goes on each axis of a table (Edit > Table views...)\n";
    for (auto it = pairs.constBegin(); it != pairs.constEnd(); ++it)
    {
        os << "table = " << it.key();
        if (!it.value().x.isEmpty()) os << " | x = " << it.value().x;
        if (!it.value().y.isEmpty()) os << " | y = " << it.value().y;
        os << "\n";
    }
    return true;
}
 
// The log value that best fits an axis name ("Engine Speed (RPM)" -> Engine Speed): most words shared
static int r36sCsvGuessColumn(const QString &axisName, const QStringList &names)
{
    QString a = axisName.toLower();
    QStringList words = a.section('(', 0, 0).split(QRegularExpression("[^a-z0-9#]+"), Qt::SkipEmptyParts);
    if (a.contains("rpm")) words << "engine" << "speed";
    if (a.contains("maf") || a.contains("airflow")) words << "mass" << "airflow";
    if (a.contains("volt")) words << "voltage";
    int best = -1, bestScore = 0;
    for (int k = 0; k < names.size(); k++)
    {
        QString n = names.at(k).toLower();
        int score = 0;
        for (const QString &w : words)
            if (w.size() > 1 && n.contains(w))
                score += 2;
        if (n.startsWith(a.section('(', 0, 0).trimmed()))
            score += 3;
        if (score > bestScore) { bestScore = score; best = k; }
    }
    return best;
}
 
// Which log value goes on each axis. xLabel / yLabel empty = the table has no such axis.
static bool r36sCsvTableAxes(QWidget *parent, const QString &title, const QString &xLabel, const QString &yLabel,
                             const QStringList &names, R36SCsvPair &pair)
{
    if (names.isEmpty())
    {
        QMessageBox::information(parent, "Table view", "Open a log first: its values are what goes on the axes.");
        return false;
    }
    QDialog dlg(parent);
    dlg.setWindowTitle("Table view: axes");
    QVBoxLayout *lay = new QVBoxLayout(&dlg);
    QLabel *about = new QLabel("Which log value goes on each axis of\n" + title + " ?");
    about->setWordWrap(true);
    lay->addWidget(about);
    QFormLayout *form = new QFormLayout;
    QComboBox *xBox = nullptr, *yBox = nullptr;
    auto makeBox = [&](const QString &label, const QString &now) {
        QComboBox *b = new QComboBox;
        b->addItems(names);
        int k = -1;
        for (int i = 0; i < names.size() && k < 0; i++)
            if (names.at(i).compare(now, Qt::CaseInsensitive) == 0) k = i;
        if (k < 0) k = r36sCsvGuessColumn(label, names);
        b->setCurrentIndex(qMax(0, k));
        form->addRow((label.isEmpty() ? QString("Axis") : label) + "  =", b);
        return b;
    };
    if (!xLabel.isEmpty()) xBox = makeBox(xLabel, pair.x);
    if (!yLabel.isEmpty()) yBox = makeBox(yLabel, pair.y);
    lay->addLayout(form);
    QLabel *keys = new QLabel("Up / down = pick   L1 / R1 = next / previous   Y (Enter) = OK   B (Esc) = Cancel");
    keys->setWordWrap(true);
    lay->addWidget(keys);
    QDialogButtonBox *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    lay->addWidget(buttons);
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    if (xBox) xBox->setFocus(); else if (yBox) yBox->setFocus();
    if (dlg.exec() != QDialog::Accepted)
        return false;
    pair.x = xBox ? xBox->currentText() : QString();
    pair.y = yBox ? yBox->currentText() : QString();
    return true;
}
 
// Edit > Table views...: every saved pairing, Edit / Delete. Returns true when something changed.
static bool r36sCsvTableViews(QWidget *parent, const QStringList &names)
{
    QMap<QString, R36SCsvPair> pairs = r36sCsvTablePairs();
    QDialog dlg(parent);
    dlg.setWindowTitle("Table views");
    QVBoxLayout *lay = new QVBoxLayout(&dlg);
    QListWidget *list = new QListWidget;
    lay->addWidget(list, 1);
    QHBoxLayout *row = new QHBoxLayout;
    QPushButton *bEdit = new QPushButton("Edit");
    QPushButton *bDelete = new QPushButton("Delete");
    for (QPushButton *b : { bEdit, bDelete }) { b->setAutoDefault(false); row->addWidget(b); }
    lay->addLayout(row);
    QLabel *keys = new QLabel("On the list: Y (Enter) = Edit, X (right-click / Delete) = Delete.  B (Esc) = Cancel.  "
                              "A table sent again keeps its axes; Delete = it asks again next time.");
    keys->setWordWrap(true);
    lay->addWidget(keys);
    QDialogButtonBox *buttons = new QDialogButtonBox(QDialogButtonBox::Save | QDialogButtonBox::Cancel);
    lay->addWidget(buttons);
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    bool changed = false;
    auto fill = [&](int sel) {
        list->clear();
        for (auto it = pairs.constBegin(); it != pairs.constEnd(); ++it)
        {
            QString t = it.key() + "\n      X = " + (it.value().x.isEmpty() ? QString("-") : it.value().x) +
                        "     Y = " + (it.value().y.isEmpty() ? QString("-") : it.value().y);
            new QListWidgetItem(t, list);
        }
        if (pairs.isEmpty())
            new QListWidgetItem("(none yet: send a table with FN + D-pad right on a map)", list);
        list->setCurrentRow(qBound(0, sel, qMax(0, list->count() - 1)));
        bEdit->setEnabled(!pairs.isEmpty());
        bDelete->setEnabled(!pairs.isEmpty());
    };
    auto editAt = [&](int i) {
        if (i < 0 || i >= pairs.size()) return;
        QString key = pairs.keys().at(i);
        R36SCsvPair p = pairs.value(key);
        if (r36sCsvTableAxes(&dlg, key, p.x.isEmpty() ? QString() : QString("X axis"),
                             p.y.isEmpty() ? QString() : QString("Y axis"), names, p))
        {
            pairs.insert(key, p);
            changed = true;
            fill(i);
        }
    };
    auto deleteAt = [&](int i) {
        if (i < 0 || i >= pairs.size()) return;
        QString key = pairs.keys().at(i);
        QMessageBox q(QMessageBox::Question, "Table views", "Delete the axes of " + key + "?\n\nY (Enter) = Yes    B (Esc) = No",
                      QMessageBox::Yes | QMessageBox::No, &dlg);
        q.setDefaultButton(QMessageBox::Yes);
        if (q.exec() != QMessageBox::Yes) return;
        pairs.remove(key);
        changed = true;
        fill(i);
    };
    QObject::connect(bEdit, &QPushButton::clicked, &dlg, [&]() { editAt(list->currentRow()); });
    QObject::connect(bDelete, &QPushButton::clicked, &dlg, [&]() { deleteAt(list->currentRow()); });
    for (int k : { int(Qt::Key_Return), int(Qt::Key_Enter) })
    {
        QShortcut *s = new QShortcut(QKeySequence(k), list, nullptr, nullptr, Qt::WidgetShortcut);
        QObject::connect(s, &QShortcut::activated, &dlg, [&]() { editAt(list->currentRow()); });
    }
    QObject::connect(list, &QListWidget::itemDoubleClicked, &dlg, [&]() { editAt(list->currentRow()); });
    list->setContextMenuPolicy(Qt::CustomContextMenu);
    QObject::connect(list, &QListWidget::customContextMenuRequested, &dlg, [&]() { deleteAt(list->currentRow()); });
    QShortcut *del = new QShortcut(QKeySequence::Delete, list, nullptr, nullptr, Qt::WidgetShortcut);
    QObject::connect(del, &QShortcut::activated, &dlg, [&]() { deleteAt(list->currentRow()); });
    fill(0);
    list->setFocus();
    if (dlg.exec() != QDialog::Accepted || !changed)
        return false;
    r36sCsvTablePairsSave(pairs);
    return true;
}
 
// Where a value sits on an axis, as a cell number with a fraction (0 .. n-1); rising or falling axis
static double r36sAxisPos(const QVector<double> &ax, double v)
{
    int n = ax.size();
    if (n < 2)
        return 0;
    bool up = ax.last() >= ax.first();
    if (up ? v <= ax.first() : v >= ax.first()) return 0;
    if (up ? v >= ax.last() : v <= ax.last()) return n - 1;
    for (int i = 0; i < n - 1; i++)
    {
        double a = ax.at(i), b = ax.at(i + 1);
        if (up ? v <= b : v >= b)
            return b == a ? i : i + (v - a) / (b - a);
    }
    return n - 1;
}
 
// Cell colour: low = red, then amber, green, high = blue (light, so black numbers stay readable)
static QColor r36sTableColor(double v, double lo, double hi)
{
    static const int c[4][3] = { { 240, 149, 149 }, { 250, 199, 117 }, { 192, 221, 151 }, { 133, 183, 235 } };
    double t = hi > lo ? (v - lo) / (hi - lo) : 0.5;
    double s = qBound(0.0, t, 0.999) * 3;
    int i = int(s);
    double f = s - i;
    return QColor(int(c[i][0] + (c[i + 1][0] - c[i][0]) * f), int(c[i][1] + (c[i + 1][1] - c[i][1]) * f),
                  int(c[i][2] + (c[i + 1][2] - c[i][2]) * f));
}
// ===== end R36S table view helpers =====

// ===== R36S: CSV viewer quick views (Edit > Quick views..., FN+Y = the next one) =====
// A quick view = which values are on which graph (side A / B, colour) and whether the table
// view is on. Kept in log_setup.txt as
//     view = Fuel | table | 1A0 Engine Speed ; 1B3 A/F Correction #1 ; 2A1 Wideband Lambda (AEM)
// and saved with each log setup (Logger Setup > Save setup), so Cruise_01 and Tune_01 each have
// their own. FN+Y steps through them; after the last one it goes back to the display values.
struct R36SQuickView
{
    QString name;
    bool table = false;
    QList<QPair<QString, R36SCsvPick> > picks;   // log value name -> graph / side / colour
};
 
static QList<R36SQuickView> r36sQuickViews()
{
    QList<R36SQuickView> out;
    for (const QString &l : r36sSetupLinesOf("view"))
    {
        QStringList p = l.split('|');
        R36SQuickView v;
        v.name = p.value(0).trimmed();
        v.table = p.value(1).trimmed().toLower() == "table";
        for (const QString &e : p.value(2).split(';', Qt::SkipEmptyParts))
        {
            QString t = e.trimmed();             // "1A0 Engine Speed": graph, side, colour, name
            if (t.size() < 5 || !t.at(0).isDigit() || !t.at(2).isDigit() || t.at(3) != ' ')
                continue;
            R36SCsvPick pk { t.at(0).digitValue(), t.at(1).toUpper() == QChar('B') ? 'B' : 'A', t.at(2).digitValue() };
            if (pk.graph >= 1 && pk.graph <= 4)
                v.picks << qMakePair(t.mid(4).trimmed(), pk);
        }
        if (!v.name.isEmpty())
            out << v;
    }
    return out;
}
 
static bool r36sQuickViewsSave(const QList<R36SQuickView> &views)
{
    QStringList lines;
    for (const R36SQuickView &v : views)
    {
        QStringList parts;
        for (const QPair<QString, R36SCsvPick> &e : v.picks)
            parts << QString("%1%2%3 %4").arg(e.second.graph).arg(QChar(e.second.side)).arg(e.second.color).arg(e.first);
        lines << v.name + " | " + (v.table ? "table" : "graphs") + " | " + parts.join(" ; ");
    }
    return r36sSetupLinesReplace("view", lines, R36S_VIEW_NOTE);
}
 
static bool r36sQuickViewFind(const QString &name, R36SQuickView &out)
{
    for (const R36SQuickView &v : r36sQuickViews())
        if (v.name.compare(name, Qt::CaseInsensitive) == 0)
        {
            out = v;
            return true;
        }
    return false;
}
 
// Edit > Quick views...: Open / Save current as new / Replace with current / Rename / Delete.
// current = the graphs on screen now, tableOn = the table view is on, active = the view in use.
// Changes are saved straight away. Returns the view to open ("" = none).
// R36S: active follows a rename of the view on screen ("" if it was deleted); renamed lists every
// rename / delete (old -> new name in lower case, new "" = deleted), so its table can follow.
static QString r36sCsvQuickViewsWindow(QWidget *parent, const QList<QPair<QString, R36SCsvPick> > &current,
                                       bool tableOn, QString &active, QList<QPair<QString, QString> > &renamed)
{
    QList<R36SQuickView> views = r36sQuickViews();
    QString open;
    QDialog dlg(parent);
    dlg.setWindowTitle("Quick views");
    QVBoxLayout *lay = new QVBoxLayout(&dlg);
    QLabel *about = new QLabel("A quick view keeps which values are on which graph (side, colour) and whether the "
                               "table view is on. FN+R1 steps through them; the one on screen is saved as you go.. They are saved with the log setup "
                               "(Logger Setup > Save setup), so each setup has its own.");
    about->setWordWrap(true);
    lay->addWidget(about);
    QListWidget *list = new QListWidget;
    lay->addWidget(list, 1);
    QHBoxLayout *row = new QHBoxLayout;
    QPushButton *bOpen = new QPushButton("Open");
    QPushButton *bNew = new QPushButton("Save current as new");
    QPushButton *bReplace = new QPushButton("Replace with current");
    QPushButton *bRename = new QPushButton("Rename");
    QPushButton *bDelete = new QPushButton("Delete");
    for (QPushButton *b : { bOpen, bNew, bReplace, bRename, bDelete })
    {
        b->setAutoDefault(false);
        row->addWidget(b);
    }
    lay->addLayout(row);
    QLabel *keys = new QLabel("On the list: Y (Enter) = Open, X (right-click / Delete) = Delete.  "
                              "Select (Space) = press the highlighted button.  B (Esc) = Close");
    keys->setWordWrap(true);
    lay->addWidget(keys);
    QDialogButtonBox *buttons = new QDialogButtonBox(QDialogButtonBox::Close);
    lay->addWidget(buttons);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
 
    auto fill = [&](int sel) {
        list->clear();
        for (const R36SQuickView &v : views)
            new QListWidgetItem(v.name + (v.name.compare(active, Qt::CaseInsensitive) == 0 ? "   (on screen)" : QString()) +
                                QString("\n      %1 value%2 on the graphs%3").arg(v.picks.size())
                                    .arg(v.picks.size() == 1 ? "" : "s").arg(v.table ? ", table view on" : ""), list);
        if (views.isEmpty())
            new QListWidgetItem("(none yet: put values on the graphs, then Save current as new)", list);
        list->setCurrentRow(qBound(0, sel, qMax(0, list->count() - 1)));
        for (QPushButton *b : { bOpen, bReplace, bRename, bDelete })
            b->setEnabled(!views.isEmpty());
    };
    // A name from the on-screen keyboard (a real keyboard types too); "" = cancelled or not usable
    auto askName = [&](const QString &start, int self) {
        QString t = start;
        if (!r36sKeyboardText(&dlg, "Quick view name", t))
            return QString();
        t.remove('|').remove(';');
        t = t.simplified();
        for (int i = 0; i < views.size(); i++)
            if (i != self && views.at(i).name.compare(t, Qt::CaseInsensitive) == 0)
            {
                QMessageBox::information(&dlg, "Quick views", "There is already a quick view called " + t + ".");
                return QString();
            }
        return t;
    };
    auto ask = [&](const QString &text) {
        QMessageBox q(QMessageBox::Question, "Quick views", text + "\n\nY (Enter) = Yes    B (Esc) = No",
                      QMessageBox::Yes | QMessageBox::No, &dlg);
        q.setDefaultButton(QMessageBox::Yes);
        return q.exec() == QMessageBox::Yes;
    };
    auto openAt = [&](int i) {
        if (i < 0 || i >= views.size()) return;
        open = views.at(i).name;
        dlg.accept();
    };
    QObject::connect(bOpen, &QPushButton::clicked, &dlg, [&]() { openAt(list->currentRow()); });
    QObject::connect(bNew, &QPushButton::clicked, &dlg, [&]() {
        if (current.isEmpty())
        {
            QMessageBox::information(&dlg, "Quick views", "Put some values on the graphs first (Y on a value).");
            return;
        }
        QString name = askName(QString("View %1").arg(views.size() + 1), -1);
        if (name.isEmpty()) return;
        R36SQuickView v;
        v.name = name;
        v.table = tableOn;
        v.picks = current;
        views << v;
        r36sQuickViewsSave(views);
        fill(views.size() - 1);
    });
    QObject::connect(bReplace, &QPushButton::clicked, &dlg, [&]() {
        int i = list->currentRow();
        if (i < 0 || i >= views.size() || current.isEmpty()) return;
        if (!ask("Replace " + views.at(i).name + " with the graphs on screen now?")) return;
        views[i].picks = current;
        views[i].table = tableOn;
        r36sQuickViewsSave(views);
        fill(i);
    });
    QObject::connect(bRename, &QPushButton::clicked, &dlg, [&]() {
        int i = list->currentRow();
        if (i < 0 || i >= views.size()) return;
        QString name = askName(views.at(i).name, i);
        if (name.isEmpty()) return;
        const QString old = views.at(i).name;
        views[i].name = name;
        renamed << qMakePair(old.toLower(), name.toLower());
        if (old.compare(active, Qt::CaseInsensitive) == 0)
            active = name;
        r36sQuickViewsSave(views);
        fill(i);
    });
    auto deleteAt = [&](int i) {
        if (i < 0 || i >= views.size()) return;
        if (!ask("Delete the quick view " + views.at(i).name + "?")) return;
        const QString old = views.at(i).name;
        views.removeAt(i);
        renamed << qMakePair(old.toLower(), QString());
        if (old.compare(active, Qt::CaseInsensitive) == 0)
            active.clear();
        r36sQuickViewsSave(views);
        fill(i);
    };
    QObject::connect(bDelete, &QPushButton::clicked, &dlg, [&]() { deleteAt(list->currentRow()); });
    for (int k : { int(Qt::Key_Return), int(Qt::Key_Enter) })
    {
        QShortcut *s = new QShortcut(QKeySequence(k), list, nullptr, nullptr, Qt::WidgetShortcut);
        QObject::connect(s, &QShortcut::activated, &dlg, [&]() { openAt(list->currentRow()); });
    }
    QObject::connect(list, &QListWidget::itemDoubleClicked, &dlg, [&]() { openAt(list->currentRow()); });
    list->setContextMenuPolicy(Qt::CustomContextMenu);
    QObject::connect(list, &QListWidget::customContextMenuRequested, &dlg, [&]() { deleteAt(list->currentRow()); });
    QShortcut *del = new QShortcut(QKeySequence::Delete, list, nullptr, nullptr, Qt::WidgetShortcut);
    QObject::connect(del, &QShortcut::activated, &dlg, [&]() { deleteAt(list->currentRow()); });
 
    int start = 0;
    for (int i = 0; i < views.size(); i++)
        if (views.at(i).name.compare(active, Qt::CaseInsensitive) == 0) start = i;
    fill(start);
    list->setFocus();
    dlg.resize(560, 360);
    dlg.exec();
    return open;
}
// R36S: one graph of the CSV viewer: where it goes and the columns on it (side A first, then B)
struct R36SCsvSlot { int g = 0; QRect box, head, plot; QList<int> ks; };
    // ===== R36S: dyno - Edit > Dyno pulls in this log (first look, before the dyno screen) =====
static void r36sDynoReport(QWidget *parent, const R36SCsvData &d)
{
    r36sdyno::Log log;
    for (const QString &name : d.names)
        log.names.push_back(name.toStdString());
    const int n = d.rows();
    log.rows.assign(n, std::vector<double>(log.names.size(), 0.0));
    log.time.assign(d.time.begin(), d.time.end());   // R36S: time for the Acceleration method
    for (int c = 0; c < (int)log.names.size() && c < d.cols.size(); c++)
        for (int r = 0; r < n && r < d.cols.at(c).size(); r++)
            log.rows[r][c] = d.cols.at(c).at(r);
 
    const QString path = R36S_FILES_DIR + "dyno_setup.txt";
    r36sdyno::Setup s;
    const bool had = s.load(path.toStdString());
    s.guessColumns(log.names);
    if (!had)
        s.save(path.toStdString());            // a starting file to edit (injectors, MAF scale ...)
 
    std::vector<r36sdyno::Pull> pulls = r36sdyno::findPulls(log, s);
    QString txt = QString("%1\n%2 rows, %3 full-throttle pull(s) (throttle >= %4%)\n")
                      .arg(QFileInfo(d.path).fileName()).arg(n).arg(pulls.size()).arg(s.triggerPct);
    if (s.colRpm.empty() || s.colThrottle.empty())
        txt += "\nNo RPM or throttle column found: set col_rpm / col_throttle in dyno_setup.txt\n";
    for (size_t k = 0; k < pulls.size(); k++)
    {
        const r36sdyno::Pull &p = pulls[k];
        txt += QString("\nPull %1 of %2:  %3 - %4 RPM\n").arg(k + 1).arg(pulls.size())
                   .arg(p.rpmLo, 0, 'f', 0).arg(p.rpmHi, 0, 'f', 0);
        if (!p.note.empty())
            txt += "  (" + QString::fromStdString(p.note) + ")\n";
        for (int m = 0; m < r36sdyno::N_METHODS; m++)
        {
            if (!p.has[m])
                continue;
            double hp = 0, hpR = 0, tq = 0, tqR = 0;
            bool atMax = false;
            for (const r36sdyno::Point &pt : p.pts)
            {
                if (pt.hp[m] > hp) { hp = pt.hp[m]; hpR = pt.rpm; }
                if (pt.tq[m] > tq) { tq = pt.tq[m]; tqR = pt.rpm; }
                atMax = atMax || pt.mafAtMax;
            }
            txt += QString("  %1:  %2 HP @ %3,  %4 ft-lb @ %5%6\n")
                       .arg(r36sdyno::methodName(m)).arg(hp, 0, 'f', 0).arg(hpR, 0, 'f', 0)
                       .arg(tq, 0, 'f', 0).arg(tqR, 0, 'f', 0)
                       .arg(m == r36sdyno::AIRFLOW && atMax ? "  (MAF at max in part)" : "");
        }
        txt += "  " + QString::fromStdString(r36sdyno::hpLabel(s, s.mainMethod)) + "\n";
    }
    txt += "\nSettings: " + path + (had ? "" : "  (new - edit injectors, fuel, MAF scale)");
    QMessageBox::information(parent, "Dyno pulls", txt);
}
// ===== R36S: Dyno settings (Edit > Dyno settings..., S in the dyno view) =====
#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QVBoxLayout>
#include <QScrollArea>
#include <QSpinBox>
#include <QDoubleSpinBox>
#include <QComboBox>
#include <QCheckBox>
#include <QLineEdit>
#include <QLabel>
#include <QScreen>
#include <QGuiApplication>
 
// Returns true when OK was pressed (dyno_setup.txt saved)
static bool r36sDynoSettings(QWidget *parent, const R36SCsvData &d)
{
    const QString path = R36S_FILES_DIR + "dyno_setup.txt";
    r36sdyno::Setup s;
    s.load(path.toStdString());
    std::vector<std::string> names;
    for (const QString &n : d.names)
        names.push_back(n.toStdString());
    s.guessColumns(names);
 
    QDialog dlg(parent);
    dlg.setWindowTitle("Dyno settings - " + path);
    QWidget *page = new QWidget;
    QFormLayout *form = new QFormLayout(page);
 
    auto dbl = [](double v, double lo, double hi, int dec, double step) {
        QDoubleSpinBox *b = new QDoubleSpinBox;
        b->setRange(lo, hi);
        b->setDecimals(dec);
        b->setSingleStep(step);
        b->setValue(v);
        return b;
    };
    auto colBox = [&](const std::string &cur) {
        QComboBox *c = new QComboBox;
        c->addItem("(none)");
        for (const QString &n : d.names)
            c->addItem(n);
        int i = c->findText(QString::fromStdString(cur));
        c->setCurrentIndex(i > 0 ? i : 0);
        return c;
    };
    auto head = [&](const QString &t) {
        QLabel *l = new QLabel("<b>" + t + "</b>");
        form->addRow(l);
    };
    auto colText = [](QComboBox *c) { return c->currentIndex() > 0 ? c->currentText().toStdString() : std::string(); };
 
    head("Engine / fuel");
    QSpinBox *cyl = new QSpinBox;
    cyl->setRange(1, 16);
    cyl->setValue(s.cylinders);
    form->addRow("Cylinders", cyl);
    QDoubleSpinBox *injCc = dbl(s.injCc, 50, 5000, 0, 10);         form->addRow("Injector size (cc/min)", injCc);
    QDoubleSpinBox *rated = dbl(s.injRatedPsi, 10, 150, 1, 0.5);   form->addRow("Injector rated at (psi)", rated);
    QDoubleSpinBox *base = dbl(s.basePsi, 10, 150, 1, 0.5);        form->addRow("Base fuel pressure (psi)", base);
    QDoubleSpinBox *lat = dbl(s.latencyMs, 0, 5, 2, 0.05);         form->addRow("Injector latency (ms)", lat);
    QDoubleSpinBox *eth = dbl(s.ethanolPct, 0, 100, 0, 1);         form->addRow("Ethanol % (if not logged)", eth);
    QDoubleSpinBox *mafSc = dbl(s.mafScale, 0.1, 10, 2, 0.5);      form->addRow("MAF scale (2 = half scale)", mafSc);
    QDoubleSpinBox *mafV = dbl(s.mafMaxV, 1, 5.5, 2, 0.05);        form->addRow("MAF max voltage", mafV);
    QDoubleSpinBox *bsfc = dbl(s.bsfc, 0, 2, 2, 0.01);             form->addRow("BSFC (0 = auto from fuel)", bsfc);
    QDoubleSpinBox *loss = dbl(s.drivetrainLossPct, 0, 50, 1, 1);  form->addRow("Drivetrain loss % (crank est.)", loss);
    
    head("Car (Acceleration method)");
    QDoubleSpinBox *wt = dbl(s.weightLb, 0, 10000, 0, 25);         form->addRow("Weight with driver + fuel (lb, 0 = off)", wt);
    QDoubleSpinBox *cdB = dbl(s.cd, 0.1, 1.5, 3, 0.01);            form->addRow("Drag coefficient Cd", cdB);
    QDoubleSpinBox *area = dbl(s.frontalM2, 0.5, 5, 2, 0.05);      form->addRow("Frontal area (m^2)", area);
    QDoubleSpinBox *crrB = dbl(s.crr, 0, 0.05, 4, 0.001);          form->addRow("Rolling resistance", crrB); 
        QComboBox *spdSrc = new QComboBox;
    spdSrc->addItem("Logged speed");
    spdSrc->addItem("Gear ratios where they match (manual)");
    spdSrc->addItem("Gear ratios, whole pull (clutch holds)");
    spdSrc->setCurrentIndex(qBound(0, s.speedSource, 2));
    form->addRow("Speed source", spdSrc);
    QDoubleSpinBox *gearB[6];
    for (int g = 0; g < 6; g++)
    {
        gearB[g] = dbl(s.gears[g], 0, 9, 3, 0.001);
        form->addRow(QString("Gear %1 ratio (0 = none)").arg(g + 1), gearB[g]);
    }
    QDoubleSpinBox *fdB = dbl(s.finalDrive, 0, 9, 3, 0.001);       form->addRow("Final drive", fdB);
    QSpinBox *tW = new QSpinBox;
    tW->setRange(0, 400);
    tW->setValue(s.tireWidth);
    form->addRow("Tire width (mm, e.g. 215)", tW);
    QSpinBox *tA = new QSpinBox;
    tA->setRange(0, 100);
    tA->setValue(s.tireAspect);
    form->addRow("Tire sidewall (%, e.g. 45)", tA);
    QDoubleSpinBox *tR = dbl(s.tireRim, 0, 30, 1, 1);              form->addRow("Rim size (in, e.g. 17)", tR);
    QLabel *tCalc = new QLabel;
    form->addRow("Calculated diameter", tCalc);
    QDoubleSpinBox *tD = dbl(s.tireDiaIn, 0, 50, 2, 0.1);          form->addRow("Diameter override (in, 0 = calculated)", tD);
    auto showTire = [tW, tA, tR, tCalc]() {
        const double in = tW->value() > 0 && tA->value() > 0 && tR->value() > 0
                              ? tR->value() + 2.0 * tW->value() * tA->value() / 100.0 / 25.4 : 0.0;
        tCalc->setText(in > 0 ? QString("%1 in  (%2 mm)").arg(in, 0, 'f', 2).arg(in * 25.4, 0, 'f', 0)
                              : QString("-"));
    };
    showTire();
    QObject::connect(tW, QOverload<int>::of(&QSpinBox::valueChanged), tCalc, showTire);
    QObject::connect(tA, QOverload<int>::of(&QSpinBox::valueChanged), tCalc, showTire);
    QObject::connect(tR, QOverload<double>::of(&QDoubleSpinBox::valueChanged), tCalc, showTire);
    QDoubleSpinBox *tolB = dbl(s.gearTolPct, 1, 20, 1, 0.5);       form->addRow("Gear match tolerance (%)", tolB);
    head("Log columns");
    QComboBox *cRpm = colBox(s.colRpm);            form->addRow("RPM", cRpm);
    QComboBox *cThr = colBox(s.colThrottle);       form->addRow("Throttle / pedal", cThr);
    QComboBox *cMaf = colBox(s.colMaf);            form->addRow("MAF (g/s)", cMaf);
    QComboBox *cMafV = colBox(s.colMafV);          form->addRow("MAF voltage", cMafV);
    QComboBox *cIdc = colBox(s.colIdc);            form->addRow("Injector duty (%)", cIdc);
    QComboBox *cPw = colBox(s.colPw);              form->addRow("Injector pulse width (ms)", cPw);
    QComboBox *cWb = colBox(s.colWideband);        form->addRow("Wideband (AFR or lambda)", cWb);
    QComboBox *cEth = colBox(s.colEthanol);        form->addRow("Ethanol % column", cEth);
    QComboBox *cFp = colBox(s.colFuelPressure);    form->addRow("Fuel pressure column", cFp);
    QComboBox *cSpd = colBox(s.colSpeed);          form->addRow("Vehicle speed (mph, or km/h)", cSpd);
 
    head("Dyno");
    QDoubleSpinBox *trig = dbl(s.triggerPct, 10, 100, 0, 5);       form->addRow("Throttle trigger (%)", trig);
    QDoubleSpinBox *axis = dbl(s.axisMax, 50, 2000, 0, 50);        form->addRow("Axis max (HP and ft-lb)", axis);
    QSpinBox *smooth = new QSpinBox;
    smooth->setRange(0, 10);
    smooth->setValue(s.smoothing);
    form->addRow("Smoothing (rows each side)", smooth);
    QComboBox *mainM = new QComboBox;
    QCheckBox *show[r36sdyno::N_METHODS];
    for (int m = 0; m < r36sdyno::N_METHODS; m++)
    {
        mainM->addItem(r36sdyno::methodName(m));
        show[m] = new QCheckBox(QString("Show ") + r36sdyno::methodName(m));
        show[m]->setChecked(s.shown[m]);
        form->addRow(show[m]);
    }
    mainM->setCurrentIndex(s.mainMethod);
    form->addRow("Main method (thick line)", mainM);
    QComboBox *pg[4];
    for (int k = 0; k < 4; k++)
    {
        pg[k] = colBox(k < (int)s.paramGraph.size() ? s.paramGraph[k] : std::string());
        form->addRow(QString("Parameter graph %1").arg(k + 1), pg[k]);
    }
    form->addRow(new QLabel("(all four (none) = wideband, boost, timing picked by themselves)"));
 
    head("Calibration (Dyno Calibrator or by hand)");
    QDoubleSpinBox *coef[r36sdyno::N_METHODS];
    for (int m = 0; m < r36sdyno::N_METHODS; m++)
    {
        coef[m] = dbl(s.coef[m], 0, 10, 4, 0.01);
        form->addRow(QString("%1 coefficient (0 = not calibrated)").arg(r36sdyno::methodName(m)), coef[m]);
    }
    QDoubleSpinBox *hp50 = dbl(s.hpAt50, 0, 200, 1, 0.5);          form->addRow("Road load HP @ 50 mph", hp50);
    QDoubleSpinBox *dcor = dbl(s.dynoCorrection, 0.1, 5, 3, 0.01); form->addRow("Dyno correction", dcor);
 
    QScrollArea *scroll = new QScrollArea;
    scroll->setWidget(page);
    scroll->setWidgetResizable(true);
    QDialogButtonBox *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    QVBoxLayout *v = new QVBoxLayout(&dlg);
    v->addWidget(scroll);
    v->addWidget(buttons);
    QScreen *scr = parent ? parent->screen() : QGuiApplication::primaryScreen();
    QRect av = scr ? scr->availableGeometry() : QRect(0, 0, 640, 480);
    if (av.width() <= 800 || av.height() <= 600)
        dlg.setGeometry(av);                   // R36S: whole screen, scrolls
    else
        dlg.resize(620, 700);
    if (dlg.exec() != QDialog::Accepted)
        return false;
 
    s.cylinders = cyl->value();
    s.injCc = injCc->value();
    s.injRatedPsi = rated->value();
    s.basePsi = base->value();
    s.latencyMs = lat->value();
    s.ethanolPct = eth->value();
    s.mafScale = mafSc->value();
    s.mafMaxV = mafV->value();
    s.bsfc = bsfc->value();
    s.drivetrainLossPct = loss->value();
    s.colRpm = colText(cRpm);s.drivetrainLossPct = loss->value();
    s.weightLb = wt->value();
    s.cd = cdB->value();
    s.frontalM2 = area->value();
    s.crr = crrB->value();
    s.speedSource = spdSrc->currentIndex();
    for (int g = 0; g < 6; g++)
    s.gears[g] = gearB[g]->value();
    s.finalDrive = fdB->value();
    s.tireWidth = tW->value();
    s.tireAspect = tA->value();
    s.tireRim = tR->value();
    s.tireDiaIn = tD->value();
    s.gearTolPct = tolB->value();
    s.colThrottle = colText(cThr);
    s.colMaf = colText(cMaf);
    s.colMafV = colText(cMafV);
    s.colIdc = colText(cIdc);
    s.colPw = colText(cPw);
    s.colWideband = colText(cWb);
    s.colEthanol = colText(cEth);
    s.colFuelPressure = colText(cFp);
    s.colSpeed = colText(cSpd);
    s.triggerPct = trig->value();
    s.axisMax = axis->value();
    s.smoothing = smooth->value();
    s.mainMethod = mainM->currentIndex();
    for (int m = 0; m < r36sdyno::N_METHODS; m++)
    {
        s.shown[m] = show[m]->isChecked();
        s.coef[m] = coef[m]->value();
    }
    s.paramGraph.clear();
    for (int k = 0; k < 4; k++)
        if (pg[k]->currentIndex() > 0)
            s.paramGraph.push_back(pg[k]->currentText().toStdString());
    s.hpAt50 = hp50->value();
    s.dynoCorrection = dcor->value();
    if (!s.save(path.toStdString()))
    {
        QMessageBox::warning(parent, "Dyno settings", "Could not save " + path);
        return false;
    }
    return true;
}
// ===== R36S: dyno view (Edit > Dyno view...) - first version, its own window =====
#include <QDialog>
#include <QPainter>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QScreen>
#include <QGuiApplication>
 
class R36SDynoView : public QDialog
{
public:
    bool wantSettings = false;                 // S pressed: open Dyno settings, then this view again
    R36SDynoView(QWidget *parent, const R36SCsvData &d) : QDialog(parent)
    {
        for (const QString &name : d.names)
            log.names.push_back(name.toStdString());
        const int n = d.rows();
        log.rows.assign(n, std::vector<double>(log.names.size(), 0.0));
        log.time.assign(d.time.begin(), d.time.end());   // R36S: time for the Acceleration method
        for (int c = 0; c < (int)log.names.size() && c < d.cols.size(); c++)
            for (int r = 0; r < n && r < d.cols.at(c).size(); r++)
                log.rows[r][c] = d.cols.at(c).at(r);
        srcPath = d.path;                      // R36S: for Save pull
        srcCols = d.baseCols;
        srcDec = d.dec;
        const QString path = R36S_FILES_DIR + "dyno_setup.txt";
        const bool had = s.load(path.toStdString());
        s.guessColumns(log.names);
        if (!had)
            s.save(path.toStdString());
        pulls = r36sdyno::findPulls(log, s);
        if (s.paramGraph.empty())
            guessParams();
        for (const std::string &p : s.paramGraph)
        {
            int c = log.col(p);
            if (c >= 0 && (int)params.size() < 4)
                params.push_back(c);
        }
        for (size_t k = 1; k < pulls.size(); k++)
            if (pulls[k].pts.size() > pulls[cur].pts.size())
                cur = (int)k;
        pickPull(cur);
        setWindowTitle("Dyno - " + QFileInfo(d.path).fileName());
        QScreen *scr = parent ? parent->screen() : QGuiApplication::primaryScreen();
        QRect av = scr ? scr->availableGeometry() : QRect(0, 0, 640, 480);
        if (av.width() <= 800 || av.height() <= 600)
            setGeometry(av);                   // R36S: whole screen
        else
            resize(1000, 700);
        setFocusPolicy(Qt::StrongFocus);
        QPalette pal = palette();
        pal.setColor(QPalette::Mid, QColor(160, 160, 160));   // same grid grey as the CSV viewer
        setPalette(pal);
    }

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.fillRect(rect(), palette().base());
        p.setPen(palette().text().color());
        const int lh = fontMetrics().height();
        if (pulls.empty())
        {
            p.drawText(rect(), Qt::AlignCenter, QString("No full-throttle pulls in this log\n(throttle >= %1%)\n\nB / Esc: back")
                                                     .arg(s.triggerPct));
            return;
        }
        const r36sdyno::Pull &pl = pulls[cur];
        const int m0 = mainMethod(pl);
        const int ci = qBound(0, cursor, (int)pl.pts.size() - 1);
        const r36sdyno::Point &cp = pl.pts[ci];
 
        // header: which pull / method / label, then the readout at the RPM line
        p.drawText(QRect(8, 2, width() - 16, lh), Qt::AlignLeft | Qt::AlignVCenter,
                   QString("Pull %1 of %2 - %3-%4 RPM - %5 - %6").arg(cur + 1).arg(pulls.size())
                       .arg(pl.rpmLo, 0, 'f', 0).arg(pl.rpmHi, 0, 'f', 0).arg(r36sdyno::methodName(m0))
                       .arg(QString::fromStdString(r36sdyno::hpLabel(s, m0))));
        p.drawText(QRect(8, 2 + lh, width() - 16, lh), Qt::AlignLeft | Qt::AlignVCenter,
                   QString("%1 RPM   %2 HP   %3 ft-lb        (red = HP, blue = ft-lb%4)").arg(cp.rpm, 0, 'f', 0)
                       .arg(cp.hp[m0], 0, 'f', 0).arg(cp.tq[m0], 0, 'f', 0)
                       .arg(pl.note.empty() ? QString() : "; " + QString::fromStdString(pl.note)));
 
        // areas: dyno on top, parameter graph under, RPM labels at the bottom
        const int left = fontMetrics().horizontalAdvance("0000") + 12, right = width() - 10;
        const int top = 2 * lh + 8, bottom = height() - lh - 6;
        const int split = params.empty() ? bottom : top + (bottom - top) * 62 / 100;
        dyno = QRect(left, top, right - left, split - top - (params.empty() ? 0 : 6));
        par = params.empty() ? QRect() : QRect(left, split, right - left, bottom - split);
 
        // dyno scale: axis_max, raised in steps of 50 if a curve goes over it
        double ymax = s.axisMax > 0 ? s.axisMax : 300, top_v = 0;
        for (const r36sdyno::Point &pt : pl.pts)
            for (int m = 0; m < r36sdyno::N_METHODS; m++)
                if (showsMethod(pl, m, m0))
                    top_v = qMax(top_v, qMax(pt.hp[m] == pt.hp[m] ? pt.hp[m] : 0.0, pt.tq[m] == pt.tq[m] ? pt.tq[m] : 0.0));
        while (ymax < top_v)
            ymax += 50;
        auto Y = [&](double v) { return dyno.bottom() - v / ymax * dyno.height(); };
 
        // grid
        QPen grid(palette().mid().color());
        const double xstep = hi - lo > 4000 ? 1000 : 500, ystep = ymax > 400 ? 100 : 50;
        for (double r = lo; r <= hi + 1; r += xstep)
        {
            p.setPen(grid);
            p.drawLine(QPointF(X(r), dyno.top()), QPointF(X(r), dyno.bottom()));
            if (!par.isNull())
                p.drawLine(QPointF(X(r), par.top()), QPointF(X(r), par.bottom()));
            p.setPen(palette().text().color());
            if (X(r) + fontMetrics().horizontalAdvance(QString::number(r, 'f', 0)) / 2.0 <= width() - 2)
                p.drawText(QRectF(X(r) - 40, bottom + 2, 80, lh), Qt::AlignCenter, QString::number(r, 'f', 0));
        }
        for (double v = 0; v <= ymax + 0.1; v += ystep)
        {
            p.setPen(grid);
            p.drawLine(QPointF(dyno.left(), Y(v)), QPointF(dyno.right(), Y(v)));
            p.setPen(palette().text().color());
            p.drawText(QRectF(0, Y(v) - lh / 2.0, left - 6, lh), Qt::AlignRight | Qt::AlignVCenter, QString::number(v, 'f', 0));
        }
        p.setPen(palette().mid().color());
        p.drawRect(dyno);
 
        p.setRenderHint(QPainter::Antialiasing);   // smooth curves; the grid and frame above stay crisp
        // curves: main method thick, other shown methods thin dashed; Airflow dotted where MAF at max
        for (int m = 0; m < r36sdyno::N_METHODS; m++)
        {
            if (!showsMethod(pl, m, m0))
                continue;
            for (int which = 0; which < 2; which++)    // 0 = HP, 1 = ft-lb
            {
                QColor col = which == 0 ? r36sCsvColor(1) : r36sCsvColor(0);
                for (size_t i = 1; i < pl.pts.size(); i++)
                {
                    const r36sdyno::Point &a = pl.pts[i - 1], &b = pl.pts[i];
                    double va = which == 0 ? a.hp[m] : a.tq[m], vb = which == 0 ? b.hp[m] : b.tq[m];
                    if (!(va == va) || !(vb == vb))
                        continue;
                    Qt::PenStyle st = m == m0 ? Qt::SolidLine : Qt::DashLine;
                    if (m == r36sdyno::AIRFLOW && (a.mafAtMax || b.mafAtMax))
                        st = Qt::DotLine;
                    if (m == r36sdyno::ACCEL && (a.slip || b.slip))
                        st = Qt::DotLine;   // not locked in the gear: logged speed there
                    p.setPen(QPen(col, m == m0 ? 3 : 1, st));
                    p.drawLine(QPointF(X(a.rpm), Y(va)), QPointF(X(b.rpm), Y(vb)));
                }
            }
        }
 
        // parameter graph: each value on its own scale, names + values at the RPM line
        const QColor pc[] = { r36sCsvColor(2), r36sCsvColor(3), r36sCsvColor(4), r36sCsvColor(5) };
        if (!par.isNull())
        {
            p.setRenderHint(QPainter::Antialiasing, false);   // crisp frame
            p.setPen(palette().mid().color());
            p.drawRect(par);
            p.setRenderHint(QPainter::Antialiasing);
            for (size_t k = 0; k < params.size(); k++)
            {
                const int c = params[k];
                double vlo = 1e9, vhi = -1e9;
                for (int r = pl.firstRow; r <= pl.lastRow; r++)
                {
                    vlo = qMin(vlo, log.rows[r][c]);
                    vhi = qMax(vhi, log.rows[r][c]);
                }
                if (vhi - vlo < 1e-6)
                    vhi = vlo + 1;
                auto PY = [&](double v) { return par.bottom() - 4 - (v - vlo) / (vhi - vlo) * (par.height() - 8); };
                p.setPen(QPen(pc[k], 2));
                for (int r = pl.firstRow + 1; r <= pl.lastRow; r++)
                    p.drawLine(QPointF(X(pl.pts[r - 1 - pl.firstRow].rpm), PY(log.rows[r - 1][c])),
                               QPointF(X(pl.pts[r - pl.firstRow].rpm), PY(log.rows[r][c])));
                const QString legend = QString("%1: %2").arg(QString::fromStdString(log.names[c]))
                                           .arg(log.rows[pl.firstRow + ci][c], 0, 'f', 2);
                const QRect lr(par.left() + 4, par.top() + 2 + (int)k * lh, fontMetrics().horizontalAdvance(legend) + 8, lh);
                QColor lb = palette().base().color();
                lb.setAlpha(215);
                p.fillRect(lr, lb);
                p.drawText(lr.adjusted(4, 0, 0, 0), Qt::AlignLeft | Qt::AlignVCenter, legend);
            }
        }
 
        // RPM line through both graphs, dots on the main HP / ft-lb
        const double cx = X(cp.rpm);
        p.setPen(QPen(palette().text().color(), 1, Qt::DotLine));
        p.drawLine(QPointF(cx, dyno.top()), QPointF(cx, par.isNull() ? dyno.bottom() : par.bottom()));
        p.setPen(Qt::NoPen);
        if (cp.hp[m0] == cp.hp[m0])
        {
            p.setBrush(r36sCsvColor(1));
            p.drawEllipse(QPointF(cx, Y(cp.hp[m0])), 4, 4);
            p.setBrush(r36sCsvColor(0));
            p.drawEllipse(QPointF(cx, Y(cp.tq[m0])), 4, 4);
        }
    }
 
    void keyPressEvent(QKeyEvent *e) override
    {
        switch (e->key())
        {
        case Qt::Key_Up:    if (cur > 0) pickPull(cur - 1); break;
        case Qt::Key_Down:  if (cur + 1 < (int)pulls.size()) pickPull(cur + 1); break;
        case Qt::Key_Right: cursor++; break;
        case Qt::Key_Left:  cursor--; break;
        case Qt::Key_S:     wantSettings = true; accept(); return;
        case Qt::Key_F4:    reject(); return;                 // R36S: FN + L1 again = close (on / off)
        case Qt::Key_Return:
        case Qt::Key_Enter: savePull(); break;           // R36S: Y = Save pull
        default: QDialog::keyPressEvent(e); return;      // Esc (B) closes
        }
        if (!pulls.empty())
            cursor = qBound(0, cursor, (int)pulls[cur].pts.size() - 1);
        update();
    }
 
    void mousePressEvent(QMouseEvent *e) override
    {
        if (pulls.empty())
            return;
        const double x = e->pos().x();
        const std::vector<r36sdyno::Point> &pts = pulls[cur].pts;
        double best = 1e18;
        for (size_t i = 0; i < pts.size(); i++)
            if (qAbs(X(pts[i].rpm) - x) < best)
            {
                best = qAbs(X(pts[i].rpm) - x);
                cursor = (int)i;
            }
        update();
    }
 
private:
    r36sdyno::Log log;
    r36sdyno::Setup s;
    std::vector<r36sdyno::Pull> pulls;
    std::vector<int> params;
    int cur = 0, cursor = 0;
    double lo = 0, hi = 1;
    QRect dyno, par;
    QString srcPath;                           // R36S: Save pull - the log, its file columns, their decimals
    int srcCols = 0;
    QVector<int> srcDec;
 
    // R36S: Y (Enter) = Save pull. The pull on screen as its own CSV in datalogs/: every column of
    // the log plus HP and ft-lb of the main method, with about 2 s of log before and after (HP and
    // ft-lb 0 there). fastecu_Dyno_Pull<N>_<ECU ID>_<log date/time>.csv: it sorts with its log, the
    // CSV viewer and Dyno view open it like any log, and it goes in the Tune Manager zip.
    void savePull()
    {
        if (pulls.empty())
            return;
        const r36sdyno::Pull &pl = pulls[cur];
        const int m0 = mainMethod(pl);
        const int n = (int)log.rows.size();
        int pad = 20;                          // rows each side; from the time column when it has one
        if ((int)log.time.size() == n && pl.lastRow > pl.firstRow)
        {
            double dt = (log.time[pl.lastRow] - log.time[pl.firstRow]) / (pl.lastRow - pl.firstRow);
            if (dt > 5)
                dt /= 1000.0;                  // time in ms
            if (dt > 0)
                pad = qBound(5, int(2.0 / dt + 0.5), 200);
        }
        const int r0 = qMax(0, pl.firstRow - pad), r1 = qMin(n - 1, pl.lastRow + pad);
 
        static const QRegularExpression dateRe("(\\d{4}-\\d{2}-\\d{2}_\\d{2}h\\d{2}m\\d{2}s)");
        QString stamp = dateRe.match(QFileInfo(srcPath).fileName()).captured(1);
        if (stamp.isEmpty())
            stamp = QFileInfo(srcPath).lastModified().toString("yyyy-MM-dd_hh'h'mm'm'ss's'");
        QString id = r36sFormulaId(r36sCsvLogId(srcPath));   // an older log without one: the logger's / last ID
        if (id == "NoID")
            id.clear();                        // none known: no ID in the name either (falls back like its log)
        QDir dir(R36S_FILES_DIR + "datalogs");
        dir.mkpath(".");
        const QString name = QString("fastecu_Dyno_Pull%1_%2%3.csv").arg(cur + 1).arg(id.isEmpty() ? QString() : id + "_", stamp);
        const QString path = dir.filePath(name);
        if (QFile::exists(path))
        {
            QMessageBox q(QMessageBox::Question, "Save pull", name + " is already there.\nReplace it?\n\nY (Enter) = Yes    B (Esc) = No",
                          QMessageBox::Yes | QMessageBox::No, this);
            q.setDefaultButton(QMessageBox::Yes);
            if (q.exec() != QMessageBox::Yes)
                return;
        }
 
        // the log's own columns (not math worked out by the viewer, not the HP / ft-lb of an earlier save)
        QList<int> cols;
        for (int c = 0; c < srcCols && c < (int)log.names.size(); c++)
        {
            const QString cn = QString::fromStdString(log.names[c]);
            if (!cn.startsWith("Dyno HP (") && !cn.startsWith("Dyno ft-lb ("))
                cols << c;
        }
        const QString method = r36sdyno::methodName(m0);
        QFile f(path);
        if (!f.open(QIODevice::WriteOnly | QIODevice::Text | QIODevice::Truncate))
        {
            QMessageBox::warning(this, "Save pull", "Could not write " + path);
            return;
        }
        QTextStream os(&f);
        os << "Time";
        for (int c : cols)
            os << "," << QString::fromStdString(log.names[c]);
        os << ",Dyno HP (" << method << "),Dyno ft-lb (" << method << ")\n";
        auto num = [](double v, int dec) { return v == v ? QString::number(v, 'f', dec) : QString(); };   // NaN = empty
        for (int r = r0; r <= r1; r++)
        {
            os << (r < (int)log.time.size() ? QString::number(log.time[r], 'g', 15) : QString::number(r));
            for (int c : cols)
                os << "," << num(log.rows[r][c], srcDec.value(c, 3));
            if (r >= pl.firstRow && r <= pl.lastRow && r - pl.firstRow < (int)pl.pts.size())
            {
                const r36sdyno::Point &pt = pl.pts[r - pl.firstRow];
                os << "," << num(pt.hp[m0], 1) << "," << num(pt.tq[m0], 1);
            }
            else
                os << ",0,0";                  // before / after the pull
            os << "\n";
        }
        os.flush();
        f.close();
        if (f.error() != QFileDevice::NoError)
        {
            QMessageBox::warning(this, "Save pull", "Could not write all of " + path);
            return;
        }
        QMessageBox::information(this, "Save pull", "Saved " + name + "\nin datalogs (" + QString::number(r1 - r0 + 1) +
                                 " rows).\n\nOpen it from the CSV viewer's log list (Select).");
    }
 
    double X(double rpm) const { return dyno.left() + (rpm - lo) / qMax(1.0, hi - lo) * dyno.width(); }
 
    int mainMethod(const r36sdyno::Pull &pl) const
    {
        if (pl.has[s.mainMethod])
            return s.mainMethod;
        for (int m = 0; m < r36sdyno::N_METHODS; m++)
            if (pl.has[m])
                return m;
        return 0;
    }
    bool showsMethod(const r36sdyno::Pull &pl, int m, int m0) const { return pl.has[m] && (m == m0 || s.shown[m]); }
 
    // new pull: RPM range rounded to 500, RPM line at peak HP
    void pickPull(int k)
    {
        cur = k;
        if (pulls.empty())
            return;
        const r36sdyno::Pull &pl = pulls[cur];
        lo = std::floor(pl.rpmLo / 500.0) * 500.0;
        hi = std::ceil(pl.rpmHi / 500.0) * 500.0;
        if (hi <= lo)
            hi = lo + 500;
        const int m0 = mainMethod(pl);
        cursor = 0;
        for (size_t i = 0; i < pl.pts.size(); i++)
            if (pl.pts[i].hp[m0] > pl.pts[cursor].hp[m0])
                cursor = (int)i;
    }
 
    // no param_graph lines: wideband (or A/F sensor), boost, ignition timing
    void guessParams()
    {
        const std::vector<std::vector<const char *> > wants = {
            { "wideband", "a/f sensor #1" }, { "manifold relative", "boost" }, { "ignition total timing", "ignition timing" } };
        for (const auto &w : wants)
            for (const char *key : w)
            {
                bool found = false;
                for (const std::string &n : log.names)
                    if (QString::fromStdString(n).toLower().contains(key))
                    {
                        s.paramGraph.push_back(n);
                        found = true;
                        break;
                    }
                if (found)
                    break;
            }
    }
};
// ===== end R36S quick views =====
class R36SCsvViewer : public QWidget
{
public:
    explicit R36SCsvViewer(QWidget *parent) : QWidget(parent)
    {
        setFocusPolicy(Qt::StrongFocus);
        // R36S: save as you go: the quick view on screen is saved when FastECU quits
        QObject::connect(qApp, &QCoreApplication::aboutToQuit, this, [this]() { saveView(); });
        QVBoxLayout *layout = new QVBoxLayout(this);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->setSpacing(0);
        top = new QLabel(this);
        top->setTextFormat(Qt::RichText);
        top->setContentsMargins(6, 3, 6, 3);
        top->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);   // a long top line is cut off at the edge, never widens the window (R36S: the 2D/3D page shares that width)
        top->setMinimumWidth(1);
        layout->addWidget(top);
        split = new QSplitter(Qt::Horizontal, this);
        split->setHandleWidth(10);              // wide enough to grab with the stick cursor
        split->setStyleSheet("QSplitter::handle { background: #e3e3e3; }");   // R36S: plain light-grey bar on every system        
        split->setChildrenCollapsible(false);
        list = new R36SPaintBox(split);
        graphs = new R36SPaintBox(split);
        list->setMinimumWidth(90);
        graphs->setMinimumWidth(160);
        split->addWidget(list);
        split->addWidget(graphs);
        split->setStretchFactor(1, 1);
        split->setSizes(QList<int>() << 200 << 440);
        layout->addWidget(split, 1);
        overlay = new R36SPaintBox(this);
        overlay->hide();

        list->onPaint = [this](QPainter &p, const QRect &r) { paintList(p, r); };
        graphs->onPaint = [this](QPainter &p, const QRect &r) { paintGraphs(p, r); };
        overlay->onPaint = [this](QPainter &p, const QRect &r) { paintOverlay(p, r); };
        // R36S: A / left click acts where the pointer is (a hidden pointer never clicks, see R36SPointerHider):
        //   on a value in the list: highlight it and open its graph setup (same as Y on the highlight)
        //   on the graphs: move the dotted line there (saved logs; live has no dotted line)
        //   in graph setup / the log list: pick the option under the pointer
        list->onClick = [this](const QPoint &at) { clickList(at); };
        graphs->onClick = [this](const QPoint &at) { clickGraphs(at); };
        overlay->onClick = [this](const QPoint &at) { clickOverlay(at); };
        // Wheel (R36S right stick): zoom over the graphs, move the highlight over the list
        graphs->onWheel = [this](const QPoint &, int notches) {
            if (pickMode) return;
            zoom(notches > 0 ? 1.0 / 1.5 : 1.5);
            updateAll();
        };
        list->onWheel = [this](const QPoint &, int notches) {
            if (pickMode || shown.isEmpty()) return;
            stepSel(-notches);
            updateAll();
        };

        statusTimer = new QTimer(this);
        statusTimer->setInterval(1000);
        connect(statusTimer, &QTimer::timeout, this, [this]() { if (usingLive) finishLive(); });
    }

    // A new recording started (called from r36sCsvLiveStart)
    void liveStarted()
    {
        lastNewest = r36sCsvLive.path;
        if (pinned)
            return;
        usingLive = true;
        follow = true;
        win = 600;      // about 30 s at 20 rows a second
        pos = 0;
        pickMode = 0;
        applyAssignments();
        updateAll();
    }

    // File > Open log: the same newest-first list that Select opens
    void showLogList() { openLogList(); }    

    // Edit > View values / Edit > Math channels
    void showViewValues() { openViewValues(); }
    void showMath() { openMath(); }
        // Edit > Table view / Table views..., and a table sent from a map
    void showTableCycle() { cycleTable(); }
    void showTableViews() { openTableViews(); }
    void showDynoPulls() { r36sDynoReport(this, data()); }   // R36S: Edit > Dyno pulls in this log  
        // R36S: Edit > Dyno view (S inside it = Dyno settings, then the view again)
    void showDynoView()
    {
        for (;;)
        {
            R36SDynoView dv(this, data());
            dv.exec();
            if (!dv.wantSettings)
                return;
            r36sDynoSettings(this, data());
        }
    }
    void showDynoSettings() { r36sDynoSettings(this, data()); }   // R36S: Edit > Dyno settings
    void tableSent() { tableArrived(); }
    // Edit > Quick views... / Next quick view
    void showQuickViews() { openQuickViews(); }
    void showNextQuickView() { nextQuickView(); }    

    // R36S: save as you go. The quick view on screen gets the graphs on screen and its table on / off
    // written back (same as Replace with current) before anything that would lose them: the next
    // quick view, Edit > Quick views..., closing the viewer, quitting FastECU, Save / Open setup.
    // Values the view has that this log doesn't are kept. Nothing is saved on the display values.
    void saveView()
    {
        if (viewName.isEmpty() || data().names.isEmpty())
            return;
        QList<R36SQuickView> views = r36sQuickViews();
        for (R36SQuickView &v : views)
        {
            if (v.name.compare(viewName, Qt::CaseInsensitive) != 0)
                continue;
            QList<QPair<QString, R36SCsvPick> > picks = currentPicks();
            if (picks.isEmpty())
                return;                          // nothing on the graphs: keep what the view had
            for (const QPair<QString, R36SCsvPick> &e : v.picks)
            {
                bool inLog = false;
                for (const QString &n : data().names)
                    if (n.compare(e.first, Qt::CaseInsensitive) == 0)
                        inLog = true;
                if (!inLog)
                    picks << e;                  // not in this log: kept for the logs that have it
            }
            // table on / off as on screen; a view whose table hasn't been sent yet keeps its setting
            const bool table = r36sCsvTable.valid() ? tableMode != 0 : v.table;
            auto text = [](const QList<QPair<QString, R36SCsvPick> > &l) {
                QStringList t;
                for (const QPair<QString, R36SCsvPick> &e : l)
                    t << QString("%1%2%3 %4").arg(e.second.graph).arg(QChar(e.second.side)).arg(e.second.color).arg(e.first.toLower());
                t.sort();
                return t.join(";");
            };
            if (table == v.table && text(picks) == text(v.picks))
                return;                          // no change: nothing written
            v.picks = picks;
            v.table = table;
            r36sQuickViewsSave(views);
            return;
        }
    }
 
    // R36S: Logger Setup > Open setup replaced the quick views: the view on screen is shown as the
    // opened setup has it (not in that setup = back to the display values). Nothing is saved over it.
    void viewsReloaded()
    {
        if (viewName.isEmpty())
            return;
        R36SQuickView qv;
        if (!r36sQuickViewFind(viewName, qv))
        {
            applyQuickView(QString());
            return;
        }
        r36sCsvPicks.clear();                    // the opened setup's graphs for this view
        applyAssignments();
        updateAll();
    }

    // A live row arrived (called from r36sCsvLiveRow)
    void liveRowAdded(int dropped)
    {
        if (!usingLive)
        {
            // the same recording carried on after a pause: go back to following it
            if (!pinned && QFileInfo(file.path).fileName() == QFileInfo(r36sCsvLive.path).fileName())
            {
                usingLive = true;
                follow = true;
                win = 600;
                applyAssignments();
            }
            else
                return;
        }
        pos -= dropped;
        clampPos();
        if (follow)
            pos = data().rows() - 1;
        if (!repaintPending && isVisible())
        {
            repaintPending = true;
            QTimer::singleShot(100, this, [this]() { repaintPending = false; updateAll(); });
        }
    }

protected:
    // Recording stopped: read the finished log from the card, whole drive on screen
    void finishLive()
    {
        if (!usingLive || r36sCsvLiveActive())
        {
            updateAll();
            return;
        }
        QString path = r36sCsvLive.path;
        lastNewest = path;
        pinned = false;
        openLog(path);
        updateAll();
    }
    
        // X (right-click) anywhere in the viewer = Math window
    void contextMenuEvent(QContextMenuEvent *e) override
    {
        e->accept();
        openMath();
    }

    void showEvent(QShowEvent *e) override
    {
        QWidget::showEvent(e);
        refresh();
        statusTimer->start();
    }

    void hideEvent(QHideEvent *e) override
    {
        saveView();                  // R36S: save as you go (PC: the viewer window closed / hidden)
        statusTimer->stop();
        QWidget::hideEvent(e);
    }

    void resizeEvent(QResizeEvent *e) override
    {
        QWidget::resizeEvent(e);
        overlay->setGeometry(rect());
    }

    void keyPressEvent(QKeyEvent *e) override
    {
        const int key = e->key();
        const bool enter = key == Qt::Key_Return || key == Qt::Key_Enter;
        if (pickMode == 1)   // graph / side picker
        {
            // up/down: Graph, Side, Colour, Accept/Cancel rows; left/right: change the choice on that row
            if (key == Qt::Key_Up)          pickRow = qMax(0, pickRow - 1);
            else if (key == Qt::Key_Down)   pickRow = qMin(3, pickRow + 1);
            else if (key == Qt::Key_Left || key == Qt::Key_Right)
            {
                int d = key == Qt::Key_Left ? -1 : 1;
                if (pickRow == 0)      pickGraph = qBound(0, pickGraph + d, 4);
                else if (pickRow == 1) pickSide = d < 0 ? 'A' : 'B';
                else if (pickRow == 2) pickColor = qBound(0, pickColor + d, R36S_CSV_COLORS - 1);
                else                   pickCancel = d > 0;
            }
            else if (enter)                 activateOverlay();
            else if (key == Qt::Key_Escape) pickMode = 0;
            else return QWidget::keyPressEvent(e);
            updateAll();
            return;
        }
        if (pickMode == 2)   // log list
        {
            if (key == Qt::Key_Up)        logSel = qMax(0, logSel - 1);
            else if (key == Qt::Key_Down) logSel = qMin(logs.size() - 1, logSel + 1);
            else if (enter)               openFromList(logSel);
            else if (key == Qt::Key_Escape || key == Qt::Key_Space) pickMode = 0;
            else return QWidget::keyPressEvent(e);
            updateAll();
            return;
        }
                if (key == Qt::Key_F6 || key == Qt::Key_F4)   // R36S: FN + L1 (or FN + D-pad up) = Dyno view
        {
            showDynoView();
            return;
        }
        // R36S: left / right move the dotted line at one steady speed (no speed-up when held).
        // FN + D-pad left / right (F7 / F8) or Shift + arrows on a PC: fast steps.
        // On this desktop F7 / F8 are not the "send axis to 2D graph" keys (those belong to the FastECU window).
        const bool fastLeft  = key == Qt::Key_F7 || (key == Qt::Key_Left  && (e->modifiers() & Qt::ShiftModifier));
        const bool fastRight = key == Qt::Key_F8 || (key == Qt::Key_Right && (e->modifiers() & Qt::ShiftModifier));
        if (key == Qt::Key_Up)                    stepSel(-1);
        else if (key == Qt::Key_Down)             stepSel(1);
        else if (fastLeft || fastRight || key == Qt::Key_Left || key == Qt::Key_Right)
        {
            // R36S: D-pad / arrows = exactly 1 row at any zoom (see every logged point);
            // FN / Shift = 1/100 of the window (the old D-pad step) to get across a log fast.
            int step = (fastLeft || fastRight) ? qMax(1, win / R36S_CSV_STEP_DIV) : 1;
            moveMarker((fastLeft || key == Qt::Key_Left) ? -step : step);
        }
        else if (enter)                           openPicker();
        else if (key == Qt::Key_Space)            openLogList();
        else if (key == Qt::Key_S || key == Qt::Key_M) openMath();   // R36S: FN+A = S
        else if (key == Qt::Key_F3 || key == Qt::Key_Q || (key == Qt::Key_J && (e->modifiers() & Qt::ControlModifier)))   // R36S: FN + R1 (or FN + Y)
            nextQuickView();         
        else if (key == Qt::Key_T || (key == Qt::Key_I && (e->modifiers() & Qt::ControlModifier)))
            cycleTable();          
        else if (key == Qt::Key_V || (key == Qt::Key_H && (e->modifiers() & Qt::ControlModifier)))
            openViewValues();                                         // R36S: FN+X = Ctrl+H    
        else if (key == Qt::Key_Plus || key == Qt::Key_Equal || key == Qt::Key_PageUp)
            zoom(1.0 / 1.5);
        else if (key == Qt::Key_Minus || key == Qt::Key_PageDown)
            zoom(1.5);
        else
            return QWidget::keyPressEvent(e);
        updateAll();
    }

private:
    R36SCsvData file;            // a log read from the card
    bool usingLive = false;      // showing r36sCsvLive instead of file
    bool pinned = false;         // an older log was picked by hand: don't jump to the newest
    bool follow = false;         // live: keep the newest row on the marker
    bool repaintPending = false;
    QString lastNewest;
    int sel = 0, pos = 0, win = 600, listTop = 0;
    QVector<int> shown;          // columns in the list, in order (hidden ones left out: Edit > View values)
    int tableMode = 0;           // table view: 0 off, 1 table + graph 1, 2 whole table (FN+B)
    QHash<QString, int> tableByView;   // R36S: table on / off per quick view this session ("" = DefaultView)    
    int tCol0 = 0, tRow0 = 0;    // table view: first column / row in the window
    QRect tableRect;             // table view: where it was drawn last
    R36SCsvPair tPair;           // table view: the log values on the table's axes
    QString viewName;            // quick view on screen ("" = the display values)     
    int viewStart = 0;           // saved log: first row at the left edge (the dotted line is pos, anywhere in the window)
    int plotLeft = 0, plotWidth = 0;   // where the graphs were drawn last (for clicks)
        QPixmap graphsPic;           // R36S: the graph lines as last drawn (see paintGraphs)
    QString graphsKey;           // what graphsPic shows
    int graphsGen = 0;           // R36S: one more each time the log's numbers or the graph setup may have changed
    QVector<int> graph;          // per column: 0 = not shown, 1-4 = graph
    QVector<char> side;          // per column: 'A' or 'B'
    QVector<int> color;          // per column: 0-5, see r36sCsvColor
    int pickMode = 0;            // 0 none, 1 graph picker, 2 log list
    int pickGraph = 1;
    char pickSide = 'A';
    int pickColor = 0;
    int pickRow = 0;             // picker row with the focus: 0 graph, 1 side, 2 colour, 3 accept/cancel
    bool pickCancel = false;     // on row 3: Cancel highlighted instead of Accept
    QStringList logs;
    int logSel = 0, logTop = 0;
    QRect panel;
    QList<QPair<QRect, int> > hits;
    QLabel *top;
    QSplitter *split;
    R36SPaintBox *list, *graphs, *overlay;
    QTimer *statusTimer;

    const R36SCsvData &data() const { return usingLive ? r36sCsvLive : file; }
    int rowHeight() const { return fontMetrics().height() + 6; }
    void clampPos() { pos = qBound(0, pos, qMax(0, data().rows() - 1)); }

    void zoom(double f)
    {
        int rows = data().rows();
        int oldWin = win;
        win = qBound(20, int(win * f + 0.5), usingLive ? 6000 : qMax(40, rows * 2));
        if (usingLive)
            r36sCsvLiveKeep = win;
        if (follow)
            pos = rows - 1;
        if (!usingLive)
        {
            // keep the dotted line at the same place on the screen
            double at = oldWin > 0 ? double(pos - viewStart) / oldWin : 0.5;
            viewStart = pos - int(at * win + 0.5);
            clampView();
        }
    }

    // Saved log: the window never runs past the ends of the log (unless the log is shorter than the window)
    void clampView()
    {
        int rows = data().rows();
        viewStart = qBound(0, viewStart, qMax(0, rows - win));
    }

    // Saved log: scroll only when the dotted line reaches an edge
    void keepMarkerVisible()
    {
        if (pos < viewStart)
            viewStart = pos;
        else if (pos > viewStart + win)
            viewStart = pos - win;
        clampView();
    }

    void moveMarker(int step)
    {
        pos += step;
        clampPos();
        follow = usingLive && pos >= data().rows() - 1;
        if (!usingLive)
            keepMarkerVisible();
    }

    void refresh()
    {
        if (r36sCsvLiveActive() && !pinned)
        {
            if (!usingLive)
            {
                usingLive = true;
                win = 600;
                applyAssignments();
            }
            follow = true;
            pos = data().rows() - 1;
            clampPos();
            updateAll();
            return;
        }
        if (usingLive)
        {
            finishLive();
            return;
        }
        QStringList all = r36sCsvLogList();
        QString newest = all.value(0);
        if (!pinned && !newest.isEmpty() && newest != lastNewest)
        {
            lastNewest = newest;
            openLog(newest);
        }
        updateAll();
    }

    void openLog(const QString &path)
    {
        r36sCsvLoad(path, file);
        usingLive = false;
        follow = false;
        int rows = file.rows();
        win = qMax(20, rows);        // whole log on screen first
        pos = rows / 2;
        viewStart = 0;        
        applyAssignments();
    }

    void openFromList(int i)
    {
        QString path = logs.value(i);
        pickMode = 0;
        if (path.isEmpty())
            return;
        bool isLive = r36sCsvLiveActive() &&
                      QFileInfo(r36sCsvLive.path).fileName() == QFileInfo(path).fileName();
        pinned = i != 0 && !isLive;
        if (isLive)
        {
            usingLive = true;
            follow = true;
            win = 600;
            applyAssignments();
            pos = data().rows() - 1;
        }
        else
            openLog(path);
        lastNewest = logs.value(0);
    }

    // ---- R36S: quick views ----
    // The graphs on screen now, as a quick view
    QList<QPair<QString, R36SCsvPick> > currentPicks() const
    {
        QList<QPair<QString, R36SCsvPick> > out;
        const R36SCsvData &d = data();
        for (int k = 0; k < d.names.size() && k < graph.size(); k++)
            if (graph.at(k) > 0)
                out << qMakePair(d.names.at(k), R36SCsvPick{ graph.at(k), side.value(k, 'A'), color.value(k, 0) });
        return out;
    }
 
    // Put a quick view on screen ("" = back to the display values)
    void applyQuickView(const QString &name)
    {
        saveView();                                          // R36S: save as you go: the view being left
        tableByView.insert(viewName.toLower(), tableMode);   // the view being left keeps its table on / off
        r36sCsvViewTables.insert(viewName.toLower(), r36sCsvTable);   // R36S: ... and its own table
        r36sCsvTable = r36sCsvViewTables.value(name.toLower());       // the new view's table (none sent = none)
        tCol0 = tRow0 = 0;
        pickMode = 0;
        viewName = name;
        r36sCsvPicks.clear();                    // the view decides the graphs; picks made after it still count
        R36SQuickView qv;
        if (tableByView.contains(name.toLower()))
            tableMode = tableByView.value(name.toLower());   // as it was when you left this view
        else if (!name.isEmpty() && r36sQuickViewFind(name, qv))
            tableMode = qv.table ? 1 : 0;        // first visit: as the view was saved
        else
            tableMode = 0;                       // DefaultView: off until you turn it on there (FN+B)
        if (!r36sCsvTable.valid())
            tableMode = 0;
        if (tableMode)
            ensurePair(false);                   // the table's saved axes
        applyAssignments();
        updateAll();
    }
 
    // FN+Y (Ctrl+J) / Q: the next quick view; after the last one, back to the display values
    void nextQuickView()
    {
        QList<R36SQuickView> views = r36sQuickViews();
        if (views.isEmpty())
        {
            QMessageBox::information(this, "Quick views", "No quick views yet: put values on the graphs, then "
                                                          "Edit > Quick views... > Save current as new.");
            return;
        }
        int at = -1;
        for (int i = 0; i < views.size(); i++)
            if (views.at(i).name.compare(viewName, Qt::CaseInsensitive) == 0) at = i;
        applyQuickView(at + 1 < views.size() ? views.at(at + 1).name : QString());
    }
 
    // Edit > Quick views...
    void openQuickViews()
    {
        pickMode = 0;
        saveView();                              // R36S: the list starts from the view on screen as it is now
        const QString before = viewName;
        QList<QPair<QString, QString> > renamed;   // R36S: renamed / deleted in the window
        QString open = r36sCsvQuickViewsWindow(this, currentPicks(), tableMode != 0, viewName, renamed);
        for (const QPair<QString, QString> &r : renamed)
        {
            // R36S: a view's table and table on / off follow its new name (deleted: gone)
            if (r36sCsvViewTables.contains(r.first))
            {
                R36SCsvTable t = r36sCsvViewTables.take(r.first);
                if (!r.second.isEmpty())
                    r36sCsvViewTables.insert(r.second, t);
            }
            if (tableByView.contains(r.first))
            {
                int m = tableByView.take(r.first);
                if (!r.second.isEmpty())
                    tableByView.insert(r.second, m);
            }
        }
        if (!before.isEmpty() && viewName.isEmpty())
        {
            // R36S: the view on screen was deleted: back to the display values, with their table
            r36sCsvTable = r36sCsvViewTables.value(QString());
            tableMode = r36sCsvTable.valid() ? tableByView.value(QString(), 0) : 0;
            tCol0 = tRow0 = 0;
            r36sCsvPicks.clear();
            applyAssignments();
        }
        if (!open.isEmpty())
            applyQuickView(open);
        else
            updateAll();
    }
    // Up / down in the list: to the next shown value (hidden ones are skipped)
    void stepSel(int by)
    {
        if (shown.isEmpty())
            return;
        int row = shown.indexOf(sel);
        row = row < 0 ? 0 : qBound(0, row + by, shown.size() - 1);
        sel = shown.at(row);
    }
 
    // Edit > View values (FN+X): which values are in the list
    void openViewValues()
    {
        pickMode = 0;
        QStringList hidden = r36sCsvHiddenNames();
        bool math = false;
        if (r36sCsvViewValues(this, data().names, hidden, math))
        {
            if (!r36sCsvHiddenSave(hidden))
                QMessageBox::warning(this, "View values", "Could not write " + R36S_FILES_DIR + "log_setup.txt");
            applyAssignments();
        }
        updateAll();
        if (math)
            openMath();
    }

    // Math window: add / edit math channels on this log (shared with Logger Setup > Math)
    void openMath()
    {
        pickMode = 0;
        QString name;
        if (!r36sCsvMathWindow(this, data(), pos, name))
        {
            updateAll();
            return;
        }
        if (usingLive)
            r36sCsvLive.recalc();
        else if (!file.path.isEmpty())
        {
            QString path = file.path;      // a copy: r36sCsvLoad clears file first
            r36sCsvLoad(path, file);
        }
        applyAssignments();
        int k = data().names.indexOf(name);
        if (k >= 0)
            sel = k;                       // the new / edited channel is highlighted: Y to graph it
        clampPos();
        updateAll();
    }

    // Display values first (2 per graph, A then B), then anything picked by hand this session
    void applyAssignments()
    {
        graphsGen++;                     // R36S: the graph picture is drawn again
        const R36SCsvData &d = data();
        int n = d.names.size();
        graph = QVector<int>(n, 0);
        side = QVector<char>(n, 'A');
        color = QVector<int>(n, 0);
        for (int k = 0; k < n; k++)
            color[k] = k % R36S_CSV_COLORS;
        QList<int> show;
        for (const QString &want : r36sCsvDisplayNames())
            for (int k = 0; k < n; k++)
                if (!show.contains(k) && d.names.at(k).compare(want, Qt::CaseInsensitive) == 0)
                    show << k;
        if (show.isEmpty())   // names not matched (IDs in log_setup.txt): display values are written first
        {
            int count = r36sDisplayIds.isEmpty() ? 6 : r36sDisplayIds.size();
            for (int k = 0; k < n && k < count; k++)
                show << k;
        }

        R36SQuickView qv;
        if (!viewName.isEmpty() && r36sQuickViewFind(viewName, qv))
        {
            // R36S: a quick view (FN+Y) picks the graphs in place of the display values
            for (const QPair<QString, R36SCsvPick> &e : qv.picks)
                for (int k = 0; k < n; k++)
                    if (d.names.at(k).compare(e.first, Qt::CaseInsensitive) == 0)
                    {
                        graph[k] = e.second.graph;
                        side[k] = e.second.side;
                        color[k] = e.second.color;
                    }
        }
        else



        for (int i = 0; i < show.size() && i < 6; i++)
        {
            graph[show.at(i)] = i / 2 + 1;
            side[show.at(i)] = (i % 2) ? 'B' : 'A';
            color[show.at(i)] = i;   // the 6 display values start with 6 different colours
        }
        for (int k = 0; k < n; k++)
        {
            auto it = r36sCsvPicks.constFind(d.names.at(k));
            if (it != r36sCsvPicks.constEnd())
            {
                graph[k] = it.value().graph;
                side[k] = it.value().side;
                color[k] = it.value().color;
            }
        }
        // R36S: values hidden with Edit > View values: not in the list, not graphed
        QStringList hidden = r36sCsvHiddenNames();
        shown.clear();
        for (int k = 0; k < n; k++)
        {
            bool hide = false;
            for (const QString &h : hidden)
                if (d.names.at(k).compare(h, Qt::CaseInsensitive) == 0) { hide = true; break; }
            if (hide)
                graph[k] = 0;
            else
                shown << k;
        }
        if (!shown.contains(sel))
            sel = shown.isEmpty() ? 0 : shown.first();
    }

    void openPicker()
    {
        if (data().names.isEmpty() || !shown.contains(sel))
            return;
        pickGraph = qMax(1, graph.value(sel));   // its graph now (a value not on a graph starts at 1)
        pickSide = side.value(sel, 'A');
        pickColor = color.value(sel, 0);
        pickRow = 0;
        pickCancel = false;
        pickMode = 1;
        updateAll();
    }

    void applyPicker()
    {
        if (sel >= 0 && sel < graph.size())
        {
            graph[sel] = pickGraph;
            side[sel] = pickSide;
            color[sel] = pickColor;
            r36sCsvPicks.insert(data().names.at(sel), R36SCsvPick{ pickGraph, pickSide, pickColor });
        }
        pickMode = 0;
    }

    void openLogList()
    {
        logs = r36sCsvLogList();
        if (logs.isEmpty())
            return;
        logSel = 0;
        for (int i = 0; i < logs.size(); i++)
            if (QFileInfo(logs.at(i)).fileName() == QFileInfo(data().path).fileName())
                logSel = i;
        pickMode = 2;
        updateAll();
    }

    QString valueText(int k) const
    {
        const R36SCsvData &d = data();
        if (d.rows() == 0 || k < 0 || k >= d.cols.size())
            return "--";
        return QString::number(d.cols.at(k).at(qBound(0, pos, d.rows() - 1)), 'f', d.dec.at(k));
    }

    void updateAll()
    {
        const R36SCsvData &d = data();
        QString name = d.path.isEmpty() ? QString("No logs in %1datalogs").arg(R36S_FILES_DIR)
                                        : QFileInfo(d.path).fileName();
        QString text = name.toHtmlEscaped();
        // R36S: the quick view on screen (DefaultView = the display values, no quick view)
        text += "&nbsp;&nbsp;&middot;&nbsp;&nbsp;<b>" + (viewName.isEmpty() ? QString("DefaultView") : viewName.toHtmlEscaped()) + "</b>";
        if (d.rows() > 1)
        {
            double t0 = d.t0, span = d.time.last() - t0;
            double secsPerRow = (d.time.last() - d.time.first()) / (d.rows() - 1);
            text += QString("&nbsp;&nbsp;&middot;&nbsp;&nbsp;%1 s of %2 s&nbsp;&nbsp;&middot;&nbsp;&nbsp;window %3 s")
                        .arg(d.time.at(qBound(0, pos, d.rows() - 1)) - t0, 0, 'f', 1)
                        .arg(span, 0, 'f', 1)
                        .arg(win * secsPerRow, 0, 'f', 0);
        }
        if (usingLive)
            text += r36sCsvLiveActive() ? "&nbsp;&nbsp;<b style=\"color:#1a8f3c\">LIVE</b>"
                                        : "&nbsp;&nbsp;(recording stopped)";
        top->setText(text);
        overlay->setVisible(pickMode != 0);
        overlay->raise();
        list->update();
        graphs->update();
        overlay->update();
    }

    void paintList(QPainter &p, const QRect &r)
    {
        const R36SCsvData &d = data();
        p.fillRect(r, palette().base());
        QFontMetrics fm(font());
        int rh = rowHeight();
        int visible = qMax(1, r.height() / rh);
        int selRow = qMax(0, shown.indexOf(sel));   // listTop and rows count shown values only
        if (selRow < listTop) listTop = selRow;
        if (selRow >= listTop + visible) listTop = selRow - visible + 1;
        listTop = qMax(0, listTop);
        int tagW = fm.horizontalAdvance("4B") + 8;
        if (shown.isEmpty() && !d.names.isEmpty())
        {
            p.setPen(palette().text().color());
            p.drawText(r.adjusted(6, 6, -6, -6), Qt::AlignTop | Qt::AlignLeft | Qt::TextWordWrap,
                       "All values are hidden.\nEdit > View values (FN+X) to bring them back.");
        }
        for (int i = 0; i < visible && listTop + i < shown.size(); i++)
        {
            int k = shown.at(listTop + i);
            QRect row(r.x(), r.y() + i * rh, r.width(), rh);
            bool on = k == sel;
            if (on)
                p.fillRect(row, palette().highlight());
            QColor ink = on ? palette().highlightedText().color() : palette().text().color();
            QRect box(row.x() + 5, row.y() + (rh - 10) / 2, 10, 10);
            if (graph.value(k))
                p.fillRect(box, r36sCsvColor(color.value(k)));
            else
            {
                p.setPen(ink);
                p.drawRect(box.adjusted(0, 0, -1, -1));
            }
            QRect tag(row.right() - tagW, row.y(), tagW - 4, rh);
            if (graph.value(k))
            {
                p.setPen(ink);
                p.drawText(tag, Qt::AlignVCenter | Qt::AlignRight, QString("%1%2").arg(graph.value(k)).arg(side.value(k)));
            }
            QString val = valueText(k);
            int valW = fm.horizontalAdvance(val) + 8;
            QRect valR(tag.left() - valW, row.y(), valW, rh);
            p.setPen(ink);
            p.drawText(valR, Qt::AlignVCenter | Qt::AlignRight, val);
            QRect nameR(box.right() + 6, row.y(), valR.left() - box.right() - 8, rh);
            p.drawText(nameR, Qt::AlignVCenter | Qt::AlignLeft, fm.elidedText(d.names.at(k), Qt::ElideRight, nameR.width()));
        }
    }

    // ---- R36S: table view (Send To CSV Viewer) ----
    // FN+B (Ctrl+I / T): graphs only <-> table + graph 1. The value list always stays on the left.
    void cycleTable()
    {
        if (!r36sCsvTable.valid())
        {
            QMessageBox::information(this, "Table view", "Send a table here first: on a map press FN + D-pad right "
                                                         "(F8), or use its menu: Send To CSV Viewer.");
            return;
        }
        tableMode = tableMode ? 0 : 1;
        if (tableMode == 1)
            ensurePair(true);
        updateAll();
    }
 
    // A table was sent (r36sCsvTableShow)
    void tableArrived()
    {
        pickMode = 0;
        tCol0 = tRow0 = 0;
        if (tableMode == 0)
            tableMode = 1;
        updateAll();
        QTimer::singleShot(0, this, [this]() { ensurePair(true); updateAll(); });
    }
 
    // The saved axes for this table; ask = ask for them when there are none yet
    void ensurePair(bool ask)
    {
        const R36SCsvTable &t = r36sCsvTable;
        QMap<QString, R36SCsvPair> pairs = r36sCsvTablePairs();
        tPair = pairs.value(t.title);
        bool missing = (t.useX() && tPair.x.isEmpty()) || (t.useY() && tPair.y.isEmpty());
        if (!missing || !ask || data().names.isEmpty())
            return;
        R36SCsvPair p = tPair;
        if (r36sCsvTableAxes(this, t.title, t.useX() ? t.xName : QString(), t.useY() ? t.yName : QString(),
                             data().names, p))
        {
            pairs.insert(t.title, p);
            r36sCsvTablePairsSave(pairs);
            tPair = p;
        }
    }
 
    // Edit > Table views...
    void openTableViews()
    {
        pickMode = 0;
        if (r36sCsvTableViews(this, data().names))
            tPair = r36sCsvTablePairs().value(r36sCsvTable.title);
        updateAll();
    }
 
    // The table, the dot at the dotted line, the trail of the last 2 s and the value under the dot
    void paintTable(QPainter &p, const QRect &area)
    {
        const R36SCsvTable &t = r36sCsvTable;
        const R36SCsvData &d = data();
        QFontMetrics fm(p.font());
        const int fh = fm.height();
        p.setPen(palette().mid().color());
        p.drawLine(area.left(), area.top(), area.right(), area.top());
        QRect head(area.x() + 4, area.y() + 2, area.width() - 8, fh + 2);
        QRect body = area.adjusted(2, fh + 5, -2, -3);
 
        auto colOf = [&d](const QString &n) {
            for (int k = 0; k < d.names.size(); k++)
                if (!n.isEmpty() && d.names.at(k).compare(n, Qt::CaseInsensitive) == 0) return k;
            return -1;
        };
        const bool useX = t.useX(), useY = t.useY();
        const int kx = useX ? colOf(tPair.x) : -1, ky = useY ? colOf(tPair.y) : -1;
        const int row = qBound(0, pos, qMax(0, d.rows() - 1));
        QString note;
        if ((useX && !t.xNum) || (useY && !t.yNum))
            note = "This table's axis has no numbers in the ROM, so the log can't be placed on it.";
        else if ((useX && tPair.x.isEmpty()) || (useY && tPair.y.isEmpty()))
            note = "Pick the axis values: Edit > Table views..., or send the table again.";
        else if ((useX && kx < 0) || (useY && ky < 0))
            note = "Not in this log: " + QStringList({ useX && kx < 0 ? tPair.x : QString(),
                                                       useY && ky < 0 ? tPair.y : QString() }).join(" ").trimmed();
        const bool dot = note.isEmpty() && d.rows() > 0;
        auto posX = [&](int r) { return useX && kx >= 0 ? r36sAxisPos(t.x, d.cols.at(kx).value(r)) : 0.0; };
        auto posY = [&](int r) { return useY && ky >= 0 ? r36sAxisPos(t.y, d.cols.at(ky).value(r)) : 0.0; };
        const int trail = 40;                      // rows in the trail (about 2 s at 20 rows a second)
 
        double lo = DBL_MAX, hi = -DBL_MAX, widest = 0;
        for (const QVector<double> &zr : t.z)
            for (double v : zr) { lo = qMin(lo, v); hi = qMax(hi, v); widest = qMax(widest, qAbs(v)); }
        const QString widestText = QString::number(-widest, 'f', t.dec);
        QColor ink("#2C2C2A");
 
        if (!t.oneRow())
        {
            // ---- 2-D table: grid with the Y labels on the left and the X labels on top ----
            const int nx = t.x.size(), ny = t.y.size();
            int labW = 0;
            for (const QString &s : t.yText) labW = qMax(labW, fm.horizontalAdvance(s));
            labW += 6;
            QRect grid(body.x() + labW, body.y() + fh + 2, body.width() - labW, body.height() - fh - 2);
            if (grid.width() < 20 || grid.height() < 10)
                return;
            const int minW = fm.horizontalAdvance(widestText) + 6, minH = fh + 2;
            const int visX = tableMode == 2 ? nx : qBound(1, grid.width() / minW, nx);
            const int visY = tableMode == 2 ? ny : qBound(1, grid.height() / minH, ny);
            const double cw = double(grid.width()) / visX, ch = double(grid.height()) / visY;
            const bool numbers = cw >= fm.horizontalAdvance(widestText) + 2 && ch >= fh - 1;
            double fx = dot ? posX(row) : 0, fy = dot ? posY(row) : 0;
            // the window only jumps when the dot gets to its edge
            if (visX < nx)
            {
                int c = int(fx + 0.5);
                if (c < tCol0 + 1 || c > tCol0 + visX - 2) tCol0 = c - visX / 2;
                tCol0 = qBound(0, tCol0, nx - visX);
            }
            else tCol0 = 0;
            if (visY < ny)
            {
                int r = int(fy + 0.5);
                if (r < tRow0 + 1 || r > tRow0 + visY - 2) tRow0 = r - visY / 2;
                tRow0 = qBound(0, tRow0, ny - visY);
            }
            else tRow0 = 0;
            auto cellRect = [&](int i, int j) {
                return QRectF(grid.x() + (i - tCol0) * cw, grid.y() + (j - tRow0) * ch, cw, ch);
            };
            for (int j = tRow0; j < tRow0 + visY; j++)
                for (int i = tCol0; i < tCol0 + visX; i++)
                {
                    QRectF c = cellRect(i, j);
                    double v = t.z.value(j).value(i);
                    p.fillRect(c, r36sTableColor(v, lo, hi));
                    p.setPen(palette().base().color());
                    p.drawRect(c);
                    if (numbers)
                    {
                        p.setPen(ink);
                        p.drawText(c, Qt::AlignCenter, QString::number(v, 'f', t.dec));
                    }
                }
            // axis labels (every one that fits)
            p.setPen(palette().text().color());
            int stepX = qMax(1, int(fm.horizontalAdvance(t.xText.value(0) + "00") / cw) + 1);
            for (int i = tCol0; i < tCol0 + visX; i++)
                if ((i - tCol0) % stepX == 0)
                {
                    QRectF c = cellRect(i, tRow0);
                    p.drawText(QRectF(c.x(), body.y(), c.width() * stepX, fh), Qt::AlignLeft | Qt::AlignVCenter,
                               t.xText.value(i));
                }
            int stepY = ch >= fh - 1 ? 1 : int((fh + 1) / ch) + 1;
            for (int j = tRow0; j < tRow0 + visY; j++)
                if ((j - tRow0) % stepY == 0)
                {
                    QRectF c = cellRect(tCol0, j);
                    p.drawText(QRectF(body.x(), c.y(), labW - 4, ch), Qt::AlignRight | Qt::AlignVCenter, t.yText.value(j));
                }
            if (!dot)
            {
                p.drawText(head, Qt::AlignVCenter | Qt::AlignLeft, fm.elidedText(t.title + ":  " + note, Qt::ElideRight, head.width()));
                return;
            }
            // the 4 cells the ECU blends, the trail and the dot (cell centres = the axis values)
            p.save();
            p.setClipRect(grid);
            p.setRenderHint(QPainter::Antialiasing);
            int c0 = qBound(0, int(fx), qMax(0, nx - 2)), r0 = qBound(0, int(fy), qMax(0, ny - 2));
            QRectF box = cellRect(c0, r0).united(cellRect(qMin(nx - 1, c0 + 1), qMin(ny - 1, r0 + 1)));
            p.setPen(QPen(ink, 2));
            p.setBrush(Qt::NoBrush);
            p.drawRect(box);
            auto at = [&](double ix, double iy) {
                return QPointF(grid.x() + (ix - tCol0 + 0.5) * cw, grid.y() + (iy - tRow0 + 0.5) * ch);
            };
            p.setPen(Qt::NoPen);
            for (int k = trail; k >= 2; k -= 2)
            {
                int rr = row - k;
                if (rr < 0) continue;
                QColor c("#26215C");
                c.setAlphaF(0.75 * (1.0 - double(k) / (trail + 2)));
                p.setBrush(c);
                p.drawEllipse(at(posX(rr), posY(rr)), 2.5, 2.5);
            }
            p.setBrush(QColor("#26215C"));
            p.setPen(QPen(Qt::white, 1.5));
            p.drawEllipse(at(fx, fy), 5.5, 5.5);
            p.restore();
            // readout: the log values and the table value between the 4 cells
            int c1 = qMin(nx - 1, c0 + 1), r1 = qMin(ny - 1, r0 + 1);
            double ax = qBound(0.0, fx - c0, 1.0), ay = qBound(0.0, fy - r0, 1.0);
            double z = (1 - ay) * ((1 - ax) * t.z[r0][c0] + ax * t.z[r0][c1]) + ay * ((1 - ax) * t.z[r1][c0] + ax * t.z[r1][c1]);
            QString txt = QString("%1  %2 / %3  ->  %4 %5     between %6-%7, %8-%9")
                              .arg(t.title)
                              .arg(QString::number(d.cols.at(kx).value(row), 'f', qMin(2, d.dec.value(kx))))
                              .arg(QString::number(d.cols.at(ky).value(row), 'f', qMin(2, d.dec.value(ky))))
                              .arg(QString::number(z, 'f', t.dec + 1)).arg(t.zName)
                              .arg(t.xText.value(c0)).arg(t.xText.value(c1)).arg(t.yText.value(r0)).arg(t.yText.value(r1));
            p.setPen(palette().text().color());
            p.drawText(head, Qt::AlignVCenter | Qt::AlignLeft, fm.elidedText(txt, Qt::ElideRight, head.width()));
            return;
        }
 
        // ---- one-row table (MAF scaling ...): the cells wrap into rows, axis value small on top ----
        const int n = t.n1();
        const QVector<double> &ax = t.axis1();
        const QStringList &axT = t.text1();
        const int k1 = useX ? kx : ky;
        int textW = fm.horizontalAdvance(widestText);
        for (const QString &s : axT) textW = qMax(textW, fm.horizontalAdvance(s));
        const int perRow = qBound(1, body.width() / (textW + 10), qMax(1, n));
        const int rowsN = (n + perRow - 1) / perRow;
        int cellH = 2 * fh + 4;
        int visRows = qMax(1, body.height() / cellH);
        if (tableMode == 2 || visRows >= rowsN)
        {
            visRows = rowsN;
            cellH = qMin(2 * fh + 8, qMax(fh + 2, body.height() / qMax(1, rowsN)));
        }
        const double cw = double(body.width()) / perRow;
        const double fi = dot ? r36sAxisPos(ax, d.cols.at(k1).value(row)) : 0;
        if (visRows < rowsN)
        {
            int r = int(fi + 0.5) / perRow;
            if (r < tRow0 || r > tRow0 + visRows - 1) tRow0 = r - visRows / 2;
            tRow0 = qBound(0, tRow0, rowsN - visRows);
        }
        else tRow0 = 0;
        auto cellRect = [&](int i) {
            return QRectF(body.x() + (i % perRow) * cw, body.y() + (i / perRow - tRow0) * cellH, cw, cellH);
        };
        const int i0 = qBound(0, int(fi), qMax(0, n - 2));
        for (int i = tRow0 * perRow; i < qMin(n, (tRow0 + visRows) * perRow); i++)
        {
            QRectF c = cellRect(i).adjusted(1, 1, -1, -1);
            bool on = dot && (i == i0 || i == i0 + 1);
            p.fillRect(c, on ? QColor("#B5D4F4") : palette().alternateBase().color());
            p.setPen(on ? QPen(QColor("#185FA5"), 1.6) : QPen(palette().mid().color(), 0.5));
            p.drawRect(c);
            p.setPen(on ? QColor("#0C447C") : palette().text().color());
            if (cellH >= 2 * fh)
            {
                p.drawText(c.adjusted(2, 0, -4, 0), Qt::AlignTop | Qt::AlignRight, axT.value(i));
                p.setPen(on ? QColor("#042C53") : palette().text().color());
                p.drawText(c.adjusted(2, 0, -4, -1), Qt::AlignBottom | Qt::AlignRight, QString::number(t.v1(i), 'f', t.dec));
            }
            else
                p.drawText(c.adjusted(2, 0, -4, 0), Qt::AlignVCenter | Qt::AlignRight, QString::number(t.v1(i), 'f', t.dec));
        }
        if (!dot)
        {
            p.setPen(palette().text().color());
            p.drawText(head, Qt::AlignVCenter | Qt::AlignLeft, fm.elidedText(t.title + ":  " + note, Qt::ElideRight, head.width()));
            return;
        }
        // the dot between the two cells in use; across a row wrap it sits on the nearer side
        auto at = [&](double f) {
            int i = qBound(0, int(f), qMax(0, n - 2));
            double fr = qBound(0.0, f - i, 1.0);
            QRectF a = cellRect(i), b = cellRect(qMin(n - 1, i + 1));
            if (qAbs(a.y() - b.y()) < 1)
                return QPointF(a.center().x() + fr * cw, a.center().y());
            return fr < 0.5 ? QPointF(a.center().x() + fr * cw, a.center().y())
                            : QPointF(b.center().x() - (1 - fr) * cw, b.center().y());
        };
        p.save();
        p.setClipRect(body);
        p.setRenderHint(QPainter::Antialiasing);
        p.setPen(Qt::NoPen);
        for (int k = trail; k >= 2; k -= 2)
        {
            int rr = row - k;
            if (rr < 0) continue;
            QColor c("#D85A30");
            c.setAlphaF(0.75 * (1.0 - double(k) / (trail + 2)));
            p.setBrush(c);
            p.drawEllipse(at(r36sAxisPos(ax, d.cols.at(k1).value(rr))), 2.5, 2.5);
        }
        p.setBrush(QColor("#D85A30"));
        p.setPen(QPen(Qt::white, 1.5));
        p.drawEllipse(at(fi), 5.5, 5.5);
        p.restore();
        double fr = qBound(0.0, fi - i0, 1.0);
        double z = t.v1(i0) + fr * (t.v1(qMin(n - 1, i0 + 1)) - t.v1(i0));
        QString txt = QString("%1  %2  ->  %3 %4     cells %5 and %6")
                          .arg(t.title)
                          .arg(QString::number(d.cols.at(k1).value(row), 'f', qMin(3, qMax(2, d.dec.value(k1)))))
                          .arg(QString::number(z, 'f', t.dec + 1)).arg(t.zName)
                          .arg(i0 + 1).arg(qMin(n, i0 + 2));
        p.setPen(palette().text().color());
        p.drawText(head, Qt::AlignVCenter | Qt::AlignLeft, fm.elidedText(txt, Qt::ElideRight, head.width()));
    }
   
    void paintGraphs(QPainter &p, const QRect &rAll)
    {
        QRect r = rAll;                  // R36S: the table view takes the bottom part
        const R36SCsvData &d = data();
        QFont small = font();
        small.setPointSizeF(qMax(6.0, small.pointSizeF() - 1));
        p.setFont(small);
        QFontMetrics sfm(small);
        if (d.rows() == 0)
        {
            p.fillRect(r, palette().base());
            p.setPen(palette().text().color());
            p.drawText(r, Qt::AlignCenter, d.names.isEmpty() ? "No log loaded" : "Waiting for data");
            return;
        }
 
        // R36S: table view: the table at the bottom, graph 1 above it
        tableRect = QRect();
        if (tableMode && r36sCsvTable.valid())
        {
            int th = r.height() * 62 / 100;
            tableRect = QRect(r.x(), r.bottom() - th + 1, r.width(), th);
            r.setBottom(tableRect.top() - 1);
        }
        const bool graphsFit = tableRect.isNull() || r.height() >= 40;
 
        // R36S: only the graphs that have a value on them share the height (an empty Graph 2 takes no room)
        QList<int> used;
        for (int g = 1; g <= 4; g++)
            if (graph.contains(g))
                used << g;
        if (!tableRect.isNull() && used.size() > 1)
            used = used.mid(0, 1);       // R36S: with the table: the first graph only
        const int L = sfm.horizontalAdvance("-00000") + 6, R = L, hh = sfm.height() + 4;
        plotLeft = r.x() + L;
        plotWidth = r.width() - L - R;
        // Live: the newest row (pos) is on the right edge, so the window fills the whole graph.
        // A saved log: the window starts at viewStart and the dotted line (pos) can be anywhere in it.
        const bool liveEdge = usingLive;
        const int rows = d.rows(), a = liveEdge ? pos - win : viewStart;
 
        // Where each graph goes and the values on it (side A first, then B)
        QVector<R36SCsvSlot> panes;
        const int G = used.size();
        for (int gi = 0; gi < G; gi++)
        {
            R36SCsvSlot s;
            s.g = used.at(gi);
            int gh = r.height() / G, y0 = r.y() + gi * gh;
            s.box = QRect(r.x(), y0, r.width(), gi == G - 1 ? r.bottom() - y0 + 1 : gh);
            s.head = QRect(s.box.x(), s.box.y(), s.box.width(), hh);
            s.plot = QRect(s.box.x() + L, s.box.y() + hh + 2, s.box.width() - L - R, s.box.height() - hh - 6);
            for (int pass = 0; pass < 2; pass++)
                for (int k = 0; k < graph.size(); k++)
                    if (graph.at(k) == s.g && side.at(k) == (pass ? 'B' : 'A'))
                        s.ks << k;
            panes << s;
        }
 
        // R36S: the lines, frames and scales are kept as a picture and only drawn again when
        // something they show changes (log, zoom, scroll, values on the graphs, window size).
        // Moving the dotted line or the list highlight just puts the picture back.
        const qreal dpr = graphs->devicePixelRatioF();
        QString key = QString("%1|%2|%3|%4|%5|%6|%7|%8|%9").arg(int(usingLive)).arg(d.path).arg(rows).arg(a).arg(win)
                          .arg(rAll.width()).arg(rAll.height()).arg(r.height()).arg(dpr);
        key += QString("|%1|%2|%3|%4").arg(graphsGen).arg(d.time.first(), 0, 'f', 3).arg(d.time.last(), 0, 'f', 3).arg(int(graphsFit));
        for (int k = 0; k < graph.size(); k++)
            if (graph.at(k))
                key += QString("|%1:%2%3%4").arg(k).arg(graph.at(k)).arg(QChar(side.value(k))).arg(color.value(k));
        if (key != graphsKey || graphsPic.isNull())
        {
            graphsPic = QPixmap(rAll.size() * dpr);
            graphsPic.setDevicePixelRatio(dpr);
            graphsPic.fill(palette().base().color());
            QPainter q(&graphsPic);
            q.translate(-rAll.topLeft());
            q.setFont(small);
            if (graphsFit)
                paintGraphLines(q, panes, a, rows, L, R);
            graphsKey = key;
        }
        p.drawPixmap(rAll.topLeft(), graphsPic);
 
        if (!tableRect.isNull())
        {
            paintTable(p, tableRect);
            p.setFont(small);
        }
        if (!graphsFit)
            return;
        if (used.isEmpty())
        {
            p.setPen(palette().text().color());
            p.drawText(r, Qt::AlignCenter, "No values on the graphs\nY or A on a value to add one");
            return;
        }
        // header: side, name and the value at the marker, in the line's colour
        for (const R36SCsvSlot &s : panes)
        {
            if (s.ks.isEmpty() || s.plot.width() < 10 || s.plot.height() < 10)
                continue;
            int itemW = (s.head.width() - 8) / s.ks.size();
            for (int i = 0; i < s.ks.size(); i++)
            {
                int k = s.ks.at(i);
                bool isB = side.at(k) == 'B';
                QString pre = QString("%1: ").arg(side.at(k)), val = " " + valueText(k);
                int nameW = itemW - sfm.horizontalAdvance(pre + val) - 8;
                QString txt = pre + sfm.elidedText(d.names.at(k), Qt::ElideRight, qMax(10, nameW)) + val;
                p.setPen(r36sCsvColor(color.value(k)));
                // A values from the left (their scale is on the left), B values from the right
                QRect cell(s.head.x() + 4 + i * itemW, s.head.y(), itemW, s.head.height());
                p.drawText(cell, Qt::AlignVCenter | (isB ? Qt::AlignRight : Qt::AlignLeft), txt);
            }
        }
        // dotted line (saved logs only): the values in the list and the headers are read here.
        // Drawn with the same x formula as the data lines, so it sits on the row at any zoom.
        // Live has no dotted line; the values shown are the newest row, at the right edge.
        if (!liveEdge && plotWidth > 10)
        {
            const double xs = double(plotWidth - 1) / win;
            int mx = int(plotLeft + (pos - a) * xs + 0.5);
            QPen dash(palette().text().color(), 1, Qt::DashLine);
            p.setPen(dash);
            p.drawLine(mx, r.top(), mx, r.bottom());
        }
    }
 
    // R36S: the part of the graphs that doesn't move with the dotted line: frames, scales, lines.
    // Drawn into graphsPic by paintGraphs, only when something it shows has changed.
    void paintGraphLines(QPainter &p, const QVector<R36SCsvSlot> &panes, int a, int rows, int L, int R)
    {
        const R36SCsvData &d = data();
        for (int gi = 0; gi < panes.size(); gi++)
        {
            const R36SCsvSlot &s = panes.at(gi);
            const QRect &box = s.box, &head = s.head, &plot = s.plot;
            if (gi > 0)
            {
                p.setPen(palette().mid().color());
                p.drawLine(box.left(), box.top(), box.right(), box.top());
            }
            if (plot.width() < 10 || plot.height() < 10)
                continue;
            p.setPen(palette().mid().color());
            p.drawRect(plot.adjusted(0, 0, -1, -1));
            p.drawLine(plot.left(), plot.center().y(), plot.right(), plot.center().y());
            const QList<int> &ks = s.ks;
            if (ks.isEmpty())
            {
                p.drawText(head.adjusted(L, 0, 0, 0), Qt::AlignVCenter | Qt::AlignLeft, QString("Graph %1: empty").arg(s.g));
                continue;
            }
            for (char sd : { 'A', 'B' })
            {
                float lo = FLT_MAX, hi = -FLT_MAX;
                int first = -1, decs = 0;
                for (int k : ks)
                    if (side.at(k) == sd)
                    {
                        if (first < 0) first = k;
                        lo = qMin(lo, d.lo.at(k));
                        hi = qMax(hi, d.hi.at(k));
                        decs = qMax(decs, d.dec.at(k));
                    }
                if (first < 0)
                    continue;
                if (lo > hi) { lo = 0; hi = 1; }
                if (hi - lo < 1e-6f) { hi += 1; lo -= 1; }
                float pad = (hi - lo) * 0.05f;
                lo -= pad;
                hi += pad;
                // scale labels: top, middle, bottom
                p.setPen(r36sCsvColor(color.value(first)));
                int ld = qMin(decs, 1);
                QRect lab = sd == 'A' ? QRect(box.x(), plot.y(), L - 4, plot.height())
                                      : QRect(plot.right() + 4, plot.y(), R - 4, plot.height());
                Qt::Alignment h = sd == 'A' ? Qt::AlignRight : Qt::AlignLeft;
                p.drawText(lab, h | Qt::AlignTop, QString::number(hi, 'f', ld));
                p.drawText(lab, h | Qt::AlignVCenter, QString::number((hi + lo) / 2, 'f', ld));
                p.drawText(lab, h | Qt::AlignBottom, QString::number(lo, 'f', ld));
                // lines
                p.setClipRect(plot.adjusted(1, 1, -1, -1));
                const int i0 = qMax(0, a), i1 = qMin(rows - 1, a + win);
                const double xs = double(plot.width() - 1) / win, ys = double(plot.height() - 1) / (hi - lo);
                const bool dense = i1 - i0 > plot.width() * 2;
                for (int k : ks)
                {
                    if (side.at(k) != sd || i1 < i0)
                        continue;
                    const QVector<float> &c = d.cols.at(k);
                    QPolygonF line;
                    if (!dense)
                        for (int i = i0; i <= i1; i++)
                            line << QPointF(plot.x() + (i - a) * xs, plot.bottom() - (c.at(i) - lo) * ys);
                    else   // more rows than pixels: min and max per pixel column
                    {
                        int px = -1;
                        float mn = 0, mx = 0;
                        for (int i = i0; i <= i1 + 1; i++)
                        {
                            int x = i <= i1 ? int(plot.x() + (i - a) * xs) : -2;
                            if (x != px)
                            {
                                if (px >= 0)
                                    line << QPointF(px, plot.bottom() - (mn - lo) * ys)
                                         << QPointF(px, plot.bottom() - (mx - lo) * ys);
                                if (i > i1)
                                    break;
                                px = x;
                                mn = mx = c.at(i);
                            }
                            else
                            {
                                mn = qMin(mn, c.at(i));
                                mx = qMax(mx, c.at(i));
                            }
                        }
                    }
                    // R36S: zoomed out (more rows than pixels) the line is a thin 1-pixel pen: a 1.5 pen
                    // on that up-and-down line took seconds on a big log. Zoomed in: 1.5 as before.
                    QPen pen(r36sCsvColor(color.value(k)), dense ? 1.0 : 1.5);
                    pen.setCosmetic(dense);
                    p.setPen(pen);
                    p.drawPolyline(line);
                }
                p.setClipping(false);
            }
        }
    }

    void drawOption(QPainter &p, const QRect &b, const QString &text, bool on, int id)
    {
        if (on)
        {
            p.fillRect(b, palette().highlight());
            p.setPen(palette().highlightedText().color());
        }
        else
        {
            p.setPen(palette().mid().color());
            p.drawRect(b.adjusted(0, 0, -1, -1));
            p.setPen(palette().text().color());
        }
        p.drawText(b, Qt::AlignCenter, text);
        hits << qMakePair(b, id);
    }

    void paintOverlay(QPainter &p, const QRect &r)
    {
        hits.clear();
        p.fillRect(r, QColor(0, 0, 0, 70));
        QFontMetrics fm(font());
        int lh = fm.height() + 10;
        if (pickMode == 1)
        {
            int w = qMin(r.width() - 20, 440), h = lh * 6 + 12;
            panel = QRect(r.center().x() - w / 2, r.center().y() - h / 2, w, h);
            p.fillRect(panel, palette().window());
            p.setPen(palette().dark().color());
            p.drawRect(panel.adjusted(0, 0, -1, -1));
            QRect line(panel.x() + 10, panel.y() + 6, w - 20, lh);
            p.setPen(palette().text().color());
            p.drawText(line, Qt::AlignVCenter | Qt::AlignLeft, fm.elidedText(data().names.value(sel), Qt::ElideRight, line.width()));
            int bx = line.x() + fm.horizontalAdvance("Colour") + 14;
            // the row with the focus gets a light band and a marker, so up/down is easy to follow
            QColor band = palette().highlight().color();
            band.setAlpha(50);
            auto rowLabel = [&](int row, const QString &text) {
                line.translate(0, lh);
                if (pickRow == row)
                {
                    p.fillRect(QRect(panel.x() + 2, line.y(), panel.width() - 4, lh), band);
                    p.fillRect(QRect(panel.x() + 2, line.y() + 3, 3, lh - 6), palette().highlight());
                }
                p.setPen(palette().text().color());
                p.drawText(line, Qt::AlignVCenter | Qt::AlignLeft, text);
            };
            rowLabel(0, "Graph");
            int bw = (line.right() - bx) / 5;
            for (int g = 0; g <= 4; g++)
                drawOption(p, QRect(bx + g * bw, line.y() + 3, bw - 4, lh - 6), g ? QString::number(g) : "Off", pickGraph == g, g);
            rowLabel(1, "Side");
            bw = (line.right() - bx) / 2;
            drawOption(p, QRect(bx, line.y() + 3, bw - 4, lh - 6), "A  left", pickSide == 'A', 10);
            drawOption(p, QRect(bx + bw, line.y() + 3, bw - 4, lh - 6), "B  right", pickSide == 'B', 11);
            rowLabel(2, "Colour");
            bw = (line.right() - bx) / R36S_CSV_COLORS;
            for (int c = 0; c < R36S_CSV_COLORS; c++)
            {
                QRect sw(bx + c * bw, line.y() + 3, bw - 4, lh - 6);
                p.fillRect(sw, r36sCsvColor(c));
                hits << qMakePair(sw, 30 + c);   // R36S: click a colour to pick it
                if (pickColor == c)   // chosen: thick outline in the text colour
                {
                    p.setPen(QPen(palette().text().color(), 3));
                    p.drawRect(sw.adjusted(1, 1, -2, -2));
                }
            }
            line.translate(0, lh);
            if (pickRow == 3)
                p.fillRect(QRect(panel.x() + 2, line.y(), panel.width() - 4, lh), band);
            int half = (line.width() - 4) / 2;
            drawOption(p, QRect(line.x(), line.y() + 3, half, lh - 6), "Accept", pickRow == 3 && !pickCancel, 20);
            drawOption(p, QRect(line.x() + half + 4, line.y() + 3, half, lh - 6), "Cancel", pickRow == 3 && pickCancel, 21);
            line.translate(0, lh);
            QFont hint = font();
            hint.setPointSizeF(qMax(6.0, hint.pointSizeF() - 2));
            p.setFont(hint);
            p.setPen(palette().dark().color());
            p.drawText(line, Qt::AlignVCenter | Qt::AlignLeft, "Up/down: row   Left/right: choose   A: pick   Y: accept   B: cancel");
            p.setFont(font());
        }
        else if (pickMode == 2)
        {
            panel = r.adjusted(20, 20, -20, -20);
            p.fillRect(panel, palette().window());
            p.setPen(palette().dark().color());
            p.drawRect(panel.adjusted(0, 0, -1, -1));
            QRect line(panel.x() + 10, panel.y() + 4, panel.width() - 20, lh);
            p.setPen(palette().text().color());
            p.drawText(line, Qt::AlignVCenter | Qt::AlignLeft, "Logs, newest first");
            int visible = qMax(1, (panel.height() - 2 * lh - 8) / lh);
            if (logSel < logTop) logTop = logSel;
            if (logSel >= logTop + visible) logTop = logSel - visible + 1;
            for (int i = 0; i < visible && logTop + i < logs.size(); i++)
            {
                int j = logTop + i;
                QRect row(line.x(), line.y() + (i + 1) * lh, line.width(), lh);
                QFileInfo fi(logs.at(j));
                bool live = r36sCsvLiveActive() && fi.fileName() == QFileInfo(r36sCsvLive.path).fileName();
                QString text = fi.fileName() + (live ? "   (recording)" : QString("   %1 KB").arg((fi.size() + 1023) / 1024));
                if (j == logSel)
                {
                    p.fillRect(row, palette().highlight());
                    p.setPen(palette().highlightedText().color());
                }
                else
                    p.setPen(palette().text().color());
                p.drawText(row.adjusted(6, 0, -6, 0), Qt::AlignVCenter | Qt::AlignLeft, text);
                hits << qMakePair(row, 100 + j);
            }
            p.setPen(palette().dark().color());
            p.drawText(QRect(line.x(), panel.bottom() - lh, line.width(), lh), Qt::AlignVCenter | Qt::AlignLeft,
                       "Up/down: choose   Y or A : open   B: close");
        }
    }

    // A / click on the value list: highlight that value and open its graph setup
    void clickList(const QPoint &at)
    {
        if (pickMode)
            return;
        int k = shown.value(listTop + at.y() / qMax(1, rowHeight()), -1);   // a shown value
        if (k < 0 || k >= data().names.size())
            return;
        sel = k;
        openPicker();
    }

    // A / click on the graphs: move the dotted line to that row (saved logs only)
    void clickGraphs(const QPoint &at)
    {
                if (tableRect.contains(at))
            return;                      // R36S: a click on the table view does not move the dotted line
        if (pickMode || usingLive || data().rows() == 0 || plotWidth <= 10)
            return;
        const double xs = double(plotWidth - 1) / win;
        int row = viewStart + int((at.x() - plotLeft) / xs + 0.5);
        pos = qBound(qMax(0, viewStart), row, qMin(data().rows() - 1, viewStart + win));
        updateAll();
    }

    // A / click in graph setup or the log list: pick what is under the pointer.
    // Outside the box: nothing (B closes it).
    void clickOverlay(const QPoint &at)
    {
        int id = -1;
        for (const QPair<QRect, int> &h : hits)
            if (h.first.contains(at))
                id = h.second;
        if (id < 0)
            return;
        if (pickMode == 1)
        {
            if (id >= 0 && id <= 4)        { pickGraph = id; pickRow = 0; }
            else if (id == 10 || id == 11) { pickSide = id == 10 ? 'A' : 'B'; pickRow = 1; }
            else if (id >= 30 && id < 30 + R36S_CSV_COLORS) { pickColor = id - 30; pickRow = 2; }
            else if (id == 20)             applyPicker();
            else if (id == 21)             pickMode = 0;
        }
        else if (pickMode == 2 && id >= 100)
        {
            logSel = id - 100;
            openFromList(logSel);
        }
        updateAll();
    }

    // Y (Enter): accept the picker, or Cancel if it is highlighted;
    // in the log list, open the highlighted log
    void activateOverlay()
    {
        if (pickMode == 1)
        {
            if (pickRow == 3 && pickCancel)
                pickMode = 0;
            else
                applyPicker();
        }
        else if (pickMode == 2)
            openFromList(logSel);
        updateAll();
    }
};

static QPointer<R36SCsvViewer> r36sCsvViewer;
// R36S: Logger Setup > Save setup / Open setup (declared near the top of the file)
static void r36sCsvViewSaveNow()
{
    if (r36sCsvViewer)
        r36sCsvViewer->saveView();
}
static void r36sCsvViewsReloaded()
{
    if (r36sCsvViewer)
        r36sCsvViewer->viewsReloaded();
}

static QWidget *r36sCsvViewerCreate(QWidget *parent)
{
    r36sCsvViewer = new R36SCsvViewer(parent);
    return r36sCsvViewer;
}

// Called from log_to_file when a new CSV is opened (header starts with Time)
void r36sCsvLiveStart(const QString &path, const QStringList &header)
{
    r36sCsvLive.clear();
    r36sCsvLive.path = path;
    r36sCsvLive.setNames(header);
    r36sCsvLiveKeep = 600;
    r36sCsvLiveClock.start();
    if (r36sCsvViewer)
        r36sCsvViewer->liveStarted();
}

// Called from log_to_file for every row written to the CSV
void r36sCsvLiveRow(const QStringList &row)
{
    if (r36sCsvLive.names.isEmpty())
        return;
    r36sCsvLive.addRow(row);
    int dropped = r36sCsvLive.rows() > r36sCsvLiveKeep + 200 ? r36sCsvLive.trimTo(r36sCsvLiveKeep) : 0;
    r36sCsvLiveClock.restart();
    if (r36sCsvViewer)
        r36sCsvViewer->liveRowAdded(dropped);
}
// ===== end R36S CSV viewer =====


// ===== R36S pointer: hides when not in use =====
// The stick cursor hides as soon as the D-pad (or Y) is used, or after 3 s without stick
// movement. While it is hidden, A, X and L3 clicks are ignored, so a click can never land
// on whatever the hidden pointer is resting on. Moving the stick brings it back where it was.
// The right stick (scroll wheel) works either way. Y always acts on the selection.
static const int R36S_POINTER_IDLE_MS = 3000;

class R36SPointerHider : public QObject
{
public:
    explicit R36SPointerHider(QObject *parent) : QObject(parent)
    {
        idle = new QTimer(this);
        idle->setSingleShot(true);
        idle->setInterval(R36S_POINTER_IDLE_MS);
        connect(idle, &QTimer::timeout, this, [this]() { hide(); });
        last = QCursor::pos();
        idle->start();
    }
protected:
    bool eventFilter(QObject *obj, QEvent *event) override
    {
        Q_UNUSED(obj)
        switch (event->type())
        {
        case QEvent::MouseMove:
        {
            QPoint now = QCursor::pos();
            if (now != last)             // real stick movement, not a synthetic move
            {
                last = now;
                show();
                idle->start();
            }
            break;
        }
        case QEvent::MouseButtonPress:
        case QEvent::MouseButtonDblClick:
            if (hidden)
            {
                swallowed = true;
                {
                    // R36S: A while the calibration list has the D-pad acts on the highlighted map
                    QWidget *fw = QApplication::focusWidget();
                    if (event->type() == QEvent::MouseButtonPress && fw &&
                        fw->objectName() == "calibrationDataTreeWidget" &&
                        static_cast<QMouseEvent*>(event)->button() == Qt::LeftButton)
                        QCoreApplication::postEvent(fw, new QKeyEvent(QEvent::KeyPress, Qt::Key_Select, Qt::NoModifier));
                }
                return true;             // pointer hidden: the click is ignored
            }
            idle->start();
            break;
        case QEvent::MouseButtonRelease:
            if (swallowed)
            {
                if (QGuiApplication::mouseButtons() == Qt::NoButton)
                    swallowed = false;
                return true;             // the matching release of an ignored click
            }
            idle->start();
            break;
        case QEvent::KeyPress:
        {
            int key = static_cast<QKeyEvent*>(event)->key();
            if (key == Qt::Key_Up || key == Qt::Key_Down || key == Qt::Key_Left || key == Qt::Key_Right ||
                key == Qt::Key_Return || key == Qt::Key_Enter)
                hide();                  // D-pad or Y: keys are in charge now
            break;
        }
        default:
            break;
        }
        return false;
    }
private:
    QTimer *idle;
    QPoint last;
    bool hidden = false, swallowed = false;

    void hide()
    {
        if (hidden || QGuiApplication::mouseButtons() != Qt::NoButton)   // never in the middle of a drag
            return;
        hidden = true;
        QGuiApplication::setOverrideCursor(Qt::BlankCursor);
    }
    void show()
    {
        if (!hidden)
            return;
        hidden = false;
        QGuiApplication::restoreOverrideCursor();
    }
};
// ===== end R36S pointer =====

// ===== R36S 2D / 3D graph (desktop 3) =====
// A map window's title-bar menu (click the icon at its top-left) has "Send To 2D/3D Graph",
// "Send X axis To 2D Graph" and "Send Y axis To 2D Graph". The graph is a copy of the map taken when
// it is sent. Only one graph is shown; sending another replaces it.
// R36S: a map sent with Send To 2D/3D Graph can be changed here, one cell at a time: the step keys
// change only the crosshair cell of the copy (same steps as the table), changed cells get a white
// square, and S (FN+A) sends them back into the map they came from (one Ctrl+Z there undoes it).
// Bigger changes (add / multiply / interpolate over many cells) stay in the table.
//   2D/3D:  a 3D map is drawn as a coloured surface; a map with one axis as a line.
//   X axis: the map values against the X axis, one line for each Y row.
//   Y axis: the map values against the Y axis, one line for each X column.
// Crosshair: one table cell is marked, and its axis values and value are shown along the bottom.
//   D-pad = move the crosshair one cell (in the direction it looks on screen)
//   B (Esc) = put the crosshair on the point under the stick pointer (only while the pointer shows)
//   A + stick (drag) = turn the 3D view       right stick / wheel (Page Up / Down) = zoom in / out
//   R2 / L2 (Ctrl++ / Ctrl+-) = fine step, FN+R2 / FN+L2 (+ / -) = coarse step of the crosshair cell
//   FN+A (S) = send back to the table    FN+Select (Ctrl+Z) = put the crosshair cell back
//   X (right-click) = menu    Y (Enter) = starting view and no zoom; the crosshair stays where it is
#include <algorithm>
#include <QKeyEvent>
#include <QCursor>
#include <QGuiApplication>

struct R36SGraph
{
    int mode = -1;                  // -1 = nothing sent yet, 0 = surface, 1 = lines vs X, 2 = lines vs Y
    QString title, file;
    QString xName, yName, zName;    // axis names with units
    QVector<double> x, y;           // axis positions (true values, or 0..n-1 for label axes)
    QStringList xText, yText;       // axis labels as shown in the table
    QVector<QVector<double> > z;    // z[row][col]: row = Y index, col = X index
// R36S: where the copy came from (Send To 2D/3D Graph only); src = nullptr: it can't be changed
    const void *src = nullptr;      // the calibration (checked again before every step and send)
    QString romId;
    int map = -1;                   // map number in that calibration
    int dec = -1;                   // decimals the map shows (-1 = by the value range)
    QVector<QVector<double> > z0;   // the values when sent: a cell is changed when z differs
};
static R36SGraph r36sGraph;
static R36SGraph r36sGraphPending;  // R36S: r36sGraphSource -> the next r36sGraphShow
 
// R36S: in menu_actions.cpp (they check the ROM is still open, then step / write like the table)
double r36sGraphStepValue(const void *def, const QString &romId, int map, double value, const QString &action, QString *why);
QVector<double> r36sGraphSendBack(QWidget *parent, bool ask, const void *def, const QString &romId, int map,
                                  const QVector<int> &index, const QVector<double> &value, const QVector<double> &sent, QString *msg);
 
static bool r36sGraphChanged(const R36SGraph &g, int row, int col)
{
    if (!g.src || row < 0 || row >= g.z.size() || row >= g.z0.size() || col < 0 ||
        col >= g.z.at(row).size() || col >= g.z0.at(row).size())
        return false;
    return qAbs(g.z.at(row).at(col) - g.z0.at(row).at(col)) > 1e-9;
}
 
static int r36sGraphChangedCount(const R36SGraph &g)
{
    int n = 0;
    for (int r = 0; r < g.z.size(); r++)
        for (int c = 0; c < g.z.at(r).size(); c++)
            if (r36sGraphChanged(g, r, c))
                n++;
    return n;
}
 
// A short message in the top line for a few seconds (sent, at the limit, ROM closed ...)
static QString r36sGraphNote;
static QElapsedTimer r36sGraphNoteAge;
 
// A changed cell: a small white square with a black edge
static void r36sGraphChangedMark(QPainter &p, const QPointF &pt)
{
    p.setPen(QPen(Qt::black, 1));
    p.setBrush(Qt::white);
    p.drawRect(QRectF(pt.x() - 4.5, pt.y() - 4.5, 9, 9));
    p.setBrush(Qt::NoBrush);
}

static const double R36S_GRAPH_AZ0 = -32.0, R36S_GRAPH_EL0 = 30.0;   // starting 3D view (degrees)
static double r36sGraphAz = R36S_GRAPH_AZ0, r36sGraphEl = R36S_GRAPH_EL0;   // current 3D view

// Crosshair and zoom
static const double R36S_GRAPH_ZOOM_MAX = 8.0, R36S_GRAPH_ZOOM_STEP = 1.25;
static double r36sGraphZoom = 1.0;
static int r36sGraphCol = 0, r36sGraphRow = 0;   // crosshair cell: col = X index, row = Y index
static QString r36sGraphKey;                     // which table the crosshair belongs to
static int r36sGraphLastMode = -1;
static QVector<QPointF> r36sGraphPts;            // screen point of every cell from the last paint (row * cols + col)
static QRectF r36sGraphPickArea;                 // where B can pick a point
static QPointF r36sGraphVecCol, r36sGraphVecRow; // on screen: the whole X axis and the whole Y axis (for the D-pad)

static void r36sGraphDims(const R36SGraph &g, int &cols, int &rows)
{
    rows = g.z.size();
    cols = rows ? g.z.first().size() : 0;
}

// New table: crosshair to the middle and no zoom. Same table again (or live update): keep it.
static void r36sGraphCheckCross(const R36SGraph &g)
{
    int cols, rows;
    r36sGraphDims(g, cols, rows);
    QString key = g.file + "|" + g.title + "|" + QString::number(cols) + "x" + QString::number(rows);
    if (key != r36sGraphKey)
    {
        r36sGraphKey = key;
        r36sGraphCol = cols / 2;
        r36sGraphRow = rows / 2;
        r36sGraphZoom = 1.0;
    }
    if (g.mode != r36sGraphLastMode)
    {
        r36sGraphLastMode = g.mode;
        r36sGraphZoom = 1.0;
    }
    r36sGraphCol = qBound(0, r36sGraphCol, qMax(0, cols - 1));
    r36sGraphRow = qBound(0, r36sGraphRow, qMax(0, rows - 1));
}

static void r36sGraphSetPt(int cols, int col, int row, const QPointF &pt)
{
    int k = row * cols + col;
    if (col >= 0 && col < cols && k >= 0 && k < r36sGraphPts.size())
        r36sGraphPts[k] = pt;
}

// Same colours as the map table: low = red, high = blue
static QColor r36sGraphColor(double t)
{
    t = qBound(0.0, t, 1.0);
    QColor c;
    c.setHsvF(t * (210.0 / 360.0), 0.85, 0.85);
    return c;
}

static void r36sGraphRange(const R36SGraph &g, double &lo, double &hi)
{
    lo = DBL_MAX;
    hi = -DBL_MAX;
    for (const QVector<double> &row : g.z)
        for (double v : row)
        {
            lo = qMin(lo, v);
            hi = qMax(hi, v);
        }
    if (lo > hi) { lo = 0; hi = 1; }
    if (hi - lo < 1e-9) { lo -= 1; hi += 1; }
}

static QString r36sGraphNum(double v, double span)
{
    int dec = span >= 100 ? 0 : span >= 10 ? 1 : span >= 1 ? 2 : 3;
    return QString::number(v, 'f', dec);
    }
 
// R36S: a map value as the table shows it (its decimals), else by the range like the scale
static QString r36sGraphVal(const R36SGraph &g, double v, double span)
{
    return g.dec >= 0 ? QString::number(v, 'f', qMin(g.dec, 6)) : r36sGraphNum(v, span);
}

// Draw labels along a line of points, skipping any that would overlap the last one drawn
static void r36sGraphLabels(QPainter &p, const QVector<QPointF> &at, const QStringList &text, int align)
{
    QFontMetrics fm(p.font());
    QRectF last;
    for (int i = 0; i < at.size() && i < text.size(); i++)
    {
        QSizeF s(fm.horizontalAdvance(text.at(i)) + 4, fm.height());
        QRectF r(at.at(i), s);
        if (align & Qt::AlignHCenter) r.moveLeft(at.at(i).x() - s.width() / 2);
        if (align & Qt::AlignRight)   r.moveRight(at.at(i).x());
        if (align & Qt::AlignVCenter) r.moveTop(at.at(i).y() - s.height() / 2);
        if (align & Qt::AlignBottom)  r.moveBottom(at.at(i).y());
        if (i > 0 && i < at.size() - 1 && !last.isNull() && r.intersects(last))
            continue;   // first and last labels are always drawn
        if (i == at.size() - 1 && !last.isNull() && r.intersects(last))
            continue;
        p.drawText(r, Qt::AlignCenter, text.at(i));
        last = r;
    }
}

// The crosshair dot: yellow with a black ring
static void r36sGraphDot(QPainter &p, const QPointF &pt)
{
    p.setPen(QPen(Qt::black, 2));
    p.setBrush(QColor(255, 230, 0));
    p.drawEllipse(pt, 5.5, 5.5);
    p.setBrush(Qt::NoBrush);
}

// Lines: values against one axis, one line for each step of the other axis
static void r36sGraphPaintLines(QPainter &p, const QRect &area, const R36SGraph &g, const QPalette &pal)
{
    const bool vsX = g.mode == 1;
    const QVector<double> &ax = vsX ? g.x : g.y;           // horizontal axis
    const QStringList &axText = vsX ? g.xText : g.yText;
    const QStringList &serText = vsX ? g.yText : g.xText;  // one line per step of this axis
    const QString axName = vsX ? g.xName : g.yName;
    const QString serName = vsX ? g.yName : g.xName;
    const int nAx = ax.size();
    const int nSer = vsX ? g.z.size() : (g.z.isEmpty() ? 0 : g.z.first().size());
    if (nAx < 1 || nSer < 1)
        return;
    int cols, rows;
    r36sGraphDims(g, cols, rows);
    const int crossAx = vsX ? r36sGraphCol : r36sGraphRow;    // crosshair: step on the axis
    const int crossSer = vsX ? r36sGraphRow : r36sGraphCol;   // crosshair: which line

    QFontMetrics fm(p.font());
    double lo, hi;
    r36sGraphRange(g, lo, hi);
    double pad = (hi - lo) * 0.05;
    lo -= pad;
    hi += pad;
    double axLo = ax.first(), axHi = ax.first();
    for (double v : ax) { axLo = qMin(axLo, v); axHi = qMax(axHi, v); }
    if (axHi - axLo < 1e-9) { axLo -= 1; axHi += 1; }
    if (r36sGraphZoom > 1.0 && crossAx < nAx)
    {
        // zoom: a narrower piece of the axis around the crosshair; the value scale stays the same
        double span = (axHi - axLo) / r36sGraphZoom;
        double from = qBound(axLo, ax.at(crossAx) - span / 2, axHi - span);
        axLo = from;
        axHi = from + span;
    }

    const int L = fm.horizontalAdvance("-00000.0") + 8;
    const bool legend = nSer > 1;
    const int R = legend ? fm.horizontalAdvance("00000.00") + 22 : 10;
    const int B = fm.height() * 2 + 8;
    QRect plot(area.x() + L, area.y() + fm.height() + 6, area.width() - L - R, area.height() - B - fm.height() - 6);
    if (plot.width() < 20 || plot.height() < 20)
        return;
    r36sGraphPickArea = QRectF(plot);

    auto px = [&](double v) { return plot.left() + (v - axLo) / (axHi - axLo) * plot.width(); };
    auto py = [&](double v) { return plot.bottom() - (v - lo) / (hi - lo) * plot.height(); };
    auto inView = [&](double x) { return x >= plot.left() - 0.5 && x <= plot.right() + 0.5; };

    // grid: a line at each axis step, five value lines
    p.setPen(QPen(pal.mid().color(), 1, Qt::DotLine));
    QVector<QPointF> xt;
    QStringList xtText;
    for (int i = 0; i < nAx; i++)
    {
        double x = px(ax.at(i));
        if (!inView(x))
            continue;
        p.drawLine(QPointF(x, plot.top()), QPointF(x, plot.bottom()));
        xt << QPointF(x, plot.bottom() + 3);
        xtText << axText.value(i);
    }
    QVector<QPointF> yt;
    QStringList ytText;
    for (int i = 0; i <= 4; i++)
    {
        double v = lo + (hi - lo) * i / 4.0;
        p.drawLine(QPointF(plot.left(), py(v)), QPointF(plot.right(), py(v)));
        yt << QPointF(plot.left() - 4, py(v));
        ytText << r36sGraphNum(v, hi - lo);
    }
    p.setPen(pal.text().color());
    p.drawRect(plot.adjusted(0, 0, -1, -1));
    r36sGraphLabels(p, xt, xtText, Qt::AlignHCenter);
    r36sGraphLabels(p, yt, ytText, Qt::AlignRight | Qt::AlignVCenter);
    p.drawText(QRect(plot.left(), plot.bottom() + fm.height() + 4, plot.width(), fm.height() + 2), Qt::AlignCenter, axName);
    p.drawText(QRect(area.x(), area.y(), area.width(), fm.height() + 2), Qt::AlignLeft | Qt::AlignVCenter, g.zName);
    if (legend)
        p.drawText(QRect(plot.right() + 6, area.y(), R - 6, fm.height() + 2), Qt::AlignLeft | Qt::AlignVCenter,
                   fm.elidedText(serName, Qt::ElideRight, R - 6));

    // one line per series, coloured low step = red .. high step = blue
    QVector<QPointF> ends;
    QStringList endText;
    QVector<QPolygonF> lines;
    p.save();
    p.setClipRect(plot.adjusted(-4, -4, 4, 4));   // zoomed: lines stop at the plot edges
    for (int s = 0; s < nSer; s++)
    {
        QColor c = nSer > 1 ? r36sGraphColor(double(s) / (nSer - 1)) : pal.highlight().color();
        QPolygonF line;
        for (int i = 0; i < nAx; i++)
        {
            double v = vsX ? g.z.at(s).value(i) : g.z.value(i).value(s);
            QPointF pt(px(ax.at(i)), py(v));
            line << pt;
            if (vsX) r36sGraphSetPt(cols, i, s, pt);
            else     r36sGraphSetPt(cols, s, i, pt);
        }
        lines << line;
        p.setPen(QPen(c, 2));
        p.drawPolyline(line);
        p.setBrush(c);
        if (nAx <= 32)
            for (const QPointF &pt : line)
                p.drawEllipse(pt, 2.0, 2.0);
        p.setBrush(Qt::NoBrush);
            for (int i = 0; i < nAx; i++)                // R36S: changed cells (not sent back yet)
            if (vsX ? r36sGraphChanged(g, s, i) : r36sGraphChanged(g, i, s))
                r36sGraphChangedMark(p, line.at(i));
        if (legend)
        {
            // label at the right-most point in view
            QPointF end = line.first();
            bool found = false;
            for (const QPointF &pt : line)
                if (inView(pt.x()) && (!found || pt.x() > end.x())) { end = pt; found = true; }
            ends << QPointF(plot.right() + 6, end.y());
            endText << serText.value(s);
        }
    }

    // crosshair: dashed line at the axis step, a ring on every line there, the picked line thicker
    if (crossAx < nAx && crossSer < nSer)
    {
        double x = px(ax.at(crossAx));
        QColor c = nSer > 1 ? r36sGraphColor(double(crossSer) / (nSer - 1)) : pal.highlight().color();
        p.setPen(QPen(c, 4));
        p.drawPolyline(lines.at(crossSer));
        p.setPen(QPen(pal.text().color(), 1, Qt::DashLine));
        p.drawLine(QPointF(x, plot.top()), QPointF(x, plot.bottom()));
        for (int s = 0; s < nSer; s++)
        {
            QColor cs = nSer > 1 ? r36sGraphColor(double(s) / (nSer - 1)) : pal.highlight().color();
            p.setPen(QPen(Qt::black, 1));
            p.setBrush(cs);
            p.drawEllipse(lines.at(s).at(crossAx), 3.5, 3.5);
        }
        p.setBrush(Qt::NoBrush);
        r36sGraphDot(p, lines.at(crossSer).at(crossAx));
        QPointF along(px(ax.last()) - px(ax.first()), 0);                         // the axis: sideways
        QPointF across = lines.last().at(crossAx) - lines.first().at(crossAx);    // first line to last line
        r36sGraphVecCol = vsX ? along : across;
        r36sGraphVecRow = vsX ? across : along;
    }
    p.restore();

    if (legend)
    {
        // series labels at the right end of each line, in the line's colour, no overlaps
        QVector<int> order(ends.size());
        for (int i = 0; i < order.size(); i++) order[i] = i;
        std::sort(order.begin(), order.end(), [&](int a, int b) { return ends.at(a).y() < ends.at(b).y(); });
        double lastBottom = -1e9;
        for (int k : order)
        {
            QRectF r(ends.at(k).x(), ends.at(k).y() - fm.height() / 2.0, R - 6, fm.height());
            if (r.top() < lastBottom)
                continue;
            p.setPen(nSer > 1 ? r36sGraphColor(double(k) / (nSer - 1)) : pal.text().color());
            p.drawText(r, Qt::AlignLeft | Qt::AlignVCenter, endText.at(k));
            lastBottom = r.bottom();
        }
    }
}

// Surface: cells filled with the table colours. The view turns with a drag (A + stick).
static void r36sGraphPaintSurface(QPainter &p, const QRect &area, const R36SGraph &g, const QPalette &pal)
{
    const int ny = g.z.size();
    const int nx = ny ? g.z.first().size() : 0;
    if (nx < 2 || ny < 2)
        return;
    QFontMetrics fm(p.font());
    double lo, hi;
    r36sGraphRange(g, lo, hi);
    double xLo = g.x.first(), xHi = g.x.first(), yLo = g.y.first(), yHi = g.y.first();
    for (double v : g.x) { xLo = qMin(xLo, v); xHi = qMax(xHi, v); }
    for (double v : g.y) { yLo = qMin(yLo, v); yHi = qMax(yHi, v); }
    if (xHi - xLo < 1e-9) { xLo -= 1; xHi += 1; }
    if (yHi - yLo < 1e-9) { yLo -= 1; yHi += 1; }

    // world: u = X (0..1), v = Y (0..1, row 0 at the front), w = value (0..1)
    const double az = r36sGraphAz * M_PI / 180.0, el = r36sGraphEl * M_PI / 180.0, zs = 0.75;
    const double ca = cos(az), sa = sin(az), ce = cos(el), se = sin(el);
    auto proj = [&](double u, double v, double w, double *depth) {
        double x = u - 0.5, y = 0.5 - v, z = (w - 0.5) * zs;
        double rx = x * ca - y * sa;
        double ry = x * sa + y * ca;   // larger = nearer the viewer
        if (depth) *depth = ry;
        return QPointF(rx, ry * se - z * ce);
    };
    auto depthAt = [&](double u, double v) { double d; proj(u, v, 0, &d); return d; };
    auto U = [&](int i) { return (g.x.value(i) - xLo) / (xHi - xLo); };
    auto V = [&](int j) { return (g.y.value(j) - yLo) / (yHi - yLo); };
    auto W = [&](double val) { return (val - lo) / (hi - lo); };

    // fixed size for every angle, so the graph does not grow or shrink while it turns
    const int legendW = fm.horizontalAdvance("-00000.0") + 26;
    QRectF room(area.x() + fm.horizontalAdvance("00000") + 8, area.y() + fm.height() * 2 + 6,
                area.width() - legendW - fm.horizontalAdvance("00000") * 2 - 16, area.height() - fm.height() * 5 - 14);
    if (room.width() < 40 || room.height() < 40)
        return;
    const double halfW = sqrt(0.5), halfH = sqrt(0.5 + zs * zs / 4);
    const double sc0 = qMin(room.width() / (2 * halfW), room.height() / (2 * halfH));
    // zoom: bigger, and the crosshair slides toward the middle (at 1x nothing moves)
    const double zm = r36sGraphZoom;
    const double sc = sc0 * zm;
    const int cc = qBound(0, r36sGraphCol, nx - 1), cr = qBound(0, r36sGraphRow, ny - 1);
    QPointF cp = proj(U(cc), V(cr), W(g.z[cr][cc]), nullptr);
    QPointF off = room.center() - cp * (sc0 * (zm - 1.0 / zm));
    auto S = [&](double u, double v, double w) { return proj(u, v, w, nullptr) * sc + off; };

    // the graph part of the page; when zoomed, nothing is drawn outside it
    QRectF view(area.x(), area.y() + fm.height() + 4, area.width() - legendW, area.height() - fm.height() * 2 - 8);
    r36sGraphPickArea = view;
    p.save();
    if (zm > 1.001)
        p.setClipRect(view);

    // which sides are at the back (walls) and at the front (labels) from this angle
    const int farV = depthAt(0.5, 0) < depthAt(0.5, 1) ? 0 : 1, nearV = 1 - farV;
    const int farU = depthAt(0, 0.5) < depthAt(1, 0.5) ? 0 : 1, nearU = 1 - farU;

    // floor and back walls
    p.setPen(QPen(pal.mid().color(), 1));
    p.setBrush(Qt::NoBrush);
    QPolygonF floor;
    floor << S(0, 0, 0) << S(1, 0, 0) << S(1, 1, 0) << S(0, 1, 0);
    p.drawPolygon(floor);
    p.setPen(QPen(pal.mid().color(), 1, Qt::DotLine));
    for (int i = 0; i < nx; i++) p.drawLine(S(U(i), 0, 0), S(U(i), 1, 0));
    for (int j = 0; j < ny; j++) p.drawLine(S(0, V(j), 0), S(1, V(j), 0));
    p.drawLine(S(0, farV, 0), S(0, farV, 1));
    p.drawLine(S(1, farV, 0), S(1, farV, 1));
    p.drawLine(S(farU, nearV, 0), S(farU, nearV, 1));
    for (int k = 1; k <= 4; k++)
    {
        p.drawLine(S(0, farV, k / 4.0), S(1, farV, k / 4.0));
        p.drawLine(S(farU, 0, k / 4.0), S(farU, 1, k / 4.0));
    }

    // cells, far ones first
    struct Cell { double depth; int i, j; };
    QVector<Cell> cells;
    for (int j = 0; j + 1 < ny; j++)
        for (int i = 0; i + 1 < nx; i++)
            cells.append(Cell{ depthAt((U(i) + U(i + 1)) / 2, (V(j) + V(j + 1)) / 2), i, j });
    std::sort(cells.begin(), cells.end(), [](const Cell &a, const Cell &b) { return a.depth < b.depth; });
    for (const Cell &c : cells)
    {
        double a = g.z[c.j][c.i], b = g.z[c.j][c.i + 1], d = g.z[c.j + 1][c.i + 1], e = g.z[c.j + 1][c.i];
        QPolygonF q;
        q << S(U(c.i), V(c.j), W(a)) << S(U(c.i + 1), V(c.j), W(b))
          << S(U(c.i + 1), V(c.j + 1), W(d)) << S(U(c.i), V(c.j + 1), W(e));
        QColor fill = r36sGraphColor(W((a + b + d + e) / 4));
        p.setBrush(fill);
        p.setPen(QPen(fill.darker(150), 1));
        p.drawPolygon(q);
    }
    p.setBrush(Qt::NoBrush);

    // every table point on screen (for B), and the axes along the floor (for the D-pad)
    r36sGraphVecCol = S(U(nx - 1), 0, 0) - S(U(0), 0, 0);
        r36sGraphVecRow = S(0, V(ny - 1), 0) - S(0, V(0), 0);
    for (int j = 0; j < ny; j++)
        for (int i = 0; i < nx; i++)
            r36sGraphSetPt(nx, i, j, S(U(i), V(j), W(g.z[j][i])));
    for (int j = 0; j < ny; j++)                     // R36S: changed cells (not sent back yet)
        for (int i = 0; i < nx; i++)
            if (r36sGraphChanged(g, j, i))
                r36sGraphChangedMark(p, S(U(i), V(j), W(g.z[j][i])));

    // crosshair: its row and column traced over the surface, a dashed line down to the floor
    QPolygonF rowLine, colLine;
    for (int i = 0; i < nx; i++) rowLine << S(U(i), V(cr), W(g.z[cr][i]));
    for (int j = 0; j < ny; j++) colLine << S(U(cc), V(j), W(g.z[j][cc]));
    p.setPen(QPen(Qt::white, 4));
    p.drawPolyline(rowLine);
    p.drawPolyline(colLine);
    p.setPen(QPen(Qt::black, 2));
    p.drawPolyline(rowLine);
    p.drawPolyline(colLine);
    QPointF dot = S(U(cc), V(cr), W(g.z[cr][cc]));
    p.setPen(QPen(Qt::black, 1, Qt::DashLine));
    p.drawLine(dot, S(U(cc), V(cr), 0));
    r36sGraphDot(p, dot);
    QString tag = r36sGraphVal(g, g.z[cr][cc], hi - lo);
    QRectF tagBox(dot + QPointF(9, -fm.height() - 6), QSizeF(fm.horizontalAdvance(tag) + 8, fm.height() + 2));
    p.setPen(Qt::black);
    p.setBrush(QColor(255, 255, 220));
    p.drawRect(tagBox);
    p.setBrush(Qt::NoBrush);
    p.drawText(tagBox, Qt::AlignCenter, tag);

    // axis labels on the two front edges of the floor
    p.setPen(pal.text().color());
    QVector<QPointF> xa, ya;
    for (int i = 0; i < nx; i++) xa << S(U(i), nearV, 0) + QPointF(0, 3);
    for (int j = 0; j < ny; j++) ya << S(nearU, V(j), 0);
    bool yRight = S(nearU, 0.5, 0).x() >= room.center().x();
    for (QPointF &q : ya) q += QPointF(yRight ? 4 : -4, 0);
    r36sGraphLabels(p, xa, g.xText, Qt::AlignHCenter);
    r36sGraphLabels(p, ya, g.yText, (yRight ? Qt::AlignLeft : Qt::AlignRight) | Qt::AlignVCenter);
    p.restore();

    QString names = "X: " + (g.xName.isEmpty() ? QString("steps") : g.xName) + "     Y: " + (g.yName.isEmpty() ? QString("steps") : g.yName);
    QRect caption(area.x(), area.bottom() - fm.height(), area.width() - legendW, fm.height() + 1);
    p.setPen(pal.text().color());
    p.drawText(caption, Qt::AlignHCenter | Qt::AlignVCenter, fm.elidedText(names, Qt::ElideRight, caption.width()));
    p.setPen(pal.mid().color());
    QRect hint(area.x(), area.y(), area.width() - legendW - fm.horizontalAdvance(g.zName) - 8, fm.height() + 2);
    p.drawText(hint, Qt::AlignLeft | Qt::AlignVCenter,
               fm.elidedText(g.src ? "R2/L2: +/-   FN+A: send back   X: menu   A+stick: turn   R-stick: zoom"
                                   : "A+stick: turn   D-pad: move   B: pick   R-stick: zoom   Y: reset", Qt::ElideRight, hint.width()));

    // colour legend on the right
    QRect bar(area.right() - legendW + 6, area.y() + fm.height() + 10, 12, area.height() - fm.height() * 2 - 24);
    for (int yy = 0; yy < bar.height(); yy++)
    {
        p.setPen(r36sGraphColor(1.0 - double(yy) / qMax(1, bar.height() - 1)));
        p.drawLine(bar.left(), bar.top() + yy, bar.right(), bar.top() + yy);
    }
    p.setPen(pal.text().color());
    p.drawRect(bar.adjusted(0, 0, -1, -1));
    for (int k = 0; k <= 4; k++)
    {
        double v = lo + (hi - lo) * k / 4.0;
        int yy = bar.bottom() - qRound(double(bar.height() - 1) * k / 4.0);
        p.drawText(QRect(bar.right() + 3, yy - fm.height() / 2, legendW - 20, fm.height()), Qt::AlignLeft | Qt::AlignVCenter, r36sGraphNum(v, hi - lo));
    }
    p.drawText(QRect(area.x(), area.y(), area.width(), fm.height() + 2), Qt::AlignRight | Qt::AlignVCenter, g.zName);
}

// Bottom line: the crosshair cell's axis values and its value
static void r36sGraphReadout(QPainter &p, const QRect &r, const R36SGraph &g, const QPalette &pal)
{
    int cols, rows;
    r36sGraphDims(g, cols, rows);
    if (cols < 1 || rows < 1)
        return;
    double lo, hi;
    r36sGraphRange(g, lo, hi);
    double v = g.z.value(r36sGraphRow).value(r36sGraphCol);
    QStringList parts;
    if (cols > 1 || !g.xText.isEmpty())
        parts << (g.xName.isEmpty() ? QString("X") : g.xName) + ": " + g.xText.value(r36sGraphCol, QString::number(r36sGraphCol + 1));
    if (rows > 1 || !g.yText.isEmpty())
        parts << (g.yName.isEmpty() ? QString("Y") : g.yName) + ": " + g.yText.value(r36sGraphRow, QString::number(r36sGraphRow + 1));
    parts << (g.zName.isEmpty() ? QString("Value") : g.zName) + ": " + r36sGraphVal(g, v, hi - lo);
    if (r36sGraphChanged(g, r36sGraphRow, r36sGraphCol))   // R36S: changed here, not sent back yet: value first
        parts.prepend(parts.takeLast() + "  (was " + r36sGraphVal(g, g.z0.at(r36sGraphRow).at(r36sGraphCol), hi - lo) + ")");
    p.fillRect(r, pal.alternateBase());
    p.setPen(pal.mid().color());
    p.drawRect(r.adjusted(0, 0, -1, -1));
    QFont bold = p.font();
    bold.setBold(true);
    p.save();
    p.setFont(bold);
    p.setPen(pal.text().color());
    QRect t = r.adjusted(6, 0, -6, 0);
    p.drawText(t, Qt::AlignLeft | Qt::AlignVCenter, QFontMetrics(bold).elidedText(parts.join("   "), Qt::ElideRight, t.width()));   // R36S: 3 spaces: room for "(was ...)"
    p.restore();
}

static void r36sGraphPaint(QPainter &p, const QRect &r, const R36SGraph &g, const QPalette &pal)
{
    p.fillRect(r, pal.base());
    p.setRenderHint(QPainter::Antialiasing, true);
    QFont f = p.font();
    QFontMetrics fm(f);
    if (g.mode < 0)
    {
        p.setPen(pal.text().color());
        p.drawText(r, Qt::AlignCenter,
                   "2D / 3D\n\nNo graph yet\n\n"
                   "On a map window click the icon at its top left\n"
                   "and pick Send To 2D/3D Graph\n\nL1 / R1: switch desktops");
        return;
    }
    r36sGraphCheckCross(g);
    int cols, rows;
    r36sGraphDims(g, cols, rows);
    r36sGraphPts = QVector<QPointF>(cols * rows, QPointF(-1e9, -1e9));

    QFont bold = f;
    bold.setBold(true);
    p.setFont(bold);
    p.setPen(pal.text().color());
    static const char *what[] = { "", "  -  X axis", "  -  Y axis" };
    QRect head(r.x() + 6, r.y() + 2, r.width() - 12, fm.height() + 4);
    QString zoomText = r36sGraphZoom > 1.001 ? QString("Zoom %1x").arg(r36sGraphZoom, 0, 'f', 1) : QString();
    // R36S: a message for 4 s, otherwise how many cells are changed and not sent back yet
    QString editText;
    if (!r36sGraphNote.isEmpty() && r36sGraphNoteAge.isValid() && r36sGraphNoteAge.elapsed() < 4000)
        editText = r36sGraphNote;
    else if (int n = r36sGraphChangedCount(g))
        editText = QString("%1 changed - FN+A: send back").arg(n);
    if (!editText.isEmpty())
        zoomText = zoomText.isEmpty() ? editText : editText + "   " + zoomText;
    int zoomW = zoomText.isEmpty() ? 0 : qMin(QFontMetrics(bold).horizontalAdvance(zoomText) + 12, head.width() * 2 / 3);
    p.drawText(head.adjusted(0, 0, -zoomW, 0), Qt::AlignLeft | Qt::AlignVCenter,
               QFontMetrics(bold).elidedText(g.title + what[qBound(0, g.mode, 2)], Qt::ElideRight, head.width() - zoomW));
    if (zoomW)
    {
        p.setPen(pal.highlight().color());
        p.drawText(head, Qt::AlignRight | Qt::AlignVCenter, QFontMetrics(bold).elidedText(zoomText, Qt::ElideRight, zoomW - 6));
    }
    p.setFont(f);
    QRect readout(r.x() + 4, r.bottom() - fm.height() - 7, r.width() - 8, fm.height() + 6);
    QRect area = r.adjusted(6, fm.height() + 8, -6, -(fm.height() + 12));
    if (g.mode == 0)
        r36sGraphPaintSurface(p, area, g, pal);
    else
        r36sGraphPaintLines(p, area, g, pal);
    r36sGraphReadout(p, readout, g, pal);
}
// ===== end R36S 2D / 3D graph =====

static QPointer<QWidget> r36sGraphWidget;   // R36S: the graph page (set in r36sGraphViewCreate)
 
// R36S: a short message in the graph's top line (4 s)
static void r36sGraphSay(QWidget *w, const QString &text)
{
    r36sGraphNote = text;
    r36sGraphNoteAge.restart();
    if (w)
    {
        w->update();
        QPointer<QWidget> keep(w);
        QTimer::singleShot(4100, w, [keep]() { if (keep) keep->update(); });
    }
}
 
// R36S: send the changed cells back to their map. ask = Yes / No first. The graph then holds the map
// as it is now (z and z0 both), so nothing shows as changed. Returns false when nothing was written.
static bool r36sGraphDoSendBack(QWidget *parent, bool ask)
{
    R36SGraph &g = r36sGraph;
    int cols, rows;
    r36sGraphDims(g, cols, rows);
    QVector<int> index;
    QVector<double> value, sent;
    for (int r = 0; r < rows; r++)
        for (int c = 0; c < cols; c++)
            if (r36sGraphChanged(g, r, c))
            {
                index << r * cols + c;                  // the map data runs row by row
                value << g.z.at(r).at(c);
                sent << g.z0.at(r).at(c);
            }
    if (index.isEmpty())
    {
        r36sGraphSay(r36sGraphWidget, g.src ? "Nothing changed to send back" : "Only a map sent with Send To 2D/3D Graph can be changed");
        return false;
    }
    QString msg;
    QVector<double> all = r36sGraphSendBack(parent, ask, g.src, g.romId, g.map, index, value, sent, &msg);
    bool written = !all.isEmpty();
    if (written && all.size() >= rows * cols)
    {
        for (int r = 0; r < rows; r++)
            for (int c = 0; c < cols; c++)
                g.z[r][c] = all.at(r * cols + c);
        g.z0 = g.z;
    }
    r36sGraphSay(r36sGraphWidget, msg);
    return written;
}
 
// The graph page. A + stick (drag) turns the 3D view, the D-pad moves the crosshair,
// B puts the crosshair under the pointer, the right stick (wheel) zooms, Y (Enter) resets the view and zoom.
// R36S: R2 / L2 (Ctrl++ / Ctrl+-) and FN+R2 / FN+L2 (+ / -) step the crosshair cell, FN+A (S) sends
// the changes back to the table, FN+Select (Ctrl+Z) puts the crosshair cell back, X (right-click) = menu.

class R36SGraphBox : public QWidget
{
public:
    explicit R36SGraphBox(QWidget *parent) : QWidget(parent) { setFocusPolicy(Qt::StrongFocus); }
protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        r36sGraphPaint(p, rect(), r36sGraph, palette());
    }
    void mousePressEvent(QMouseEvent *e) override
    {
        setFocus();
        if (e->button() == Qt::LeftButton)
        {
            dragging = true;
            last = e->pos();
        }
    }
    void mouseMoveEvent(QMouseEvent *e) override
    {
        if (!dragging)
            return;
        QPoint d = e->pos() - last;
        last = e->pos();
        turn(-d.x() * 0.5, d.y() * 0.4);
    }
    void mouseReleaseEvent(QMouseEvent *) override { dragging = false; }
// R36S: wheel / right stick = zoom (R2 / L2 now step the crosshair cell, like in the table)
    void wheelEvent(QWheelEvent *e) override
    {
        if (r36sGraph.mode < 0)
            return QWidget::wheelEvent(e);
        wheelRest += e->angleDelta().y();
        int notches = wheelRest / 120;          // one notch = 120 (the R36S right stick sends the same)
        wheelRest -= notches * 120;
        for (; notches > 0; notches--) zoom(true);
        for (; notches < 0; notches++) zoom(false);
        e->accept();
    }
    // R36S: X (right-click) = the graph's menu
    void contextMenuEvent(QContextMenuEvent *e) override
    {
        if (r36sGraph.mode < 0)
            return;
        const int n = r36sGraphChangedCount(r36sGraph);
        QMenu m(this);
        QAction *send = m.addAction(QString("Send back to table (%1 changed)     FN+A / S").arg(n));
        QAction *cell = m.addAction("Put this cell back     FN+Select / Ctrl+Z");
        QAction *all = m.addAction("Discard all changes");
        m.addSeparator();
        QAction *reset = m.addAction("Starting view, no zoom     Y / Enter");
        send->setEnabled(n > 0);
        cell->setEnabled(r36sGraphChanged(r36sGraph, r36sGraphRow, r36sGraphCol));
        all->setEnabled(n > 0);
        QAction *a = m.exec(e->globalPos());
        if (a == send)
            r36sGraphDoSendBack(this, true);
        else if (a == cell)
            putCellBack();
        else if (a == reset)
            resetView();
        else if (a == all &&
                 QMessageBox::question(this, "Discard changes", QString("Put all %1 changed cell%2 back to the values sent?")
                                       .arg(n).arg(n == 1 ? "" : "s"), QMessageBox::Yes | QMessageBox::No, QMessageBox::No) == QMessageBox::Yes)
        {
            r36sGraph.z = r36sGraph.z0;
            r36sGraphSay(this, "Changes discarded");
        }
        e->accept();
    }
    void keyPressEvent(QKeyEvent *e) override
    {
        if (r36sGraph.mode < 0)
        {
            QWidget::keyPressEvent(e);
            return;
        }
        
        const bool ctrl = e->modifiers() & Qt::ControlModifier;
        if (e->key() == Qt::Key_Z && ctrl)
        {
            putCellBack();                       // FN+Select: the crosshair cell back to its value when sent
            return;
        }
        switch (e->key())
        {
        case Qt::Key_Left:   moveCross(-1, 0); break;
        case Qt::Key_Right:  moveCross(1, 0);  break;
        case Qt::Key_Up:     moveCross(0, -1); break;
        case Qt::Key_Down:   moveCross(0, 1);  break;
        case Qt::Key_Plus:
        case Qt::Key_Equal:                      // R2 = Ctrl++ fine, FN+R2 = + coarse (same as the table)
            step(ctrl ? "fine_inc" : "coarse_inc");
            break;
        case Qt::Key_Minus:                      // L2 = Ctrl+- fine, FN+L2 = - coarse
            step(ctrl ? "fine_dec" : "coarse_dec");
            break;
        case Qt::Key_S:                          // FN+A: send the changes back to the table
            r36sGraphDoSendBack(this, true);
            break;
        case Qt::Key_PageUp:                     // PC: zoom in (also the wheel)
            zoom(true);
            break;
        case Qt::Key_PageDown:                   // PC: zoom out
            zoom(false);
            break;
        case Qt::Key_Escape:                     // B: crosshair to the point under the pointer
            pickAtPointer();
            break;
        case Qt::Key_Return:
        case Qt::Key_Enter:                      // Y: starting view, no zoom
            resetView();
            break;
        default:
            QWidget::keyPressEvent(e);
        }
    }
private:
    bool dragging = false;
    QPoint last;
    int wheelRest = 0;
    void zoom(bool in)
    {
        r36sGraphZoom = in ? qMin(R36S_GRAPH_ZOOM_MAX, r36sGraphZoom * R36S_GRAPH_ZOOM_STEP)
                           : qMax(1.0, r36sGraphZoom / R36S_GRAPH_ZOOM_STEP);
        update();
    }
    void resetView()
    {
        r36sGraphAz = R36S_GRAPH_AZ0;
        r36sGraphEl = R36S_GRAPH_EL0;
        r36sGraphZoom = 1.0;
        update();
    }
    // R36S: one fine / coarse step of the crosshair cell (only in the graph's copy until sent back)
    void step(const QString &action)
    {
        R36SGraph &g = r36sGraph;
        if (!g.src)
        {
            r36sGraphSay(this, "Axis graph: send the map with Send To 2D/3D Graph to change it");
            return;
        }
        r36sGraphCheckCross(g);                  // a new map that was not drawn yet: crosshair in it first
        if (r36sGraphRow < 0 || r36sGraphRow >= g.z.size() || r36sGraphCol < 0 || r36sGraphCol >= g.z.at(r36sGraphRow).size())
            return;
        double &v = g.z[r36sGraphRow][r36sGraphCol];
        QString why;
        v = r36sGraphStepValue(g.src, g.romId, g.map, v, action, &why);
        if (!why.isEmpty())
            r36sGraphSay(this, why);
        update();
    }
    // R36S: the crosshair cell back to its value when sent
    void putCellBack()
    {
        R36SGraph &g = r36sGraph;
        r36sGraphCheckCross(g);
        if (!r36sGraphChanged(g, r36sGraphRow, r36sGraphCol))
            return;
        g.z[r36sGraphRow][r36sGraphCol] = g.z0.at(r36sGraphRow).at(r36sGraphCol);
        update();
    }
    void turn(double dAz, double dEl)
    {
        if (r36sGraph.mode != 0)
            return;                                         // line graphs do not turn
        r36sGraphAz = std::fmod(r36sGraphAz + dAz + 540.0, 360.0) - 180.0;
        r36sGraphEl = qBound(0.0, r36sGraphEl + dEl, 90.0);  // from level with the floor to straight down
        update();
    }
    static QPointF pt(int cols, int col, int row)
    {
        return r36sGraphPts.value(row * cols + col, QPointF(-1e9, -1e9));
    }
    // Move one cell. Left / Right go along the table axis that runs more sideways on screen,
    // Up / Down along the other one, each in the direction that matches the screen.
    void moveCross(int kx, int ky)
    {
        int cols, rows;
        r36sGraphDims(r36sGraph, cols, rows);
        if (cols < 1 || rows < 1)
            return;
        const int c0 = r36sGraphCol, r0 = r36sGraphRow;
        QPointF vc = r36sGraphVecCol, vr = r36sGraphVecRow;      // whole X / Y axis on screen
        bool drawn = pt(cols, c0, r0).x() > -1e8;
        double lc = std::hypot(vc.x(), vc.y()), lr = std::hypot(vr.x(), vr.y());
        bool colSideways;                       // true: Left / Right change the column
        if (!drawn || (lc < 1 && lr < 1))
            colSideways = r36sGraph.mode != 2;  // not drawn yet: table order
        else if (lc < 1)
            colSideways = false;
        else if (lr < 1)
            colSideways = true;
        else
            colSideways = std::fabs(vc.x()) / lc >= std::fabs(vr.x()) / lr;
        QPointF v = (kx != 0) == colSideways ? vc : vr;          // the axis this key moves along
        double along = kx != 0 ? v.x() * kx : v.y() * ky;        // > 0: + step goes the pressed way
        int step = (drawn && along < 0) ? -1 : 1;
        if (!drawn)
            step = kx != 0 ? kx : -ky;
        int c = c0, r = r0;
        if ((kx != 0) == colSideways) c += step; else r += step;
        if (c < 0 || c >= cols || r < 0 || r >= rows)
            return;
        r36sGraphCol = c;
        r36sGraphRow = r;
        update();
    }
    // B: only while the pointer shows, and only inside the graph
    void pickAtPointer()
    {
        const QCursor *oc = QGuiApplication::overrideCursor();
        if (oc && oc->shape() == Qt::BlankCursor)
            return;                         // pointer hidden: B does nothing
        QPointF at = mapFromGlobal(QCursor::pos());
        if (!r36sGraphPickArea.contains(at))
            return;
        int cols, rows;
        r36sGraphDims(r36sGraph, cols, rows);
        double best = 60.0 * 60.0;          // nearest point, no further than 60 pixels
        int bc = -1, br = -1;
        for (int r = 0; r < rows; r++)
            for (int c = 0; c < cols; c++)
            {
                QPointF q = pt(cols, c, r);
                if (!r36sGraphPickArea.adjusted(-6, -6, 6, 6).contains(q))
                    continue;
                double d2 = (q.x() - at.x()) * (q.x() - at.x()) + (q.y() - at.y()) * (q.y() - at.y());
                if (d2 < best) { best = d2; bc = c; br = r; }
            }
        if (bc < 0)
            return;
        r36sGraphCol = bc;
        r36sGraphRow = br;
        update();
    }
};

static QPointer<R36SGraphBox> r36sGraphView;

static QWidget *r36sGraphViewCreate(QWidget *parent)
{
    R36SGraphBox *box = new R36SGraphBox(parent);   // the page takes the keys; L1 / R1 still switch
    r36sGraphView = box;
    r36sGraphWidget = box;
    return box;
}

    // ===== R36S desktops (L1 / R1) =====
    // L1 and R1 send Shift+Tab and Tab. On the FastECU screen and on the other desktops they
    // switch desktops; in dialogs (Log values, Set value, Settings ...) they stay Tab / Shift+Tab.
    // R36S (small screen): desktops 2-3 are pages in one separate full-screen window with no FastECU
    // menu, toolbar or status bar, so FastECU's shortcuts (Start, FN+Start, Connect ...) do not reach
    // them. Switching never opens or closes a window: pages flip inside that window, and going to or
    // from FastECU only raises one window above the other.
    // PC (bigger screen): the CSV viewer and 2D / 3D are each a normal window (title bar, minimize,
    // maximize, close) that can be dragged anywhere, e.g. next to FastECU or onto a second monitor.
    // Close only hides it; Tab brings it back. Where they were is kept in pc_windows.txt next to the program.
    // Logging and CSV keep running either way.
    #include <QApplication>
    #include <QPointer>
    #include <QStackedWidget>
    
    void r36sShowControls(QWidget *parent);   // R36S: Help > Controls (defined below)
    static const char *R36S_DESKTOP_NAMES[] = { "FastECU", "CSV viewer", "2D / 3D"};
    static const int R36S_DESKTOP_COUNT = 3;
    
    static QPointer<QMainWindow> r36sDeskMain;       // desktop 1 = FastECU main window
    static QPointer<QWidget> r36sDeskOverlay;        // R36S: one window holding desktops 2-3
    static QPointer<QStackedWidget> r36sDeskStack;   // its pages: index 0 = desktop 2
    static QPointer<QWidget> r36sDeskWin[R36S_DESKTOP_COUNT];   // PC: desktops 2-3, each its own window ([0] unused)
    
    // R36S or PC? Same test as Help > Controls: a small screen (640 x 480) = the R36S, pages in one
    // full-screen window. A bigger screen = the PC, normal windows.
    // FASTECU_DESKTOPS=pages or =windows forces one of them (to try the R36S way on the PC).
    static bool r36sDeskPages()
    {
        static int pages = -1;
        if (pages < 0)
        {
            QString force = qEnvironmentVariable("FASTECU_DESKTOPS").trimmed().toLower();
            if (force == "pages")
                pages = 1;
            else if (force == "windows")
                pages = 0;
            else
            {
                QScreen *s = QGuiApplication::primaryScreen();
                QRect avail = s ? s->availableGeometry() : QRect(0, 0, 640, 480);
                pages = (avail.width() <= 800 || avail.height() <= 600) ? 1 : 0;
            }
        }
        return pages == 1;
    }
    
    // Fill one desktop. Each later step replaces the placeholder for its own desktop here.
    static void r36sDesktopBuild(int index, QWidget *page)
    {
        QVBoxLayout *layout = new QVBoxLayout(page);
        QLabel *title = new QLabel(R36S_DESKTOP_NAMES[index], page);
        QFont font = title->font();
        font.setPointSize(24);
        font.setBold(true);
        title->setFont(font);
        title->setAlignment(Qt::AlignCenter);
        QLabel *info = new QLabel(QString("Desktop %1 of %2\n\nComing soon\n\nL1 / R1: switch desktops")
                                      .arg(index + 1).arg(R36S_DESKTOP_COUNT), page);
        info->setAlignment(Qt::AlignCenter);
        layout->addStretch();
        layout->addWidget(title);
        layout->addWidget(info);
        layout->addStretch();
    }
    
    // The look shared by the R36S window and the PC windows
    static void r36sDeskStyle(QWidget *w)
    {
        w->setAttribute(Qt::WA_QuitOnClose, false);   // closing it never quits FastECU
        w->setFocusPolicy(Qt::StrongFocus);
        w->setAutoFillBackground(true);   // FastECU's own colours
        // R36S: same blue highlight on the PC as on the R36S (Ubuntu would use its orange accent)
        QPalette pal = w->palette();
        pal.setColor(QPalette::Highlight, QColor(48, 140, 198));
        pal.setColor(QPalette::HighlightedText, Qt::white);
        pal.setColor(QPalette::Mid, QColor(160, 160, 160));   // line between graphs, visible on every system
        w->setPalette(pal);
    }
    
    // R36S: small menu bar like FastECU's own. File: Open log (CSV page only) / Quit, Edit (CSV page
    // only), Help: Controls. stack = the R36S window's pages (menus follow the page showing);
    // nullptr = a PC window holding one page: page 0 = CSV viewer, 1 = 2D / 3D.
    // R36S: the menus of the CSV and 2D/3D desktops' menu bar. Help there lost its link to the bar:
    // a click on its title did not close it and the D-pad could not move on from it (File and
    // Edit were fine). This does both for every menu of that bar, the same way:
    //  - a click on the title of the open menu closes it
    //  - Left / Right (D-pad) closes it and opens the menu next to it (wraps round)
    class R36SMenuTitleCloser : public QObject
    {
    public:
        explicit R36SMenuTitleCloser(QMenuBar *b) : QObject(b), bar(b) {}
    protected:
        bool eventFilter(QObject *obj, QEvent *ev) override
        {
            if (!bar)
                return false;
            QMenu *menu = qobject_cast<QMenu *>(obj);
            if (!menu)
                return false;
            if (ev->type() == QEvent::KeyPress)
            {
                const int key = static_cast<QKeyEvent *>(ev)->key();
                if (key != Qt::Key_Left && key != Qt::Key_Right)
                    return false;
                QList<QAction *> menus;                 // the bar's menus that are shown, in order
                for (QAction *a : bar->actions())
                    if (a->menu() && a->isVisible() && a->isEnabled())
                        menus << a;
                const int at = menus.indexOf(menu->menuAction());
                if (at < 0 || menus.size() < 2)
                    return false;
                QAction *next = menus.at((at + (key == Qt::Key_Right ? 1 : menus.size() - 1)) % menus.size());
                menu->close();
                QMenu *nextMenu = next->menu();
                nextMenu->popup(bar->mapToGlobal(bar->actionGeometry(next).bottomLeft()));
                for (QAction *a : nextMenu->actions())  // highlight its first item, as Qt does
                    if (a->isVisible() && a->isEnabled() && !a->isSeparator())
                    {
                        nextMenu->setActiveAction(a);
                        break;
                    }
                return true;
            }
            if (ev->type() != QEvent::MouseButtonPress)
                return false;
            QMouseEvent *me = static_cast<QMouseEvent *>(ev);
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
            const QPoint g = me->globalPosition().toPoint();
#else
            const QPoint g = me->globalPos();
#endif
            if (menu->geometry().contains(g))
                return false;                       // a click inside the menu: as usual
            if (!bar->actionGeometry(menu->menuAction()).contains(bar->mapFromGlobal(g)))
                return false;                       // somewhere else: Qt closes it as usual
            menu->close();
            return true;
        }
    private:
        QPointer<QMenuBar> bar;
    };
 
    static QMenuBar *r36sDeskMenuBar(QWidget *w, QStackedWidget *stack, int page)
    {
        QMenuBar *bar = new QMenuBar(w);
        QMenu *file = bar->addMenu("File");
        QAction *openLog = file->addAction("Open log");
        file->addSeparator();
        QAction *quit = file->addAction("Quit");
        // R36S: Edit (CSV viewer page only): View values / Math channels
        QMenu *edit = bar->addMenu("Edit");
        QAction *viewValues = edit->addAction("View values...   (FN+X)");
        QAction *mathChannels = edit->addAction("Math channels...   (FN+A)");
        QObject::connect(viewValues, &QAction::triggered, viewValues, []() {
            if (r36sCsvViewer)
                r36sCsvViewer->showViewValues();
        });
        QObject::connect(mathChannels, &QAction::triggered, mathChannels, []() {
            if (r36sCsvViewer)
                r36sCsvViewer->showMath();
        });
        edit->addSeparator();
        QAction *tableView = edit->addAction("Table view on / off   (FN+B)");
        QAction *tableViews = edit->addAction("Table views...");
                        QAction *dynoView = edit->addAction("Dyno view...   (FN+L1, Ctrl+D)");
        dynoView->setShortcut(QKeySequence("Ctrl+D"));
        dynoView->setShortcutContext(Qt::WindowShortcut);
        QAction *dynoSettings = edit->addAction("Dyno settings...");
        QObject::connect(dynoSettings, &QAction::triggered, dynoSettings, []() {
            if (r36sCsvViewer)
                r36sCsvViewer->showDynoSettings();
        });
        QObject::connect(dynoView, &QAction::triggered, dynoView, []() {
            if (r36sCsvViewer)
                r36sCsvViewer->showDynoView();
        });
        QAction *dynoPulls = edit->addAction("Dyno pulls in this log...");
        QObject::connect(dynoPulls, &QAction::triggered, dynoPulls, []() {
            if (r36sCsvViewer)
                r36sCsvViewer->showDynoPulls();
        });        
        edit->addSeparator();
        QAction *quickViews = edit->addAction("Quick views...");
        QAction *nextView = edit->addAction("Next quick view   (FN+R1)");
        QObject::connect(quickViews, &QAction::triggered, quickViews, []() {
            if (r36sCsvViewer)
                r36sCsvViewer->showQuickViews();
        });
        QObject::connect(nextView, &QAction::triggered, nextView, []() {
            if (r36sCsvViewer)
                r36sCsvViewer->showNextQuickView();
        });
        QObject::connect(tableView, &QAction::triggered, tableView, []() {
            if (r36sCsvViewer)
                r36sCsvViewer->showTableCycle();
        });
        QObject::connect(tableViews, &QAction::triggered, tableViews, []() {
            if (r36sCsvViewer)
                r36sCsvViewer->showTableViews();
        });
        if (stack)
            QObject::connect(stack, &QStackedWidget::currentChanged, edit, [edit](int now) {
                edit->menuAction()->setVisible(now == 0);   // page 0 = CSV viewer
            });
        else
            edit->menuAction()->setVisible(page == 0);
        QMenu *help = bar->addMenu("Help");
        QAction *controls = help->addAction("Controls (PC / R36S)");
        QObject::connect(file, &QMenu::aboutToShow, file, [openLog, stack, page]() {
            openLog->setVisible((stack ? stack->currentIndex() : page) == 0);   // page 0 = CSV viewer
        });
        QObject::connect(openLog, &QAction::triggered, openLog, []() {
            if (r36sCsvViewer)
                r36sCsvViewer->showLogList();
        });
        QObject::connect(quit, &QAction::triggered, quit, []() {
            if (MainWindow *m = qobject_cast<MainWindow*>(r36sDeskMain.data()))
                m->r36s_safe_quit();
        });
        QObject::connect(controls, &QAction::triggered, controls, [w]() { r36sShowControls(w); });
        R36SMenuTitleCloser *closer = new R36SMenuTitleCloser(bar);
        for (QMenu *m : bar->findChildren<QMenu *>())
            m->installEventFilter(closer);
        return bar;
    }
    
    // R36S: the one full-screen window, desktops 2-3 as pages
    static QWidget *r36sDesktopOverlay()
    {
        if (!r36sDeskOverlay)
        {
            // No parent, so it can go below FastECU; it does not keep FastECU open when FastECU closes
            QWidget *w = new QWidget(nullptr, Qt::Window | Qt::FramelessWindowHint);
            w->setObjectName("r36sDesktops");
            w->setWindowTitle("FastECU desktops");
            r36sDeskStyle(w);
            QVBoxLayout *layout = new QVBoxLayout(w);
            layout->setContentsMargins(0, 0, 0, 0);
            QStackedWidget *stack = new QStackedWidget(w);
            layout->setMenuBar(r36sDeskMenuBar(w, stack, 0));
            for (int i = 1; i < R36S_DESKTOP_COUNT; i++)
            {
                QWidget *page;
                if (i == 1)
                    page = r36sCsvViewerCreate(stack);       // desktop 2 = CSV viewer
                else if (i == 2)
                    page = r36sGraphViewCreate(stack);       // desktop 3 = 2D / 3D graph
                else
                {
                    page = new QWidget(stack);
                    r36sDesktopBuild(i, page);
                }
                stack->addWidget(page);
            }
            layout->addWidget(stack);
            r36sDeskOverlay = w;
            r36sDeskStack = stack;
        }
        return r36sDeskOverlay;
    }
    
    // ---- PC: where the CSV viewer / 2D / 3D windows were (pc_windows.txt next to the program) ----
    #include <QCoreApplication>
    // R36S: PC only - kept next to the FastECU program (build-pc/), not in a car's folder / zip
    static QString r36sPcWindowsFile()
    {
        return QDir(QCoreApplication::applicationDirPath()).filePath("pc_windows.txt");
    }
    static const char *R36S_DESK_KEYS[R36S_DESKTOP_COUNT] = { "", "csv", "graph" };
    
    static QMap<QString, QByteArray> r36sDeskPlacesRead()
    {
        QMap<QString, QByteArray> out;
        QFile f(r36sPcWindowsFile());
        if (!f.open(QIODevice::ReadOnly | QIODevice::Text))
            return out;
        while (!f.atEnd())
        {
            QString line = QString::fromUtf8(f.readLine()).trimmed();
            if (line.startsWith('#') || !line.contains('='))
                continue;
            out.insert(line.section('=', 0, 0).trimmed().toLower(),
                       QByteArray::fromBase64(line.section('=', 1).trimmed().toLatin1()));
        }
        return out;
    }
    
    static void r36sDeskPlacesSave()
    {
        if (r36sDeskPages())
            return;                                  // R36S: always full screen, nothing to keep
        QMap<QString, QByteArray> places = r36sDeskPlacesRead();
        bool changed = false;
        for (int i = 1; i < R36S_DESKTOP_COUNT; i++)
            if (r36sDeskWin[i])
            {
                QByteArray g = r36sDeskWin[i]->saveGeometry();
                if (places.value(R36S_DESK_KEYS[i]) != g)
                {
                    places.insert(R36S_DESK_KEYS[i], g);
                    changed = true;
                }
            }
        if (!changed)
            return;
        QFile f(R36S_FILES_DIR + "pc_windows.txt");
        if (!f.open(QIODevice::WriteOnly | QIODevice::Text | QIODevice::Truncate))
            return;
        QTextStream os(&f);
        os << "# PC: where the CSV viewer and 2D / 3D windows were last (FastECU writes this; delete it to reset)\n";
        for (auto it = places.constBegin(); it != places.constEnd(); ++it)
            os << it.key() << " = " << QString::fromLatin1(it.value().toBase64()) << "\n";
    }
    
    // PC: keeps the place when the window is closed (hidden)
    class R36SDeskPlaceSaver : public QObject
    {
    public:
        using QObject::QObject;
    protected:
        bool eventFilter(QObject *obj, QEvent *event) override
        {
            if (event->type() == QEvent::Hide)
                r36sDeskPlacesSave();
            return QObject::eventFilter(obj, event);
        }
    };
    
    // PC: desktop 2 or 3 as a normal window (title bar: minimize / maximize / close)
    static QWidget *r36sDeskWindow(int index)
    {
        if (!r36sDeskWin[index])
        {
            QWidget *w = new QWidget(nullptr, Qt::Window);   // no parent: moves on its own, own taskbar entry
            w->setObjectName(QString("r36sDesktop%1").arg(index));
            w->setWindowTitle(QString("FastECU - %1").arg(R36S_DESKTOP_NAMES[index]));
            if (r36sDeskMain)
                w->setWindowIcon(r36sDeskMain->windowIcon());
            r36sDeskStyle(w);
            QVBoxLayout *layout = new QVBoxLayout(w);
            layout->setContentsMargins(0, 0, 0, 0);
            layout->setMenuBar(r36sDeskMenuBar(w, nullptr, index - 1));
            layout->addWidget(index == 1 ? r36sCsvViewerCreate(w) : r36sGraphViewCreate(w));
            // Where it was last time; the first time: the right half of FastECU's screen
        // Where it was last time; the first time: the same size as FastECU's main window,
        // a little down and right of it (2D / 3D a little more), so the title bars show
        QByteArray g = r36sDeskPlacesRead().value(R36S_DESK_KEYS[index]);
        if (g.isEmpty() || !w->restoreGeometry(g))
        {
            QScreen *s = r36sDeskMain && r36sDeskMain->screen() ? r36sDeskMain->screen() : QGuiApplication::primaryScreen();
            QRect a = s ? s->availableGeometry() : QRect(0, 0, 1280, 800);
            QRect m = r36sDeskMain ? r36sDeskMain->geometry() : QRect(a.x() + 40, a.y() + 40, 900, 700);
            QSize size = m.size().boundedTo(a.size());
            QPoint at = m.topLeft() + QPoint(40, 40) * index;
            at.setX(qBound(a.left(), at.x(), qMax(a.left(), a.right() - size.width())));   // stays on the screen
            at.setY(qBound(a.top(), at.y(), qMax(a.top(), a.bottom() - size.height())));
            w->resize(size);
            w->move(at);
        }
            w->installEventFilter(new R36SDeskPlaceSaver(w));
            r36sDeskWin[index] = w;
        }
        return r36sDeskWin[index];
    }
    
    // The page that takes the keys on desktop 2 / 3
    static QWidget *r36sDeskPage(int index)
    {
        if (index == 1)
            return r36sCsvViewer.data();
        if (index == 2)
            return r36sGraphView.data();
        return nullptr;
    }
    
    // Which desktop a window is: 0 = FastECU, 1-2 = the others, -1 = a dialog or anything else
    static int r36sDesktopIndexOf(QWidget *w)
    {
        if (!w)
            return -1;
        if (w == r36sDeskMain)
            return 0;
        if (r36sDeskOverlay && w == r36sDeskOverlay && r36sDeskStack)
            return r36sDeskStack->currentIndex() + 1;
        for (int i = 1; i < R36S_DESKTOP_COUNT; i++)
            if (r36sDeskWin[i] && w == r36sDeskWin[i])
                return i;
        return -1;
    }
    
    static void r36sDesktopShow(int current, int index)
    {
        QMainWindow *win = r36sDeskMain;
        if (!win)
            return;
        index = ((index % R36S_DESKTOP_COUNT) + R36S_DESKTOP_COUNT) % R36S_DESKTOP_COUNT;
        if (index == current)
            return;
        if (!r36sDeskPages())
        {
            // PC: bring that window up (open it the first time, back from minimized or closed).
            // The others stay where they are, so two can be side by side.
            QWidget *w = index == 0 ? static_cast<QWidget*>(win) : r36sDeskWindow(index);
            if (w->isMinimized())
                w->setWindowState(w->windowState() & ~Qt::WindowMinimized);
            if (!w->isVisible())
                w->show();
            w->raise();
            w->activateWindow();
            if (QWidget *page = r36sDeskPage(index))
                page->setFocus();                    // keys go to that desktop
            return;
        }
        if (index == 0)
        {
            win->raise();
            win->activateWindow();
            if (r36sDeskOverlay)
                r36sDeskOverlay->lower();   // stays open behind FastECU
            return;
        }
        QWidget *overlay = r36sDesktopOverlay();
        r36sDeskStack->setCurrentIndex(index - 1);   // flip the page in place
        r36sDeskStack->currentWidget()->setFocus();   // keys go to that desktop
        if (current == 0)
        {
            overlay->setGeometry(win->geometry());   // same place and size as FastECU (full screen on the R36S)
            if (!overlay->isVisible())
                overlay->show();                     // only the first time
            overlay->raise();
            overlay->activateWindow();
            r36sDeskStack->currentWidget()->setFocus();
        }
    }
    
    class R36SDesktopSwitcher : public QObject
    {
    public:
        explicit R36SDesktopSwitcher(QObject *parent) : QObject(parent) {}
    protected:
        bool eventFilter(QObject *obj, QEvent *event) override
        {
            Q_UNUSED(obj)
            if (event->type() != QEvent::KeyPress)
                return false;
            QKeyEvent *ke = static_cast<QKeyEvent*>(event);
            if (ke->modifiers() & (Qt::ControlModifier | Qt::AltModifier))
                return false;
            bool prev = ke->key() == Qt::Key_Backtab ||
                        (ke->key() == Qt::Key_Tab && (ke->modifiers() & Qt::ShiftModifier));
            bool next = ke->key() == Qt::Key_Tab && !prev;
            if (!next && !prev)
                return false;
            // R36S: L1 / R1 with a menu open (File / Edit / Help ...) closes the menu and switches
            // the desktop. Before, the open menu took L1 / R1 and moved its highlight instead.
            for (int i = 0; i < 5; i++)
            {
                QMenu *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
                if (!menu)
                    break;
                menu->close();
            }
            if (QApplication::activeModalWidget() || QApplication::activePopupWidget())
                return false;                       // dialog or open list: normal Tab
            int current = r36sDesktopIndexOf(QApplication::activeWindow());
            if (current < 0)
                return false;                       // non-desktop window: normal Tab
            if (!ke->isAutoRepeat() && !r36sEcuBusy)
                r36sDesktopShow(current, current + (next ? 1 : -1));
            return true;                            // on a desktop Tab never moves focus
        }
    };
    
    // Called once from the MainWindow constructor
    void r36sDesktopsInstall(QMainWindow *win)
    {
        r36sDeskMain = win;
        QObject::connect(win, &QObject::destroyed, []() {
            r36sDeskPlacesSave();                    // PC: keep where the windows are
            delete r36sDeskOverlay.data();
            for (int i = 1; i < R36S_DESKTOP_COUNT; i++)
                delete r36sDeskWin[i].data();
        });
        QObject::connect(qApp, &QCoreApplication::aboutToQuit, qApp, []() { r36sDeskPlacesSave(); });
        qApp->installEventFilter(new R36SDesktopSwitcher(win));
        qApp->installEventFilter(new R36SPointerHider(win));   // R36S: pointer hides when not in use
    }
    // ===== end R36S desktops =====

// R36S: called from a map window's "Send To ... Graph" menu (menu_actions.cpp).
// mode 0 = 2D/3D, 1 = X axis, 2 = Y axis. z[row][col] uses row = Y step, col = X step.
// Replaces whatever graph was there and switches to desktop 3 (2D / 3D).
// R36S: a map sent to the CSV viewer's table view (Send To CSV Viewer, F8). Called from menu_actions.cpp.
void r36sCsvTableShow(const QString &title, const QString &xName, const QString &yName, const QString &zName,
                      const QVector<double> &x, const QVector<double> &y,
                      const QStringList &xText, const QStringList &yText, bool xNum, bool yNum,
                      const QVector<QVector<double> > &z, int dec)
{
    R36SCsvTable t;
    t.title = title;
    t.xName = xName;
    t.yName = yName;
    t.zName = zName;
    t.x = x;
    t.y = y;
    t.xText = xText;
    t.yText = yText;
    t.xNum = xNum;
    t.yNum = yNum;
    t.z = z;
    t.dec = qBound(0, dec, 4);
    r36sCsvTable = t;
    if (!r36sEcuBusy)                           // never switch desktops during a ROM read / write
    {
        int current = r36sDesktopIndexOf(QApplication::activeWindow());
        r36sDesktopShow(current < 0 ? 0 : current, 1);
    }
    if (r36sCsvViewer)
        r36sCsvViewer->tableSent();
}
// R36S: called by Send To 2D/3D Graph just before r36sGraphShow: the map it came from, so the graph
// can change its cells and send them back. Axis graphs don't call it (they can't be changed).
void r36sGraphSource(const void *def, const QString &romId, int map, int dec)
{
    r36sGraphPending = R36SGraph();
    r36sGraphPending.src = def;
    r36sGraphPending.romId = romId;
    r36sGraphPending.map = map;
    r36sGraphPending.dec = dec;
}
 
void r36sGraphShow(int mode, const QString &title, const QString &file,
                   const QString &xName, const QString &yName, const QString &zName,
                   const QVector<double> &x, const QVector<double> &y,
                   const QStringList &xText, const QStringList &yText,
                   const QVector<QVector<double> > &z)
{
    R36SGraph g;
    // R36S: where this copy came from (only set for Send To 2D/3D Graph), used once
    g.src = r36sGraphPending.src;
    g.romId = r36sGraphPending.romId;
    g.map = r36sGraphPending.map;
    g.dec = r36sGraphPending.dec;
    r36sGraphPending = R36SGraph();
    QVector<QVector<double> > zNow = z;
    // R36S: the graph still has changes not sent back: ask before this map replaces it
    if (int n = r36sGraphChangedCount(r36sGraph))
    {
        QWidget *parent = QApplication::activeWindow();
        QMessageBox box(QMessageBox::Question, "2D / 3D graph",
                        QString("The graph has %1 changed cell%2 in %3 not sent back to the table.")
                            .arg(n).arg(n == 1 ? "" : "s").arg(r36sGraph.title), QMessageBox::NoButton, parent);
        QPushButton *sendBtn = box.addButton("Send back", QMessageBox::AcceptRole);
        QPushButton *dropBtn = box.addButton("Discard", QMessageBox::DestructiveRole);
        QPushButton *keepBtn = box.addButton("Cancel", QMessageBox::RejectRole);
        box.setDefaultButton(sendBtn);
        box.setEscapeButton(keepBtn);
        box.exec();
        if (box.clickedButton() == sendBtn)
        {
            const void *oldSrc = r36sGraph.src;
            QString oldRom = r36sGraph.romId;
            int oldMap = r36sGraph.map;
            if (!r36sGraphDoSendBack(parent, false))
                return;                         // not written (ROM or map window closed): keep the graph as it is
            // the same map sent again: the copy was taken before the send back, so use the map as it is now
            if (g.src && g.src == oldSrc && g.romId == oldRom && g.map == oldMap && r36sGraph.z.size() == zNow.size())
                zNow = r36sGraph.z;
        }
        else if (box.clickedButton() != dropBtn)
            return;                             // Cancel: keep the graph and its changes
    }
    g.title = title;
    g.file = file;
    g.xName = xName;
    g.yName = yName;
    g.zName = zName;
    g.x = x;
    g.y = y;
    g.xText = xText;
    g.yText = yText;
    g.z = zNow;
    g.z0 = zNow;                                 // R36S: the values when sent (changed = differs from these)
    int nx = x.size(), ny = y.size();
    if (mode == 0)
        g.mode = (nx > 1 && ny > 1) ? 0 : (nx > 1 ? 1 : 2);   // one axis only: a single line
    else
        g.mode = mode;
    r36sGraph = g;
    if (r36sGraphView)
        r36sGraphView->update();

    if (r36sEcuBusy)
        return;                                 // never switch desktops during a ROM read / write
    int current = r36sDesktopIndexOf(QApplication::activeWindow());
    r36sDesktopShow(current < 0 ? 0 : current, 2);
    if (r36sGraphView)
        r36sGraphView->update();
}

// ===== end R36S Set value window =====


// ===== R36S: Help > Controls (PC / R36S) =====
// One page listing every control: the PC key, the R36S button that sends it, and what it does.
// Keep this up to date when gamepad_mouse.cpp or any R36S key handling changes.
// Full screen on a small screen (R36S), a normal window on a PC. D-pad / arrows scroll, B / Esc closes.
#include <QTextBrowser>
#include <QScreen>

static QString r36sControlsHtml()
{
    struct Row { const char *pc, *r36s, *action; };
    struct Section { const char *title; QVector<Row> rows; };
    const QVector<Section> sections = {
        { "Everywhere", {
            { "Move mouse",     "Left stick",          "Move the pointer. It hides after 3 s or when the D-pad / Y is used; move the stick to bring it back" },
            { "Mouse wheel",    "Right stick",         "Scroll" },
            { "Left click",     "A  (or L3)",          "Click. Ignored while the pointer is hidden (except in the calibration list)" },
            { "Right click",    "X",                   "Right-click menu" },
            { "Middle click",   "R3",                  "Middle click" },
            { "Esc",            "B",                   "Cancel / close a dialog" },
            { "Enter",          "Y",                   "OK / confirm" },
            { "Space",          "Select",              "Tick a box / press the highlighted button" },
            { "Tab / Shift+Tab","R1 / L1",             "Next / previous desktop: FastECU, CSV viewer, 2D / 3D graph. In a dialog: next / previous field" },
            { "-",              "Select + Start (hold)","Quit FastECU" },
            { "-",              "Power (tap)",         "Screen off / on" },
            { "Tab",            "-",                   "PC: the CSV viewer and 2D / 3D graph are their own windows; closing one only hides it, Tab brings it back. Their size is remembered" },
        } },
        { "Main page: logging and connection", {
            { "Ctrl+L",         "Start",               "Record. Off: connect if needed + 6 boxes + CSV.  Boxes only: CSV on.  Recording: all off, CSV saved" },
            { "Space",          "FN + Start",          "Logging. Off: connect if needed + 6 boxes (no CSV).  On: all off, CSV saved" },
            { "F3",             "FN + R1",             "Connect" },
            { "F4",             "FN + L1",             "Disconnect" },
        } },
        { "Main page: calibration list (tap it first)", {
            { "Click the list", "A on the list",       "The D-pad now moves in the list (tap a table to give it back)" },
            { "Up / Down",      "D-pad up / down",     "Move" },
            { "Right",          "D-pad right",         "Open a category and go to its first map" },
            { "Left",           "D-pad left",          "Back to the category and close it" },
            { "Enter",          "Y",                   "Open the map; Y again closes it (tick / untick)" },
            { "Click its tick", "A",                   "Same as Y" },
        } },
        { "Main page: map tables (tap the table first)", {
            { "Arrows",         "D-pad",               "Move between cells" },
            { "Ctrl++ / Ctrl+-","R2 / L2",             "Fine step up / down" },
            { "+ / -",          "FN + R2 / FN + L2",   "Coarse step up / down" },
            { "S",              "FN + A",              "Set value  ( =  +  -  x  / )" },
            { "Ctrl+H",         "FN + X",              "Interpolate horizontal" },
            { "Ctrl+J",         "FN + Y",              "Interpolate vertical" },
            { "Ctrl+I",         "FN + B",              "Interpolate both ways" },
            { "Ctrl+C / Ctrl+V","-",                   "Copy / paste the selected cells" },
            { "Ctrl+Z",         "FN + Select",         "Undo the last map edit, again for the one before (Edit > Undo map edit)" },
            { "F6",             "FN + D-pad up",       "Send this map to the 2D / 3D graph" },
            { "F7",             "FN + D-pad left",     "Send this map to the 2D / 3D graph (X axis to 2D: the map's menu)" },
            { "F8",             "FN + D-pad right",    "Send this map to the CSV viewer's table view (Y axis to 2D: the map's menu)" },
            { "F9",             "FN + D-pad down",     "Copy Table (whole table with its headers)" },
            { "Click the map's top-left icon", "A on that icon", "Window menu: Copy / Paste Table, Send To graph" },
        } },
        { "Desktop 2: CSV viewer (logs)", {
            { "Up / Down",      "D-pad up / down",     "Move through the value list" },
            { "Enter",          "Y",                   "Graph setup (graph, side, colour) for the highlighted value" },
            { "Click a value",  "A on a value",        "Highlight it and open its graph setup" },
            { "Click a graph",  "A on a graph",        "Move the dotted line there (saved logs)" },
            { "Left / Right",   "D-pad left / right",  "Move the dotted line" },
            { "Shift + Left / Right", "FN + D-pad left / right", "Move the dotted line fast" },
            { "+ / -  or wheel","R2 / L2  or right stick", "Zoom in / out (the dotted line stays put)" },
            { "Click in setup", "A in setup",          "Pick the graph / side / colour / Accept / Cancel under the pointer" },
            { "Space",          "Select",              "Log list (also File > Open log)" },
            { "S or M, or right-click", "FN + A, or X", "Math channels: add / edit / test (same list as Logger Setup > Math). Also Edit > Math channels" },
            { "Ctrl+H or V",    "FN + X",              "View values: pick which values are in the list (hidden ones stay in the log). Also Edit > View values" },
            { "F3, Q or Ctrl+J","FN + R1",             "Next quick view (saved graph layouts: Edit > Quick views...); after the last one, the display values" },
            { "T or Ctrl+I",    "FN + B",              "Table view (a map sent with F8): off / table + graph 1 / whole table. Also Edit > Table view" },
            { "F4 or Ctrl+D",   "FN + L1",             "Dyno view on / off (HP / ft-lb of each full-throttle pull). In it: Left / Right = RPM line, Up / Down = pull, Enter (Y) = Save pull (its own CSV in datalogs, with HP / ft-lb columns), S (FN + A) = Dyno settings, FN + L1 or B = close" },
            { "Esc",            "B",                   "Close the setup / log list" },
        } },
        { "Desktop 3: 2D / 3D graph", {
            { "Arrows",         "D-pad",               "Move the crosshair one cell" },
            { "Esc",            "B",                   "Crosshair to the point under the pointer (pointer showing)" },
            { "Drag",           "A + left stick",      "Turn the 3D view" },
            { "Wheel or Page Up / Down", "Right stick", "Zoom in / out around the crosshair" },
            { "Ctrl++ / Ctrl+-","R2 / L2",             "Fine step up / down of the crosshair cell only (same steps as the table). Changed cells get a white square" },
            { "+ / -",          "FN + R2 / FN + L2",   "Coarse step up / down of the crosshair cell only" },
            { "S",              "FN + A",              "Send the changed cells back to the map they came from (its window must be open). Ctrl+Z on the map undoes it" },
            { "Ctrl+Z",         "FN + Select",         "Put the crosshair cell back to its value when sent" },
            { "Right-click",    "X",                   "Menu: Send back, Put this cell back, Discard all changes, Starting view" },
            { "Enter",          "Y",                   "Starting view, no zoom" },
        } },
        { "Logger Setup > Math (formulas)", {
            { "Formula... button", "Select on Formula...", "New formula: the same builder as the CSV viewer (Value, signs, Add number, presets, test line)" },
            { "Enter or double-click", "Y on a formula", "Edit that formula" },
            { "Delete or right-click", "X on a formula",  "Delete that formula" },
            { "OK",             "Y on OK",             "Save (to log_setups/<ECU ID>_Formula.txt). Cancel (B) drops the changes" },
        } },
        { "On-screen keyboard (Keyboard... buttons: names, ECU ID, revision)", {
            { "Arrows",         "D-pad",               "Move between keys" },
            { "Enter",          "Y",                   "Press the key (Shift = one capital letter, Del = back, Space)" },
            { "-",              "Done key",            "OK: use the text" },
            { "Esc",            "B",                   "Cancel" },
            { "Type",           "-",                   "A real keyboard types too (PC)" },
        } },
        { "Set value window", {
            { "Left / Right",   "D-pad left / right",  "Pick a spot (far left = operation)" },
            { "Up / Down",      "D-pad up / down",     "Change it:  =  +  -  x  /  or a digit" },
            { "Type 0-9 . = + - * /", "-",             "Type the value directly (PC)" },
            { "Enter",          "Y",                   "Apply to every selected cell" },
            { "Esc",            "B",                   "Cancel" },
        } },
    };

    QString h = "<style>"
                "table { border-collapse: collapse; }"
                "td, th { padding: 2px 6px; border-bottom: 1px solid #c8c8c8; vertical-align: top; }"
                "th { text-align: left; background: #3b78c8; color: white; }"
                "td.k { font-weight: bold; }"
                "h3 { margin: 10px 0 2px 0; }"
                "</style>";
    h += "<p>FN works like Ctrl on the R36S: hold it, then press the other button. "
         "D-pad / arrows scroll this page, B / Esc closes it.</p>";
    for (const Section &s : sections)
    {
        h += QString("<h3>%1</h3><table width='100%'><tr><th width='27%'>PC</th><th width='25%'>R36S</th><th width='48%'>Action</th></tr>")
                 .arg(s.title);
        for (const Row &r : s.rows)
            h += QString("<tr><td class='k'>%1</td><td class='k'>%2</td><td>%3</td></tr>")
                     .arg(QString(r.pc).toHtmlEscaped(), QString(r.r36s).toHtmlEscaped(), QString(r.action).toHtmlEscaped());
        h += "</table>";
    }
    return h;
}

void r36sShowControls(QWidget *parent)
{
    QDialog dlg(parent);
    dlg.setWindowTitle("Controls (PC / R36S)");
    QVBoxLayout *layout = new QVBoxLayout(&dlg);
    layout->setContentsMargins(4, 4, 4, 4);
    QTextBrowser *text = new QTextBrowser(&dlg);
    text->setHtml(r36sControlsHtml());
    text->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);   // the tables wrap to the width
    layout->addWidget(text);
    QDialogButtonBox *buttons = new QDialogButtonBox(QDialogButtonBox::Close, &dlg);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    layout->addWidget(buttons);
    QScreen *screen = QGuiApplication::primaryScreen();
    QRect avail = screen ? screen->availableGeometry() : QRect(0, 0, 800, 600);
    if (avail.width() <= 800 || avail.height() <= 600)
        dlg.setGeometry(avail);                    // R36S: the whole screen
    else
        dlg.resize(760, qMin(700, avail.height() - 80));
    text->setFocus();                              // D-pad / arrows scroll straight away
    dlg.exec();
}
// ===== end R36S Help > Controls =====
