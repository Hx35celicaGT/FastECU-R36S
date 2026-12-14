// er_defs.cpp - see er_defs.h
#include "er_defs.h"
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QMap>
#include <QRegularExpression>
#include <algorithm>
#include <QXmlStreamReader>
#include <cmath>
#include <cstring>

static quint32 parseHex(QString t, bool *ok)
{
    t = t.trimmed();
    if (t.startsWith("0x", Qt::CaseInsensitive))
        t = t.mid(2);
    return t.toUInt(ok, 16);
}

// ================================================================ Param
int Param::size() const
{
    const QString s = storage.toLower();
    if (s == "float" || s == "uint32" || s == "int32")
        return 4;
    if (s == "uint16" || s == "int16")
        return 2;
    return 1;
}

bool Param::decode(const QByteArray &b, double *out) const
{
    const int n = size();
    if (b.size() < n)
        return false;
    quint32 u = 0;
    for (int i = 0; i < n; i++)
        u = (u << 8) | quint8(b.at(i));
    const QString s = storage.toLower();
    double x;
    if (s == "float")
    {
        float f;
        memcpy(&f, &u, 4);
        x = f;
    }
    else if (s == "int8")
        x = qint8(u);
    else if (s == "int16")
        x = qint16(u);
    else if (s == "int32")
        x = qint32(u);
    else
        x = u;
    bool ok = false;
    *out = evalExpr(expr, x, &ok);
    return ok;
}

// ================================================================ LoggerDefs
void LoggerDefs::load(const QStringList &files, const QString &ecuId)
{
    for (const QString &fn : files)
    {
        QFile f(fn);
        if (!f.open(QIODevice::ReadOnly))
        {
            problems << "can't open " + fn;
            continue;
        }
        QXmlStreamReader x(&f);
        Param p;
        bool inParam = false, inEcu = false, haveConv = false;
        QList<DtCode> codes;
        while (!x.atEnd())
        {
            x.readNext();
            if (x.isStartElement())
            {
                const QString n = x.name().toString();
                if (n == "ecuparam")
                {
                    p = Param();
                    p.id = x.attributes().value("id").toString();
                    p.name = x.attributes().value("name").toString();
                    p.stride = x.attributes().value("stride").toString().toInt();
                    p.file = QFileInfo(fn).fileName();
                    inParam = true;
                    haveConv = false;
                }
                else if (inParam && n == "ecu")
                {
                    const QStringList ids = x.attributes().value("id").toString().split(',');
                    inEcu = false;
                    for (const QString &i : ids)
                        if (i.trimmed().compare(ecuId, Qt::CaseInsensitive) == 0)
                            inEcu = true;
                }
                else if (inParam && inEcu && n == "address")
                {
                    const QString l = x.attributes().value("length").toString();
                    bool ok = false;
                    quint32 a = parseHex(x.readElementText(), &ok);
                    if (ok)
                    {
                        p.addr = a & 0xFFFFFF;
                        p.len = l.isEmpty() ? 1 : l.toInt();
                        p.found = true;
                    }
                }
                else if (inParam && !haveConv && n == "conversion")
                {
                    const QXmlStreamAttributes at = x.attributes();
                    if (at.hasAttribute("storagetype"))
                        p.storage = at.value("storagetype").toString();
                    else
                        p.storage = (p.len == 4 ? "uint32" : p.len == 2 ? "uint16" : "uint8");
                    p.expr = at.value("expr").toString();
                    p.units = at.value("units").toString();
                    haveConv = true;
                }
                else if (n == "dtcode")
                {
                    const QXmlStreamAttributes at = x.attributes();
                    DtCode d;
                    bool o1 = false, o2 = false;
                    d.name = at.value("name").toString();
                    d.tmp = parseHex(at.value("tmpaddr").toString(), &o1);
                    d.mem = parseHex(at.value("memaddr").toString(), &o2);
                    d.bit = at.value("bit").toString().toInt();
                    if (o1 && o2)
                        codes << d;
                }
            }
            else if (x.isEndElement())
            {
                const QString n = x.name().toString();
                if (n == "ecu")
                    inEcu = false;
                else if (n == "ecuparam")
                {
                    if (p.found)
                        params << p;
                    inParam = false;
                }
            }
        }
        if (x.hasError())
            problems << QString("%1: XML error line %2: %3").arg(QFileInfo(fn).fileName())
                        .arg(x.lineNumber()).arg(x.errorString());
        loaded << fn;
        if (dtcodes.isEmpty() && !codes.isEmpty())
        {
            dtcodes = codes;
            dtcodeFile = QFileInfo(fn).fileName();
        }
    }
}

Param LoggerDefs::find(const QString &prefix) const
{
    for (const Param &p : params)
        if (p.name.startsWith(prefix, Qt::CaseInsensitive))
            return p;
    return Param();
}

// ================================================================ RomInfo
namespace {
struct TableDef { QString name, scaling; quint32 addr = 0; bool hasAddr = false; int elements = 0; };
struct ScalingDef { QString storage = "float", expr = "x"; };

void scanDef(const QString &fn, QMap<QString, TableDef> *tables, QMap<QString, ScalingDef> *scalings,
             QString *include, QString *idAddr, QString *idString, QString *ecuid)
{
    QFile f(fn);
    if (!f.open(QIODevice::ReadOnly))
        return;
    QXmlStreamReader x(&f);
    int depth = 0;
    QString top;          // name of the top-level table being read
    while (!x.atEnd())
    {
        x.readNext();
        if (x.isStartElement())
        {
            const QString n = x.name().toString();
            const QXmlStreamAttributes at = x.attributes();
            if (n == "include" && include)
                *include = x.readElementText().trimmed();
            else if (n == "internalidaddress" && idAddr)
                *idAddr = x.readElementText().trimmed();
            else if (n == "internalidstring" && idString)
                *idString = x.readElementText().trimmed();
            else if (n == "ecuid" && ecuid)
                *ecuid = x.readElementText().trimmed();
            else if (n == "scaling")
            {
                ScalingDef s;
                if (at.hasAttribute("storagetype")) s.storage = at.value("storagetype").toString();
                if (at.hasAttribute("toexpr")) s.expr = at.value("toexpr").toString();
                (*scalings)[at.value("name").toString()] = s;
            }
            else if (n == "table")
            {
                depth++;
                if (depth == 1)
                {
                    top = at.value("name").toString();
                    TableDef &t = (*tables)[top];
                    t.name = top;
                    if (at.hasAttribute("scaling")) t.scaling = at.value("scaling").toString();
                    if (at.hasAttribute("elements")) t.elements = at.value("elements").toString().toInt();
                    if (at.hasAttribute("address"))
                    {
                        bool ok = false;
                        t.addr = parseHex(at.value("address").toString(), &ok);
                        t.hasAddr = ok;
                    }
                }
                else if (depth == 2 && at.hasAttribute("elements") && !top.isEmpty())
                {
                    TableDef &t = (*tables)[top];
                    if (t.elements == 0)                  // axis-only tables: the static axis holds the count
                        t.elements = at.value("elements").toString().toInt();
                }
            }
        }
        else if (x.isEndElement() && x.name().toString() == "table")
        {
            depth--;
            if (depth == 0)
                top.clear();
        }
    }
}
} // namespace

static QString findDef(const QString &defs, const QString &name)
{
    QDirIterator it(defs, QStringList() << name + ".xml", QDir::Files, QDirIterator::Subdirectories);
    return it.hasNext() ? it.next() : QString();
}

QList<FlashRecordLine> readFlashRecord(const QString &carDir)
{
    QList<FlashRecordLine> out;
    QFile f(carDir + "/flash_history.txt");
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text))
        return out;
    while (!f.atEnd())
    {
        const QString line = QString::fromUtf8(f.readLine()).trimmed();
        if (line.isEmpty() || line.startsWith('#'))
            continue;
        const QStringList p = line.split('\t');
        if (p.size() < 5)
            continue;
        FlashRecordLine r;
        r.raw = line;
        r.date = p.at(0);
        r.what = p.at(1);
        r.result = p.at(2);
        r.ecuId = p.at(3).startsWith("ECU ") ? p.at(3).mid(4) : p.at(3);
        r.file = p.at(4);
        r.md5 = p.size() > 5 && p.at(5).startsWith("md5 ") ? p.at(5).mid(4) : QString();
        out << r;
    }
    return out;
}

// "E2UE101I_V21_2026-12-07_15h24.bin" -> "2026-12-07 15:24" (sorts by time); "" = no date in the name
static QString nameDate(const QString &file)
{
    static const QRegularExpression re("(20\\d\\d)-(\\d\\d)-(\\d\\d)(?:_(\\d\\d)h(\\d\\d))?");
    const QRegularExpressionMatch m = re.match(file);
    if (!m.hasMatch())
        return QString();
    return QString("%1-%2-%3 %4:%5").arg(m.captured(1), m.captured(2), m.captured(3),
                                         m.captured(4).isEmpty() ? QString("00") : m.captured(4),
                                         m.captured(5).isEmpty() ? QString("00") : m.captured(5));
}

void RomInfo::load(const QString &carDir, const QString &ecuId)
{
    const QString defs = carDir + "/definitions";
    // every EcuFlash ROM definition for this ECU ID (a patched ROM like MeRpMoD has its own, which
    // includes the stock one)
    struct Cand { QString file, idAddr, idString, include; };
    QList<Cand> cands;
    QDirIterator it(defs, QStringList() << "*.xml", QDir::Files, QDirIterator::Subdirectories);
    while (it.hasNext())
    {
        const QString fn = it.next();
        if (fn.contains("/Romraider/", Qt::CaseInsensitive))
            continue;
        QFile f(fn);
        if (!f.open(QIODevice::ReadOnly) || !f.read(4096).contains(("<ecuid>" + ecuId + "</ecuid>").toLatin1()))
            continue;
        Cand c;
        c.file = fn;
        QMap<QString, TableDef> t;
        QMap<QString, ScalingDef> sc;
        scanDef(fn, &t, &sc, &c.include, &c.idAddr, &c.idString, nullptr);
        cands << c;
    }
    if (cands.isEmpty())
    {
        problem = "no ROM definition with ECU ID " + ecuId + " in " + defs;
        return;
    }
    // the ROM file on the car that one of them matches (its internal ID at its address); on a tie the
    // longer ID wins (the patched ROM's own definition). Order tried: the flash record's last good
    // flash, then the newest date in the file name, then the newest file date.
    QFileInfoList bins = QDir(carDir + "/roms").entryInfoList(QStringList() << "*.bin" << "*.BIN", QDir::Files, QDir::Time);
    std::stable_sort(bins.begin(), bins.end(), [](const QFileInfo &a, const QFileInfo &b) {
        return nameDate(a.fileName()) > nameDate(b.fileName());    // no date in the name = after those with one
    });
    QString flashed;
    const QList<FlashRecordLine> record = readFlashRecord(carDir);
    for (int i = record.size() - 1; i >= 0 && flashed.isEmpty(); i--)
        if (record.at(i).what == "flash" && record.at(i).result == "ok")
            flashed = record.at(i).file;
    for (int i = 0; i < bins.size(); i++)
        if (!flashed.isEmpty() && bins.at(i).fileName() == flashed)
        {
            bins.move(i, 0);
            break;
        }
    QByteArray rom;
    int best = -1;
    for (const QFileInfo &fi : bins)
    {
        QFile f(fi.absoluteFilePath());
        if (!f.open(QIODevice::ReadOnly))
            continue;
        const QByteArray d = f.readAll();
        for (int k = 0; k < cands.size(); k++)
        {
            bool ok = false;
            const quint32 at = parseHex(cands.at(k).idAddr, &ok);
            const QByteArray id = cands.at(k).idString.toLatin1();
            if (ok && !id.isEmpty() && d.mid(at, id.size()) == id
                && (best < 0 || id.size() > cands.at(best).idString.size()))
                best = k;
        }
        if (best >= 0)
        {
            rom = d;
            binFile = fi.fileName();
            if (!flashed.isEmpty() && binFile == flashed)
                binWhy = "the last flash in flash_history.txt";
            else if (!nameDate(binFile).isEmpty())
                binWhy = flashed.isEmpty() ? QString("newest date in the file names (no flash record yet)")
                                           : "newest date in the file names (" + flashed + " from the flash record is not in roms/)";
            else
                binWhy = "newest file date";
            break;
        }
    }
    if (best < 0)
    {
        problem = "no ROM file in " + carDir + "/roms matches a ROM definition for " + ecuId;
        return;
    }
    defFile = cands.at(best).file;
    romId = cands.at(best).idString;

    // the definition and everything it includes; the most specific one wins for each table field
    QList<QMap<QString, TableDef>> levels;
    QMap<QString, ScalingDef> scalings;
    QString fn = defFile;
    for (int depth = 0; depth < 6 && !fn.isEmpty(); depth++)
    {
        QMap<QString, TableDef> t;
        QString inc;
        scanDef(fn, &t, &scalings, &inc, nullptr, nullptr, nullptr);
        levels << t;
        fn = inc.isEmpty() ? QString() : findDef(defs, inc);
    }
    auto merged = [&](const QString &name) {
        TableDef r;
        r.name = name;
        for (const QMap<QString, TableDef> &lv : levels)
        {
            if (!lv.contains(name)) continue;
            const TableDef &t = lv.value(name);
            if (!r.hasAddr && t.hasAddr) { r.addr = t.addr; r.hasAddr = true; }
            if (r.elements == 0) r.elements = t.elements;
            if (r.scaling.isEmpty()) r.scaling = t.scaling;
        }
        return r;
    };
    auto readAxis = [&](const QString &prefix, Axis *ax) {
        QStringList names;
        for (const QMap<QString, TableDef> &lv : levels)
            for (const QString &n : lv.keys())
                if (n.startsWith(prefix) && !names.contains(n)) names << n;
        for (const QString &n : names)
        {
            const TableDef t = merged(n);
            if (!t.hasAddr) continue;
            const ScalingDef sd = scalings.value(t.scaling);
            Param p;
            p.storage = sd.storage;
            p.expr = sd.expr;
            const int sz = p.size();
            if (t.elements <= 0 || t.elements > 32 || int(t.addr) + t.elements * sz > rom.size())
                continue;
            ax->edges.clear();
            for (int k = 0; k < t.elements; k++)
            {
                double v = 0;
                if (p.decode(rom.mid(t.addr + k * sz, sz), &v))
                    ax->edges << v;
            }
            ax->name = n;
            ax->found = ax->edges.size() == t.elements;
            if (ax->found) return;
        }
    };
    readAxis("Fine Correction Rows (RPM)", &rows);
    readAxis("Fine Correction Columns (Load)", &cols);
    if (!rows.found || !cols.found)
        problem = "Fine Correction Rows / Columns not found in " + QFileInfo(defFile).fileName() + " or its includes";
}

// ================================================================ expressions
namespace {
struct ExprParser
{
    QString s;
    int i = 0;
    double x = 0;
    bool ok = true;

    void ws() { while (i < s.size() && s.at(i).isSpace()) i++; }
    double primary()
    {
        ws();
        if (i >= s.size()) { ok = false; return 0; }
        const QChar c = s.at(i);
        if (c == '(')
        {
            i++;
            double v = andExpr();
            ws();
            if (i < s.size() && s.at(i) == ')') i++; else ok = false;
            return v;
        }
        if (c == '-') { i++; return -primary(); }
        if (c == '+') { i++; return primary(); }
        if (c == 'x' || c == 'X') { i++; return x; }
        int st = i;
        while (i < s.size() && (s.at(i).isDigit() || s.at(i) == '.' || s.at(i) == 'e' || s.at(i) == 'E'
                                || ((s.at(i) == '-' || s.at(i) == '+') && i > st && (s.at(i - 1) == 'e' || s.at(i - 1) == 'E'))))
            i++;
        bool o = false;
        double v = s.mid(st, i - st).toDouble(&o);
        if (!o) ok = false;
        return v;
    }
    double term()
    {
        double v = primary();
        for (;;)
        {
            ws();
            if (i < s.size() && s.at(i) == '*') { i++; v *= primary(); }
            else if (i < s.size() && s.at(i) == '/') { i++; double d = primary(); v = d != 0 ? v / d : 0; }
            else return v;
        }
    }
    double sum()
    {
        double v = term();
        for (;;)
        {
            ws();
            if (i < s.size() && s.at(i) == '+') { i++; v += term(); }
            else if (i < s.size() && s.at(i) == '-') { i++; v -= term(); }
            else return v;
        }
    }
    double andExpr()
    {
        double v = sum();
        for (;;)
        {
            ws();
            if (i < s.size() && s.at(i) == '&') { i++; v = double(qint64(v) & qint64(sum())); }
            else return v;
        }
    }
};
} // namespace

double evalExpr(const QString &expr, double x, bool *ok)
{
    if (expr.trimmed().isEmpty())
    {
        if (ok) *ok = true;
        return x;
    }
    ExprParser p;
    p.s = expr;
    p.x = x;
    double v = p.andExpr();
    p.ws();
    if (p.i != p.s.size()) p.ok = false;
    if (ok) *ok = p.ok;
    return v;
}

QString fmtNum(double v, int decimals)
{
    if (std::fabs(v) < 0.5 * std::pow(10.0, -decimals))
        v = 0;
    return QString::number(v, 'f', decimals);
}
