// ecuReader - reads learned values, trouble codes and the OBD2 freeze frame. READ ONLY.
// Version 0.1 (2026-12-13). Design: claude/tune-report-design-2026-12-12.md
//
//   ecureader --car <car folder> --learned            IAM, A/F learning, knock table, warm run count
//   ecureader --car <car folder> --dtc                Subaru codes (SSM) + OBD2 codes + freeze frame
//   ecureader --car <car folder> --report <out dir>   both, written to files for the Tune Report
// Options: --port /dev/ttyACMx (default: first Tactrix found), --no-obd (skip OBD2),
//          --progress-lines (Tune Manager reads @step / @pct / @ok / @fail lines).
// Exit: 0 done, 1 no Tactrix, 2 no ECU answer, 3 done but something was not read, 4 bad arguments.
#include "er_defs.h"
#include "er_link.h"
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSet>
#include <QSettings>
#include <QTextStream>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <unistd.h>

static const char *VERSION = "0.2";

// ================================================================ screen / progress
class Ui
{
public:
    bool lines = false;          // --progress-lines
    void step(const QString &s)
    {
        cur = s;
        last = -1;
        if (lines) out("@step " + s);
        else pct(0);
    }
    void pct(int p)
    {
        p = qBound(0, p, 100);
        if (p == last) return;
        last = p;
        if (lines) { out(QString("@pct %1").arg(p)); return; }
        const int fill = p / 5;
        fprintf(stdout, "\r%-26s [%s%s] %3d%%", qPrintable(cur), qPrintable(QString(fill, '#')),
                qPrintable(QString(20 - fill, '-')), p);
        fflush(stdout);
    }
    void ok(const QString &t = QString())
    {
        if (lines) { out("@ok " + t); return; }
        pct(100);
        fprintf(stdout, "  OK %s\n", qPrintable(t));
        fflush(stdout);
    }
    void fail(const QString &t)
    {
        if (lines) { out("@fail " + t); return; }
        fprintf(stdout, "  FAILED %s\n", qPrintable(t));
        fflush(stdout);
    }
    void text(const QString &t) { out(t); }
private:
    QString cur;
    int last = -1;
    void out(const QString &t) { fprintf(stdout, "%s\n", qPrintable(t)); fflush(stdout); }
};

static bool writeText(const QString &fn, const QStringList &lines)
{
    QFile f(fn + ".part");
    if (!f.open(QIODevice::WriteOnly)) return false;
    f.write((lines.join("\n") + "\n").toUtf8());
    f.close();
    QFile::remove(fn);
    return f.rename(fn);
}

static QString rangeName(const QList<double> &e, int i, int dec)
{
    if (e.isEmpty()) return QString::number(i);
    if (i == 0) return "<" + fmtNum(e.first(), dec);
    if (i >= e.size()) return ">" + fmtNum(e.last(), dec);
    return fmtNum(e.at(i - 1), dec) + "-" + fmtNum(e.at(i), dec);
}

// ================================================================ results
struct Learned
{
    bool read = false;
    QString note;                // what was not available
    QStringList lines;           // learned.txt
    QStringList csv;             // learned.csv (knock table)
    QByteArray raw;              // learned_raw.bin
    quint32 rawStart = 0;
    int warmRuns = -1;
    double iam = -1;
    int coolantC = -999;
};

struct Codes
{
    bool ssmRead = false, obdRead = false;
    QStringList lines;           // dtc.txt
    QStringList ff;              // freeze_frame.txt
    QString obdBus;
    QString note;
};

// ================================================================ learned values
static Learned readLearned(Tactrix &t, const LoggerDefs &defs, const RomInfo &rom, Ui &ui)
{
    Learned L;
    ui.step("Reading>learning");
    auto pick = [&](const QStringList &names, bool preferFloat) {
        Param best;
        for (const QString &n : names)
        {
            Param p = defs.find(n);
            if (!p.found) continue;
            if (!preferFloat || p.storage == "float") return p;
            if (!best.found) best = p;
        }
        return best;
    };
    const Param flkc = defs.find("FLKC Table Start");
    const Param area = defs.find("Learned RAM Area");
    const Param warm = defs.find("Warm Run Count Since Reset");
    const Param iam = pick(QStringList() << "IAM (4-byte)" << "Advance Multiplier" << "IAM", true);
    QList<Param> af;
    for (const char *r : { "A", "B", "C", "D" })
        af << pick(QStringList() << QString("A/F Learning #1 %1 (Stored)").arg(r)
                                 << QString("A/F Learning #1 %1").arg(r), true);

    const int rowsN = rom.rows.found ? rom.rows.edges.size() + 1 : 0;
    const int colsN = rom.cols.found ? rom.cols.edges.size() + 1 : 0;
    const int stride = flkc.found ? (flkc.stride > 0 ? flkc.stride : flkc.size()) : 0;
    const bool table = flkc.found && rowsN > 0 && colsN > 0;

    // one block read from the lowest learned address to the end of the knock table
    quint32 lo = 0xFFFFFF, hi = 0;
    auto span = [&](const Param &p, int bytes) {
        if (!p.found) return;
        lo = qMin(lo, p.addr);
        hi = qMax(hi, p.addr + quint32(bytes));
    };
    span(area, 1);
    span(warm, 1);
    span(iam, 8);
    for (const Param &p : af) span(p, 8);
    if (table) span(flkc, rowsN * colsN * stride);
    if (hi <= lo || hi - lo > 4096)
    {
        ui.fail("no learned values defined for this ECU in its logger file");
        L.note = "Learned values: not defined for this ECU (no entries in its logger file).";
        return L;
    }
    QByteArray data, okMask;
    t.read(lo, int(hi - lo), &data, &okMask, [&](int d, int n) { ui.pct(d * 90 / n); });
    L.raw = data;
    L.rawStart = lo;
    int missing = okMask.count('\0');

    auto bytesAt = [&](quint32 a, int n) { return data.mid(int(a - lo), n); };
    auto checkWords = [&](quint32 a) {             // float + ~(hi16+lo16) twice (32-bit Denso cells)
        const QByteArray c = bytesAt(a, 8);
        if (c.size() < 8) return false;
        const quint16 h = (quint8(c[0]) << 8) | quint8(c[1]), l = (quint8(c[2]) << 8) | quint8(c[3]);
        const quint16 w = quint16(~(h + l));
        return ((quint8(c[4]) << 8) | quint8(c[5])) == w && ((quint8(c[6]) << 8) | quint8(c[7])) == w;
    };

    // standard SSM values: IAM 0xF9 (x/16), FLKC now 0x199, coolant 0x08 (x-40 C)
    QList<int> std3;
    const bool haveStd = t.readList(QList<quint32>() << 0xF9 << 0x199 << 0x08, &std3);
    ui.pct(100);

    QStringList &o = L.lines;
    o << QString("Learned values  %1").arg(QDateTime::currentDateTime().toString("yyyy-MM-dd HH:mm:ss"));
    o << "";
    if (warm.found)
    {
        const QByteArray wb = bytesAt(warm.addr, 1);
        const quint8 v = wb.isEmpty() ? 0 : quint8(wb.at(0));
        L.warmRuns = v;
        o << QString("Warm runs since the last learning reset: %1   (%2)").arg(v).arg(warm.name);
    }
    else
        o << "Warm runs since the last learning reset: not defined for this ECU";
    if (haveStd && std3.size() == 3)
        L.coolantC = std3.at(2) - 40;
    if (iam.found)
    {
        double v = 0;
        iam.decode(bytesAt(iam.addr, iam.size()), &v);
        L.iam = v;
        o << QString("IAM                  %1   (%2)").arg(fmtNum(v, 4), iam.name);
    }
    if (haveStd && std3.size() == 3)
    {
        if (!iam.found) L.iam = std3.at(0) / 16.0;
        o << QString("IAM (SSM 0x0000F9)   %1").arg(fmtNum(std3.at(0) / 16.0, 4));
        o << QString("Coolant at the read  %1 C").arg(L.coolantC);
    }
    o << "";
    o << "A/F Learning #1 (long-term fuel trim per airflow range; used in open loop too)";
    const char *letters = "ABCD";
    for (int i = 0; i < 4; i++)
    {
        const Param &p = af.at(i);
        if (!p.found) { o << QString("  %1    not defined for this ECU").arg(letters[i]); continue; }
        double v = 0;
        p.decode(bytesAt(p.addr, p.size()), &v);
        const bool chk = p.storage == "float" ? checkWords(p.addr) : true;
        o << QString("  %1  %2 %3%4").arg(letters[i]).arg(fmtNum(v, 2), 7).arg(p.units.trimmed())
               .arg(chk ? QString() : QString("   (check words do not match)"));
    }
    o << "";
    if (!flkc.found)
        o << "Fine learning knock table: address not known for this ECU (no FLKC Table Start entry)";
    else if (!table)
        o << "Fine learning knock table: size not known (" + (rom.problem.isEmpty() ? QString("ROM definition") : rom.problem) + ")";
    else
    {
        o << "Fine learning knock correction (degrees; negative = timing pulled)";
        o << "rows = " + rom.rows.name.trimmed();
        o << "columns = " + rom.cols.name.trimmed();
        o << "labels from " + rom.binFile + "  (" + rom.binWhy + ")";
        QString h = QString("%1").arg("RPM \\ load", -11);
        QStringList csvHead;
        csvHead << "RPM/load";
        for (int c = 0; c < colsN; c++)
        {
            h += QString("%1").arg(rangeName(rom.cols.edges, c, 2), 10);
            csvHead << rangeName(rom.cols.edges, c, 2);
        }
        o << h;
        L.csv << csvHead.join(",");
        int bad = 0, nonzero = 0;
        const bool cw = flkc.storage == "float" && stride >= 8;
        for (int r = 0; r < rowsN; r++)
        {
            QString line = QString("%1").arg(rangeName(rom.rows.edges, r, 0), -11);
            QStringList cl;
            cl << rangeName(rom.rows.edges, r, 0);
            for (int c = 0; c < colsN; c++)
            {
                const quint32 a = flkc.addr + quint32((r * colsN + c) * stride);
                double v = 0;
                flkc.decode(bytesAt(a, flkc.size()), &v);
                const bool good = !cw || checkWords(a);
                bad += !good;
                nonzero += qAbs(v) > 0.001;
                line += QString("%1%2").arg(fmtNum(v, 2), 9).arg(good ? " " : "!");
                cl << fmtNum(v, 2);
            }
            o << line;
            L.csv << cl.join(",");
        }
        o << "";
        o << (nonzero == 0 ? QString("All %1 cells are 0 (nothing learned).").arg(rowsN * colsN)
                           : QString("%1 of %2 cells have learned a correction (not 0).").arg(nonzero).arg(rowsN * colsN))
             + (bad ? QString("  %1 cells marked ! have check words that do not match.").arg(bad) : QString());
    }
    if (haveStd && std3.size() == 3)
        o << QString("FLKC now (SSM 0x000199): %1 deg").arg(fmtNum(std3.at(1) * 0.25 - 32, 2));
    if (missing)
        o << QString("%1 bytes of the learned block could not be read.").arg(missing);
    L.read = true;
    if (missing) ui.fail(QString("%1 bytes not read").arg(missing));
    else ui.ok();
    return L;
}

// ================================================================ trouble codes
static void readSsmCodes(Tactrix &t, const LoggerDefs &defs, Codes &C, Ui &ui)
{
    ui.step("Reading>dtc");
    if (defs.dtcodes.isEmpty())
    {
        ui.fail("no <dtcode> list in the logger files");
        C.lines << "Subaru codes (SSM): no code list in this car's logger files.";
        return;
    }
    QSet<quint32> set;
    for (const DtCode &d : defs.dtcodes) { set.insert(d.tmp); set.insert(d.mem); }
    QList<quint32> addrs = set.values();
    std::sort(addrs.begin(), addrs.end());
    QList<int> vals;
    if (!t.readList(addrs, &vals, [&](int d, int n) { ui.pct(d * 100 / n); }))
    {
        ui.fail("no reply to the code read");
        C.lines << "Subaru codes (SSM): no reply from the ECU.";
        return;
    }
    QMap<quint32, int> v;
    int unsup = 0;
    for (int i = 0; i < addrs.size(); i++)
    {
        v[addrs.at(i)] = vals.at(i);
        unsup += vals.at(i) == 0xFF;               // address this ECU does not have
    }
    auto hit = [&](quint32 a, int bit) { int x = v.value(a, 0); return x != 0xFF && ((x >> bit) & 1); };
    QStringList cur, mem;
    for (const DtCode &d : defs.dtcodes)
    {
        if (hit(d.tmp, d.bit) && !cur.contains(d.name)) cur << d.name;
        if (hit(d.mem, d.bit) && !mem.contains(d.name)) mem << d.name;
    }
    C.lines << QString("Subaru codes (SSM, list from %1)").arg(defs.dtcodeFile);
    C.lines << QString("Current codes:   %1").arg(cur.isEmpty() ? "none" : "");
    for (const QString &n : cur) C.lines << "  " + n;
    C.lines << QString("Memorized codes: %1").arg(mem.isEmpty() ? "none" : "");
    for (const QString &n : mem) C.lines << "  " + n;
    if (unsup)
        C.lines << QString("(%1 of %2 code addresses are not on this ECU and were left out)").arg(unsup).arg(addrs.size());
    C.ssmRead = true;
    ui.ok(QString("%1 current, %2 memorized").arg(cur.size()).arg(mem.size()));
}

static QString dtcName(quint8 hi, quint8 lo)
{
    return QString("PCBU").at(hi >> 6) + QString("%1%2%3").arg((hi >> 4) & 3).arg(hi & 0xF, 0, 16)
           .arg(lo, 2, 16, QChar('0')).toUpper();
}

struct Pid { int pid; const char *name; int len; };
static QString pidText(int pid, int a, int b)
{
    switch (pid)
    {
    case 0x03: return QString("%1 %2 (02 = closed loop)").arg(a, 2, 16, QChar('0')).arg(b, 2, 16, QChar('0'));
    case 0x04: return fmtNum(a * 100.0 / 255, 1) + " %";
    case 0x05: return QString::number(a - 40) + " C";
    case 0x06: case 0x07: return (a >= 128 ? "+" : "") + fmtNum((a - 128) * 100.0 / 128, 1) + " %";
    case 0x0B: return QString::number(a) + " kPa";
    case 0x0C: return QString::number((a * 256 + b) / 4) + " rpm";
    case 0x0D: return QString::number(a) + " km/h";
    case 0x0E: return fmtNum(a / 2.0 - 64, 1) + " deg";
    case 0x0F: return QString::number(a - 40) + " C";
    case 0x10: return fmtNum((a * 256 + b) / 100.0, 2) + " g/s";
    case 0x11: return fmtNum(a * 100.0 / 255, 1) + " %";
    }
    return QString();
}

static void readObd(Tactrix &t, Codes &C, Ui &ui)
{
    static const Pid pids[] = { {0x03, "Fuel system status", 2}, {0x04, "Calculated load", 1},
        {0x05, "Coolant temp", 1}, {0x06, "Short term fuel trim B1", 1}, {0x07, "Long term fuel trim B1", 1},
        {0x0B, "Intake manifold pressure", 1}, {0x0C, "Engine RPM", 2}, {0x0D, "Vehicle speed", 1},
        {0x0E, "Timing advance", 1}, {0x0F, "Intake air temp", 1}, {0x10, "MAF", 2}, {0x11, "Throttle position", 1} };
    const int total = 4 + int(sizeof pids / sizeof pids[0]);
    int done = 0;
    ui.step("Reading>snapshots");
    bool can = true;
    t.startCan();
    QList<QByteArray> r = t.canRequest(QByteArray::fromHex("0100"));
    if (r.isEmpty() || quint8(r.first().at(0)) != 0x41)
    {
        can = false;
        QString why;
        if (!t.startKline9141(&why))
        {
            ui.fail("no OBD2 answer on CAN or K-line");
            C.ff << "Freeze frame: not read (no OBD2 answer on CAN; K-line: " + why + ").";
            C.note = "OBD2 not read";
            return;
        }
        r = t.klineRequest(QByteArray::fromHex("0100"));
        if (r.isEmpty())
        {
            ui.fail("no OBD2 answer on CAN or K-line");
            C.ff << "Freeze frame: not read (no OBD2 answer on CAN or K-line).";
            C.note = "OBD2 not read";
            return;
        }
    }
    C.obdBus = can ? "CAN (ISO15765, 500 kbit/s)" : "K-line (ISO9141)";
    auto ask = [&](const QByteArray &req) {
        QList<QByteArray> x = can ? t.canRequest(req) : t.klineRequest(req);
        ui.pct(++done * 100 / total);
        return x;
    };
    ui.pct(++done * 100 / total);
    auto codes = [&](const QList<QByteArray> &rep, quint8 mode) {
        QStringList out;
        for (const QByteArray &x : rep)
        {
            if (x.isEmpty() || quint8(x.at(0)) != mode) continue;
            const QByteArray d = can ? x.mid(2) : x.mid(1);   // CAN: count byte after 43 / 47
            for (int k = 0; k + 1 < d.size(); k += 2)
                if (d.at(k) || d.at(k + 1))
                    out << dtcName(quint8(d.at(k)), quint8(d.at(k + 1)));
        }
        return out;
    };
    const QStringList stored = codes(ask(QByteArray::fromHex("03")), 0x43);
    const QStringList pending = codes(ask(QByteArray::fromHex("07")), 0x47);
    C.lines << "";
    C.lines << "OBD2 codes (" + C.obdBus + ")";
    C.lines << "Stored codes (mode 03):  " + (stored.isEmpty() ? QString("none") : stored.join(" "));
    C.lines << "Pending codes (mode 07): " + (pending.isEmpty() ? QString("none") : pending.join(" "));

    C.ff << "Freeze frame (OBD2 mode 02, frame 0, " + C.obdBus + ")";
    QList<QByteArray> fr = ask(QByteArray::fromHex("020200"));
    QString cause;
    for (const QByteArray &x : fr)
        if (x.size() >= 5 && quint8(x.at(0)) == 0x42 && quint8(x.at(1)) == 0x02 && (x.at(3) || x.at(4)))
            cause = dtcName(quint8(x.at(3)), quint8(x.at(4)));
    if (cause.isEmpty())
    {
        C.ff << "  no freeze frame stored (no code has set one)";
        done = total;
        ui.pct(100);
    }
    else
    {
        C.ff << "  stored for " + cause;
        for (const Pid &p : pids)
        {
            QList<QByteArray> x = ask(QByteArray(1, 0x02) + char(p.pid) + char(0x00));
            QString val = "(not supported)";
            for (const QByteArray &y : x)
                if (y.size() >= 3 + p.len && quint8(y.at(0)) == 0x42 && quint8(y.at(1)) == p.pid)
                    val = pidText(p.pid, quint8(y.at(3)), p.len > 1 ? quint8(y.at(4)) : 0);
            C.ff << QString("  %1 %2").arg(p.name, -26).arg(val);
        }
    }
    C.obdRead = true;
    ui.ok(QString("%1 stored, %2 pending, freeze frame %3").arg(stored.size()).arg(pending.size())
          .arg(cause.isEmpty() ? "none" : cause));
}

// ================================================================ main
int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    QStringList a = app.arguments();
    QString car, port, outDir;
    bool learned = false, dtc = false, noObd = false;
    Ui ui;
    for (int i = 1; i < a.size(); i++)
    {
        const QString s = a.at(i);
        if (s == "--car" && i + 1 < a.size()) car = a.at(++i);
        else if (s == "--port" && i + 1 < a.size()) port = a.at(++i);
        else if (s == "--report" && i + 1 < a.size()) { outDir = a.at(++i); learned = dtc = true; }
        else if (s == "--learned") learned = true;
        else if (s == "--dtc") dtc = true;
        else if (s == "--no-obd") noObd = true;
        else if (s == "--progress-lines") ui.lines = true;
        else if (s == "--version") { printf("ecuReader %s\n", VERSION); return 0; }
        else { fprintf(stderr, "unknown argument: %s\n", qPrintable(s)); return 4; }
    }
    if (car.isEmpty() || (!learned && !dtc))
    {
        fprintf(stderr, "ecuReader %s (read only)\n"
                "  ecureader --car <car folder> --learned | --dtc | --report <out dir>\n"
                "  options: --port /dev/ttyACMx  --no-obd  --progress-lines\n", VERSION);
        return 4;
    }
    car = QDir(car).absolutePath();

    // logger files: the car's own (car.ini [Logger] name) first, then the others in the folder
    const QString logDir = car + "/definitions/Romraider/Logger";
    QStringList logFiles;
    QSettings ini(car + "/car.ini", QSettings::IniFormat);
    const QString own = ini.value("Logger/name").toString();
    if (!own.isEmpty() && QFile::exists(logDir + "/" + own)) logFiles << logDir + "/" + own;
    for (const QString &f : QDir(logDir).entryList(QStringList() << "logger_*.xml", QDir::Files, QDir::Name))
        if (!logFiles.contains(logDir + "/" + f)) logFiles << logDir + "/" + f;

    // ---- Tactrix
    ui.step("Connecting>Tactrix");
    if (port.isEmpty())
    {
        QString rep;
        const QStringList found = Tactrix::findTactrix(&rep);
        if (found.isEmpty())
        {
            ui.fail(rep.simplified().isEmpty() ? QString("no Tactrix found") : "no Tactrix found (" + rep.simplified() + ")");
            return 1;
        }
        port = found.first();
    }
    Tactrix t;
    QString err;
    if (!t.openPort(port, &err)) { ui.fail(err); return 1; }
    ui.ok(port + (t.vbatt() > 0 ? QString("  %1 V").arg(t.vbatt(), 0, 'f', 2) : QString()));

    // ---- ECU
    ui.step("Connecting>ECU");
    t.startSsm();
    ui.pct(30);
    const QString ecuId = t.ecuId();
    if (ecuId.isEmpty()) { ui.fail("ECU not answering: key ON? FastECU closed?"); return 2; }
    ui.ok(ecuId);

    LoggerDefs defs;
    defs.load(logFiles, ecuId);
    RomInfo rom;
    rom.load(car, ecuId);

    Learned L;
    Codes C;
    if (learned) L = readLearned(t, defs, rom, ui);
    if (dtc)
    {
        readSsmCodes(t, defs, C, ui);
        if (!noObd) readObd(t, C, ui);
    }
    t.closePort();

    const QString now = QDateTime::currentDateTime().toString("yyyy-MM-dd HH:mm:ss");
    QStringList report;
    report << "ECU report  " + now << "";
    report << "ECU ID        " + ecuId;
    report << "ROM ID        " + (rom.romId.isEmpty() ? QString("(no ROM definition found)")
                                                      : rom.romId + "  (in " + rom.binFile + ": " + rom.binWhy + ")");
    report << "Tactrix       " + port + (t.vbatt() > 0 ? QString(", battery %1 V").arg(t.vbatt(), 0, 'f', 2) : QString());
    report << "ecuReader     " + QString(VERSION);
    report << "Logger files  " + defs.loaded.join(", ");
    for (const QString &p : defs.problems) report << "  problem: " + p;
    if (!rom.problem.isEmpty()) report << "ROM problem   " + rom.problem;
    report << "";
    // FastECU's flash record: what is on the car, and since when it learns (a flash and a ROM read
    // both reset the learned values)
    {
        const QList<FlashRecordLine> rec = readFlashRecord(car);
        if (rec.isEmpty())
            report << "Flash record  none yet (flash_history.txt: FastECU writes it at every flash and ROM read)";
        else
        {
            int lastFlash = -1;
            for (int i = rec.size() - 1; i >= 0 && lastFlash < 0; i--)
                if (rec.at(i).what == "flash" && rec.at(i).result == "ok")
                    lastFlash = i;
            if (lastFlash >= 0)
            {
                const FlashRecordLine &f = rec.at(lastFlash);
                QString check;
                QFile rf(car + "/roms/" + f.file);
                if (!f.md5.isEmpty() && f.md5 != "-" && rf.open(QIODevice::ReadOnly))
                {
                    const QString now = QString(QCryptographicHash::hash(rf.readAll(), QCryptographicHash::Md5).toHex());
                    check = now == f.md5 ? "  (the file in roms/ is the same bytes)"
                                         : "  (the file in roms/ is NOT the same bytes as flashed: checksums fixed, or edited since)";
                }
                else if (!QFileInfo::exists(car + "/roms/" + f.file))
                    check = "  (not in roms/)";
                report << "Last flash    " + f.date + "  " + f.file + check;
                if (!f.ecuId.isEmpty() && f.ecuId != "?" && f.ecuId != ecuId)
                    report << "              flashed to ECU " + f.ecuId + ", this ECU is " + ecuId + ": a different ECU!";
            }
            else
                report << "Last flash    none in the record";
            const FlashRecordLine &last = rec.last();
            report << "Learning reset by the " + QString(last.what == "flash" ? "flash" : "ROM read") + " of " + last.date
                      + (last.result == "ok" ? QString() : " (" + last.result + ")");
            report << "Flash record  (newest last)";
            for (int i = qMax(0, rec.size() - 5); i < rec.size(); i++)
                report << "  " + rec.at(i).date + "  " + rec.at(i).what + "  " + rec.at(i).result + "  " + rec.at(i).file;
        }
    }
    report << "";
    if (learned)
    {
        report << QString("Warm runs since the last learning reset: %1")
                  .arg(L.warmRuns >= 0 ? QString::number(L.warmRuns) : QString("not known"));
        if (L.coolantC > -999) report << QString("Coolant at the read: %1 C").arg(L.coolantC);
        if (L.iam >= 0 && L.iam < 0.99) report << QString("IAM %1: learning was reset recently or knock lowered it.").arg(fmtNum(L.iam, 4));
    }
    QStringList notRead;
    if (learned && !L.read) notRead << "  learned values: " + L.note;
    if (dtc && !C.ssmRead) notRead << "  Subaru codes (SSM)";
    if (dtc && !noObd && !C.obdRead) notRead << "  OBD2 codes and freeze frame";
    const bool partial = !notRead.isEmpty();
    report << "";
    report << "Not read:";
    report << (partial ? notRead : QStringList() << "  nothing, all parts read");

    if (!outDir.isEmpty())
    {
        ui.step("Building>ECU report");
        QDir().mkpath(outDir);
        int n = 0, files = 0;
        auto put = [&](const QString &name, const QStringList &lines) {
            if (lines.isEmpty()) return;
            files++;
            if (writeText(outDir + "/" + name, lines)) n++;
        };
        put("report.txt", report);
        put("learned.txt", L.lines);
        put("learned.csv", L.csv);
        put("dtc.txt", C.lines);
        put("freeze_frame.txt", C.ff);
        if (!L.raw.isEmpty())
        {
            files++;
            QFile f(outDir + "/learned_raw.bin");
            if (f.open(QIODevice::WriteOnly)) { f.write(L.raw); f.close(); n++; }
            files++;
            if (writeText(outDir + "/learned_raw.txt", QStringList()
                          << QString("learned_raw.bin starts at SSM address 0x%1, %2 bytes")
                             .arg(L.rawStart, 6, 16, QChar('0')).arg(L.raw.size())))
                n++;
        }
        ui.pct(100);
        if (n == files) ui.ok(QString("%1 files in %2").arg(n).arg(outDir));
        else ui.fail(QString("%1 of %2 files written").arg(n).arg(files));
    }

    ui.text("");
    if (learned) for (const QString &l : L.lines) ui.text(l);
    if (learned && dtc) ui.text("");
    if (dtc) { for (const QString &l : C.lines) ui.text(l); ui.text(""); for (const QString &l : C.ff) ui.text(l); }
    return partial ? 3 : 0;
}
