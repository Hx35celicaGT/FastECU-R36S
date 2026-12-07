// rh_engine.cpp - see rh_engine.h
//
// Files in the run folder (<files>/ramtest/runs/<setup_id>/):
//   state.json            which steps are done, ECU ID, hidden areas, the fill (for the clear check)
//   run.log               everything shown on screen, with times
//   probe.json            what reads back / what the ECU hides
//   sessions/*.json       sweeps (same format as ram_sniffer.py sessions)
//   fills/*_backup_*.bin  what was in each zone before the fill
//   checks/*_check.csv/.txt, markers.json   the fill check (which byte, when, which phase)
//   clear.txt             the clear check after the key cycle
//   results.txt           the summary Victor reads
#include "rh_engine.h"
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QTextStream>
#include <QThread>
#include <QHash>
#include <QSet>
#include <functional>

static const char *VERSION = "1.0";

RhEngine::RhEngine(const RhSetup &s, const QString &dir, const QString &p, bool simulate)
    : runDir(dir), setup(s), portName(p), sim(simulate)
{
}

QString RhEngine::stamp() const { return QDateTime::currentDateTime().toString("yyyyMMdd-hhmmss"); }

void RhEngine::say(const QString &line)
{
    QFile f(runDir + "/run.log");
    if (f.open(QIODevice::Append | QIODevice::Text))
        QTextStream(&f) << QDateTime::currentDateTime().toString("yyyy-MM-dd hh:mm:ss") << "  " << line << "\n";
    emit log(line);
}

// ---------------------------------------------------------------- link
bool RhEngine::openPort(QString *err)
{
    closePort();
    if (sim)
        port = new SimPort(runDir + "/sim_ram.bin");
    else
    {
        QString dev = portName;
        if (dev.isEmpty() || dev == "auto")
        {
            QString rep;
            QStringList t = TactrixPort::findTactrix(&rep);
            if (t.isEmpty())
            {
                *err = "No Tactrix found. Is the cable plugged into the R36S? Data Transfer OFF? FastECU closed?\n" + rep.trimmed();
                return false;
            }
            dev = t.first();
        }
        port = new TactrixPort(dev);
    }
    say("Connecting through " + port->name());
    if (!port->open(err))
    {
        closePort();
        return false;
    }
    double v = port->vbatt();
    if (v >= 0)
        say(QString("OBD battery voltage %1 V%2").arg(v, 0, 'f', 2).arg(v < 11 ? "  <- low: key ON? cable seated?" : ""));
    ecu = port->ecuId();
    if (ecu.isEmpty())
    {
        *err = "No reply from the ECU. Key ON? Cable seated?\n" + port->lastDiag();
        closePort();
        return false;
    }
    say("ECU ID " + ecu);
    if (!setup.ecuIds.contains(ecu))
    {
        *err = "Wrong ECU: this car's ECU ID is " + ecu + ", the setup is for " + setup.ecuIds.join(", ")
               + ". Nothing was done. Ask for a setup made for this car.";
        closePort();
        return false;
    }
    return true;
}

void RhEngine::closePort()
{
    if (port)
    {
        port->close();
        delete port;
        port = nullptr;
    }
}

bool RhEngine::hidden(RhState &st, quint32 s, quint32 e) const
{
    for (const QJsonValue &v : st.o.value("hidden").toArray())
    {
        QJsonArray r = v.toArray();
        quint32 hs = quint32(r.at(0).toDouble()), he = quint32(r.at(1).toDouble());
        if (s <= he && hs <= e)
            return true;
    }
    return false;
}

QList<QPair<quint32, quint32> > RhEngine::readableRanges(RhState &st) const
{
    QList<QPair<quint32, quint32> > out;
    quint32 a = setup.ramStart;
    while (a <= setup.ramEnd)
    {
        quint32 b = a;
        bool h = hidden(st, a, a);
        while (b < setup.ramEnd && hidden(st, b + 1, b + 1) == h)
            b++;
        if (!h)
            out << qMakePair(a, b);
        a = b + 1;
    }
    return out;
}

// ---------------------------------------------------------------- steps
void RhEngine::runStep(int idx)
{
    stopFlag = false;
    marks = 0;
    QDir().mkpath(runDir);
    RhState st;
    st.load(statePath());
    if (idx < 0 || idx >= setup.plan.size())
    {
        emit finished(false, "No such step");
        return;
    }
    const RhStep s = setup.plan.at(idx);
    say(QString("---- step %1: %2 %3").arg(idx + 1).arg(s.step, s.label));
    bool ok = false;
    QString summary, err;
    if (s.step == "check_ecu")
    {
        ok = doCheckEcu(&summary);
        if (ok)
        {
            if (!st.o.value("ecu_id").toString().isEmpty() && st.o.value("ecu_id").toString() != ecu)
                say("Note: earlier steps of this run were done on ECU " + st.o.value("ecu_id").toString());
            st.o["ecu_id"] = ecu;
        }
    }
    else if (s.step == "probe" || s.step == "sweep" || s.step == "fill_check" || s.step == "clear_check")
    {
        if (!openPort(&err))
        {
            say(err);
            emit finished(false, err);
            return;
        }
        st.o["ecu_id"] = ecu;
        if (s.step == "probe") ok = doProbe(st, &summary);
        else if (s.step == "sweep") ok = doSweep(st, s, &summary);
        else if (s.step == "fill_check") ok = doFillCheck(st, s, &summary);
        else ok = doClearCheck(st, &summary);
        closePort();
    }
    else
    {
        // key_cycle / finish: nothing to read; the simulated ECU "boots" (clears normal RAM)
        if (sim)
            SimPort::boot(runDir + "/sim_ram.bin");
        ok = true;
        summary = "OK";
    }
    if (ok)
        st.setStep(idx, "done");
    st.o["setup_id"] = setup.setupId;
    st.o["tool_version"] = VERSION;
    st.save();
    say(summary);
    emit finished(ok, summary);
}

bool RhEngine::doCheckEcu(QString *summary)
{
    QString err;
    if (!openPort(&err))
    {
        *summary = err;
        return false;
    }
    closePort();
    *summary = "Right ECU (" + ecu + ").";
    return true;
}

// Which RAM reads back: one 16-byte read every 512 bytes; a 4 KB page where every read failed or
// was all FF is "hidden" (the 2007 Forester returns FF for 0xFFFF0000-0xFFFF1FFF). Hidden pages are
// left out of sweeps and fills: they can't be checked from outside.
bool RhEngine::doProbe(RhState &st, QString *summary)
{
    const quint32 page = 0x1000;
    QJsonArray hiddenArr, pages;
    quint32 first = setup.ramStart & ~(page - 1);
    int total = int((setup.ramEnd - first) / page) + 1, n = 0;
    quint32 hs = 0, he = 0;
    bool open = false;
    for (quint32 p = first; p <= setup.ramEnd; p += page, n++)
    {
        if (stopFlag) { *summary = "Stopped."; return false; }
        int ffOrFail = 0, reads = 0;
        for (quint32 a = qMax(p, setup.ramStart); a < p + page && a <= setup.ramEnd; a += 512)
        {
            QByteArray r;
            reads++;
            port->requests++;
            int len = int(qMin<quint32>(16, setup.ramEnd - a + 1));
            if (!port->readBlock(a, len, &r) && !port->readBlock(a, len, &r))
            {
                ffOrFail++;
                continue;
            }
            if (r.count(char(0xFF)) == r.size())
                ffOrFail++;
        }
        bool hid = reads > 0 && ffOrFail == reads;
        QJsonObject po;
        po["page"] = rhHex(p);
        po["hidden"] = hid;
        pages.append(po);
        if (hid)
        {
            if (!open) { hs = qMax(p, setup.ramStart); open = true; }
            he = qMin(p + page - 1, setup.ramEnd);
        }
        if ((!hid || p + page > setup.ramEnd) && open)
        {
            QJsonArray r; r << double(hs) << double(he);
            hiddenArr.append(r);
            say(QString("Hidden from SSM reads: %1-%2 (reads back as FF)").arg(rhHex(hs), rhHex(he)));
            open = false;
        }
        emit progress(n * 1000 / total, QString("Page %1 of %2").arg(n + 1).arg(total));
    }
    st.o["hidden"] = hiddenArr;
    QJsonObject pr;
    pr["time"] = QDateTime::currentDateTime().toString("yyyy-MM-dd hh:mm:ss");
    pr["ecu_id"] = ecu;
    pr["pages"] = pages;
    pr["hidden"] = hiddenArr;
    rhWriteFile(runDir + "/probe.json", QJsonDocument(pr).toJson(QJsonDocument::Indented));
    int skipped = 0;
    for (const RhZone &z : setup.fillZones())
        if (hidden(st, z.start, z.end)) skipped++;
    *summary = hiddenArr.isEmpty() ? QString("All RAM reads back.")
                                   : QString("%1 hidden area(s) left out.%2").arg(hiddenArr.size())
                                         .arg(skipped ? QString(" %1 fill zone(s) are in them and can't be tested.").arg(skipped) : QString());
    return true;
}

bool RhEngine::doSweep(RhState &st, const RhStep &s, QString *summary)
{
    struct R { quint32 start; int n; QByteArray first, last, mn, mx, seen; QVector<quint16> chg; bool got = false; };
    QList<R> rs;
    int total = 0;
    for (const QPair<quint32, quint32> &p : readableRanges(st))
    {
        R r;
        r.start = p.first;
        r.n = int(p.second - p.first + 1);
        r.first = QByteArray(r.n, '\0'); r.last = r.first; r.mx = r.first; r.seen = r.first;
        r.mn = QByteArray(r.n, char(0xFF));
        r.chg = QVector<quint16>(r.n, 0);
        rs << r;
        total += r.n;
    }
    if (rs.isEmpty()) { *summary = "Nothing readable."; return false; }
    say(QString("Reading %1 bytes in %2 range(s), %3").arg(total).arg(rs.size())
            .arg(s.passes ? QString("%1 passes").arg(s.passes) : QString("%1 s").arg(s.secs)));
    QElapsedTimer t;
    t.start();
    qint64 t0 = QDateTime::currentMSecsSinceEpoch();
    int passes = 0;
    std::function<bool()> stop = [this]() { return bool(stopFlag); };
    while (!stopFlag)
    {
        int done = 0;
        for (R &r : rs)
        {
            QByteArray data, ok;
            // read in chunks so progress and B (stop) work during long ranges
            for (int off = 0; off < r.n && !stopFlag; off += 1024)
            {
                int len = qMin(1024, r.n - off);
                port->read(r.start + off, len, setup.readBlock, &data, &ok, stop);
                for (int i = 0; i < len && i < ok.size(); i++)
                {
                    if (!ok.at(i)) continue;
                    int k = off + i;
                    char v = data.at(i);
                    if (!r.seen.at(k)) { r.seen[k] = 1; r.first[k] = v; }
                    else if (v != r.last.at(k) && r.chg[k] < 65535) r.chg[k]++;
                    r.last[k] = v;
                    if (quint8(v) < quint8(r.mn.at(k))) r.mn[k] = v;
                    if (quint8(v) > quint8(r.mx.at(k))) r.mx[k] = v;
                }
                done += len;
                int pm = s.passes ? int((passes * 1000LL + done * 1000LL / total) / s.passes)
                                  : int(qMin<qint64>(1000, t.elapsed() / qMax(1, s.secs)));
                emit progress(qMin(pm, 1000), QString("Pass %1%2, %3 s").arg(passes + 1)
                                                  .arg(s.passes ? QString(" of %1").arg(s.passes) : QString())
                                                  .arg(t.elapsed() / 1000));
            }
        }
        if (stopFlag && passes == 0) break;
        passes++;
        int busy = 0;
        for (const R &r : rs) for (quint16 c : r.chg) if (c) busy++;
        say(QString("pass %1  elapsed %2 s  bytes changed so far %3  failed reads %4")
                .arg(passes).arg(t.elapsed() / 1000).arg(busy).arg(port->failures));
        if (s.passes && passes >= s.passes) break;
        if (s.secs && t.elapsed() >= s.secs * 1000LL) break;
    }
    if (passes == 0) { *summary = "Stopped before one full pass: nothing saved."; return false; }
    // same layout as ram_sniffer.py sessions (it can make its report from them too)
    QJsonObject sess;
    sess["tool"] = "ram_sniffer"; sess["version"] = QString("rh-") + VERSION; sess["kind"] = "sweep";
    sess["label"] = s.label; sess["ecu_id"] = ecu; sess["method"] = "a0";
    sess["started"] = QDateTime::fromMSecsSinceEpoch(t0).toString("yyyy-MM-dd hh:mm:ss");
    sess["seconds"] = double(t.elapsed()) / 1000.0; sess["passes"] = passes; sess["block"] = setup.readBlock;
    QJsonArray ranges;
    for (const R &r : rs)
    {
        QJsonObject o;
        o["start"] = double(r.start); o["n"] = r.n;
        o["first"] = QString::fromLatin1(r.first.toHex()); o["last"] = QString::fromLatin1(r.last.toHex());
        o["min"] = QString::fromLatin1(r.mn.toHex()); o["max"] = QString::fromLatin1(r.mx.toHex());
        o["seen"] = QString::fromLatin1(r.seen.toHex());
        QJsonArray c; for (quint16 x : r.chg) c.append(int(x));
        o["changes"] = c;
        ranges.append(o);
    }
    sess["ranges"] = ranges;
    const QString path = runDir + "/sessions/" + stamp() + "_" + (s.label.isEmpty() ? QString("sweep") : s.label) + ".json";
    rhWriteFile(path, QJsonDocument(sess).toJson(QJsonDocument::Compact));
    int busy = 0;
    for (const R &r : rs) for (quint16 c : r.chg) if (c) busy++;
    *summary = QString("%1 pass(es) in %2 s. %3 bytes changed while reading.%4").arg(passes).arg(t.elapsed() / 1000)
                   .arg(busy).arg(stopFlag ? " (stopped early, what was read is saved)" : "");
    return true;
}

bool RhEngine::doFillCheck(RhState &st, const RhStep &s, QString *summary)
{
    QJsonObject fill = st.o.value("fill").toObject();
    if (fill.value("active").toBool())
    {
        *summary = "A fill is still in the ECU from before: do the key OFF + clear check first.";
        return false;
    }
    const QByteArray pat1 = QByteArray::fromHex(s.pattern.toLatin1());
    auto patternFor = [&](int n) { QByteArray p; while (p.size() < n) p += pat1; return p.left(n); };

    // 1. backups of every zone first; a zone that can't be read whole is left out
    struct Z { RhZone z; QByteArray backup, pat; QString file; int bad = 0; QVector<int> hitPass; QVector<double> hitSec; QByteArray hitVal; QVector<int> hitPhase; };
    QList<Z> zs;
    for (const RhZone &z : setup.fillZones())
    {
        if (hidden(st, z.start, z.end)) { say(z.name + ": in an area the ECU hides from reads: not tested"); continue; }
        QByteArray data, ok;
        port->read(z.start, z.size(), setup.readBlock, &data, &ok);
        if (ok.count('\0'))
        {
            say(z.name + ": could not read all of it for the backup: left out (nothing written there)");
            continue;
        }
        Z x; x.z = z; x.backup = data; x.pat = patternFor(z.size());
        x.file = runDir + "/fills/" + stamp() + "_backup_" + z.name + "_" + rhHex(z.start) + ".bin";
        if (!rhWriteFile(x.file, data)) { *summary = "Can't save the backup on the card: nothing written."; return false; }
        zs << x;
    }
    if (zs.isEmpty()) { *summary = "No zone could be filled."; return false; }

    // 2. the state says "a fill is in the ECU" BEFORE writing, so a crash still leads to the clear check
    QJsonArray zarr;
    for (const Z &x : zs)
    {
        QJsonObject o; o["name"] = x.z.name; o["start"] = rhHex(x.z.start); o["end"] = rhHex(x.z.end);
        o["backup"] = QFileInfo(x.file).fileName();
        zarr.append(o);
    }
    fill = QJsonObject();
    fill["active"] = true; fill["pattern"] = s.pattern; fill["zones"] = zarr;
    fill["time"] = QDateTime::currentDateTime().toString("yyyy-MM-dd hh:mm:ss");
    st.o["fill"] = fill;
    st.save();

    // 3. write + read back
    int bytes = 0;
    for (Z &x : zs)
    {
        int failed = 0;
        for (int off = 0; off < x.z.size(); off += setup.writeBlock)
        {
            QByteArray chunk = x.pat.mid(off, setup.writeBlock);
            if (!port->writeBlock(x.z.start + off, chunk) && !port->writeBlock(x.z.start + off, chunk))
                failed++;
        }
        QByteArray back, ok;
        port->read(x.z.start, x.z.size(), setup.readBlock, &back, &ok);
        for (int i = 0; i < x.z.size(); i++)
            if (!ok.at(i) || back.at(i) != x.pat.at(i)) x.bad++;
        bytes += x.z.size();
        say(QString("%1 %2-%3 %4 bytes: %5").arg(x.z.name, rhHex(x.z.start), rhHex(x.z.end)).arg(x.z.size())
                .arg(failed || x.bad ? QString("%1 write blocks failed, %2 bytes don't read back (ECU rewrote them within ~1 s: in use)").arg(failed).arg(x.bad)
                                     : QString("written and read back OK")));
        x.hitPass = QVector<int>(x.z.size(), 0);
        x.hitSec = QVector<double>(x.z.size(), 0);
        x.hitVal = QByteArray(x.z.size(), '\0');
        x.hitPhase = QVector<int>(x.z.size(), -1);
    }
    say(QString("Filled %1 bytes with %2. Checking now.").arg(bytes).arg(s.pattern));

    // 4. check until B (stop) or max time; Y moves to the next phase
    QJsonArray markers;
    int curPhase = 0;
    emit phase(s.phases.value(0), s.phases.value(1));
    QJsonObject m0; m0["phase"] = s.phases.value(0); m0["sec"] = 0; markers.append(m0);
    QElapsedTimer t;
    t.start();
    int passes = 0, hits = 0;
    while (!stopFlag && t.elapsed() < s.maxSecs * 1000LL)
    {
        for (Z &x : zs)
        {
            if (stopFlag) break;
            int want = qMin(int(marks), s.phases.size() - 1);
            while (curPhase < want)
            {
                curPhase++;
                QJsonObject m; m["phase"] = s.phases.at(curPhase); m["sec"] = double(t.elapsed()) / 1000.0;
                markers.append(m);
                say(QString("Phase: %1 (at %2 s)").arg(s.phases.at(curPhase)).arg(t.elapsed() / 1000));
                emit phase(s.phases.at(curPhase), s.phases.value(curPhase + 1));
            }
            QByteArray data, ok;
            port->read(x.z.start, x.z.size(), setup.readBlock, &data, &ok);
            for (int i = 0; i < x.z.size(); i++)
                if (ok.at(i) && data.at(i) != x.pat.at(i) && !x.hitPass[i])
                {
                    x.hitPass[i] = passes + 1; x.hitSec[i] = double(t.elapsed()) / 1000.0;
                    x.hitVal[i] = data.at(i); x.hitPhase[i] = curPhase;
                    hits++;
                }
        }
        passes++;
        emit progress(int(qMin<qint64>(999, t.elapsed() / (s.maxSecs))), QString("Pass %1, %2 s, phase %3, bytes overwritten %4")
                                                    .arg(passes).arg(t.elapsed() / 1000).arg(s.phases.value(curPhase)).arg(hits));
        if (passes % 5 == 1)
            say(QString("pass %1  %2 s  phase %3  bytes overwritten %4").arg(passes).arg(t.elapsed() / 1000)
                    .arg(s.phases.value(curPhase)).arg(hits));
    }

    // 5. save: csv per byte hit, txt per zone, markers
    const QString base = runDir + "/checks/" + stamp() + "_check";
    QByteArray csv = "address,zone,seconds,pass,phase,new_value\n";
    QStringList txt;
    txt << QString("RAM Hole Tool %1 fill check  ECU %2  setup %3  %4 passes  %5 s  pattern %6")
               .arg(VERSION, ecu, setup.setupId).arg(passes).arg(t.elapsed() / 1000).arg(s.pattern) << "";
    QJsonArray zres;
    for (const Z &x : zs)
    {
        int nb = 0;
        QVector<int> byPhase(s.phases.size(), 0);
        for (int i = 0; i < x.z.size(); i++)
            if (x.hitPass[i])
            {
                nb++;
                byPhase[qMax(0, x.hitPhase[i])]++;
                csv += QString("%1,%2,%3,%4,%5,%6\n").arg(rhHex(x.z.start + i), x.z.name).arg(x.hitSec[i], 0, 'f', 1)
                           .arg(x.hitPass[i]).arg(s.phases.value(x.hitPhase[i])).arg(quint8(x.hitVal[i]), 2, 16, QChar('0')).toUpper().toLatin1();
            }
        QStringList ph;
        for (int p = 0; p < byPhase.size(); p++) if (byPhase[p]) ph << QString("%1 in %2").arg(byPhase[p]).arg(s.phases.at(p));
        txt << QString("%1 %2-%3 %4 bytes  overwritten %5%6%7").arg(x.z.name, rhHex(x.z.start), rhHex(x.z.end))
                   .arg(x.z.size()).arg(nb).arg(ph.isEmpty() ? QString() : "  (" + ph.join(", ") + ")")
                   .arg(x.bad ? QString("  readback bad %1").arg(x.bad) : QString());
        QJsonObject o; o["name"] = x.z.name; o["overwritten"] = nb; o["readback_bad"] = x.bad;
        QJsonObject bp; for (int p = 0; p < byPhase.size(); p++) bp[s.phases.at(p)] = byPhase[p];
        o["by_phase"] = bp;
        zres.append(o);
    }
    QStringList seen;
    for (const QJsonValue &v : markers) seen << v.toObject().value("phase").toString();
    txt << "" << "Phases reached: " + seen.join(", ");
    rhWriteFile(base + ".csv", csv);
    rhWriteFile(base + ".txt", txt.join("\n").toUtf8() + "\n");
    QJsonObject mk; mk["markers"] = markers; mk["seconds"] = double(t.elapsed()) / 1000.0; mk["passes"] = passes;
    rhWriteFile(runDir + "/checks/markers.json", QJsonDocument(mk).toJson(QJsonDocument::Indented));
    fill["check"] = zres;
    fill["phases_reached"] = QJsonArray::fromStringList(seen);
    fill["check_seconds"] = double(t.elapsed()) / 1000.0;
    st.o["fill"] = fill;
    *summary = QString("Checked %1 passes over %2 min, phases %3. Bytes overwritten: %4. "
                       "Now key OFF for 10 s, then the clear check.")
                   .arg(passes).arg(t.elapsed() / 60000).arg(seen.join(" > ")).arg(hits);
    return true;
}

bool RhEngine::doClearCheck(RhState &st, QString *summary)
{
    QJsonObject fill = st.o.value("fill").toObject();
    if (!fill.value("active").toBool())
    {
        *summary = "No fill in the ECU: nothing to check.";
        return true;
    }
    const QByteArray pat1 = QByteArray::fromHex(fill.value("pattern").toString("A5").toLatin1());
    QStringList txt, short_;
    txt << "Clear check  " + QDateTime::currentDateTime().toString("yyyy-MM-dd hh:mm:ss") + "  ECU " + ecu << "";
    QJsonArray res = fill.value("check").toArray(), out;
    QJsonArray zones = fill.value("zones").toArray();
    bool allOk = true;
    for (int zi = 0; zi < zones.size(); zi++)
    {
        QJsonObject z = zones.at(zi).toObject();
        quint32 a = 0, e = 0;
        rhParseAddr(z.value("start").toString(), &a);
        rhParseAddr(z.value("end").toString(), &e);
        int n = int(e - a + 1);
        QByteArray pat; while (pat.size() < n) pat += pat1; pat = pat.left(n);
        QByteArray data, ok;
        port->read(a, n, setup.readBlock, &data, &ok);
        int same = 0, read = 0;
        for (int i = 0; i < n; i++) if (ok.at(i)) { read++; if (data.at(i) == pat.at(i)) same++; }
        QString verdict;
        if (read < n / 2)
        {
            verdict = "could not read it (still marked for a clear check)";
            allOk = false;
        }
        else if (same * 2 > read)
        {
            // pattern survived the key cycle: not cleared at boot -> put the backup back
            QByteArray bk = rhReadFile(runDir + "/fills/" + z.value("backup").toString());
            bool put = bk.size() == n;
            for (int off = 0; put && off < n; off += setup.writeBlock)
                if (!port->writeBlock(a + off, bk.mid(off, setup.writeBlock)) && !port->writeBlock(a + off, bk.mid(off, setup.writeBlock)))
                    put = false;
            QByteArray back, ok2;
            if (put) { port->read(a, n, setup.readBlock, &back, &ok2); put = back == bk; }
            verdict = QString("NOT CLEARED AT BOOT (%1 of %2 bytes still the pattern): keep-alive RAM? %3")
                          .arg(same).arg(n).arg(put ? "Backup put back and checked." : "Putting the backup back FAILED: tell Victor.");
            if (!put) allOk = false;
            short_ << z.value("name").toString() + " not cleared";
        }
        else
            verdict = QString("cleared at boot (%1 of %2 bytes still the pattern)").arg(same).arg(n);
        txt << QString("%1 %2-%3: %4").arg(z.value("name").toString(), rhHex(a), rhHex(e), verdict);
        QJsonObject o; o["name"] = z.value("name"); o["still_pattern"] = same; o["read"] = read; o["verdict"] = verdict;
        out.append(o);
        emit progress((zi + 1) * 1000 / zones.size(), z.value("name").toString());
    }
    rhWriteFile(runDir + "/clear.txt", txt.join("\n").toUtf8() + "\n");
    fill["clear"] = out;
    if (allOk) fill["active"] = false;
    st.o["fill"] = fill;
    *summary = allOk ? (short_.isEmpty() ? QString("All filled zones were cleared by the key cycle. The ECU is back to normal.")
                                         : "Done. " + short_.join(", ") + ": original bytes put back.")
                     : QString("Some zones could not be checked or put back: key OFF 10 s and run the clear check again.");
    return allOk;
}

// ---------------------------------------------------------------- results
void RhEngine::makeResults()
{
    RhState st;
    st.load(statePath());
    QStringList r;
    const QString now = QDateTime::currentDateTime().toString("yyyy-MM-dd hh:mm");
    r << QString("RAM Hole Tool %1 results  %2").arg(VERSION, now)
      << QString("Setup %1  ROM %2  ECU %3").arg(setup.setupId, setup.romId, st.o.value("ecu_id").toString("(not checked)")) << "";
    if (sim)
        r << "*** SIMULATED ECU: practice run, NOT from a car. Don't use these numbers. ***" << "";
    r << "Steps";
    for (const RhStep &s : setup.plan)
        r << QString("  %1. %2 %3: %4").arg(s.index + 1).arg(s.step, s.label, st.stepStatus(s.index).isEmpty() ? QString("not done") : st.stepStatus(s.index));
    QStringList hid;
    for (const QJsonValue &v : st.o.value("hidden").toArray())
        hid << rhHex(quint32(v.toArray().at(0).toDouble())) + "-" + rhHex(quint32(v.toArray().at(1).toDouble()));
    r << "" << "Hidden from SSM reads (can't be tested): " + (hid.isEmpty() ? QString("none") : hid.join(", ")) << "";

    // sweep verdict per byte: BUSY (changed while read), SET-AT-START (differs between sweeps), STATIC
    QHash<quint32, QPair<int, QSet<int> > > by;   // addr -> (changes, first values)
    QStringList labels;
    for (const QString &f : QDir(runDir + "/sessions").entryList(QStringList() << "*.json", QDir::Files, QDir::Name))
    {
        QJsonObject s = QJsonDocument::fromJson(rhReadFile(runDir + "/sessions/" + f)).object();
        labels << s.value("label").toString();
        for (const QJsonValue &rv : s.value("ranges").toArray())
        {
            QJsonObject ro = rv.toObject();
            quint32 st0 = quint32(ro.value("start").toDouble());
            QByteArray first = QByteArray::fromHex(ro.value("first").toString().toLatin1());
            QByteArray seen = QByteArray::fromHex(ro.value("seen").toString().toLatin1());
            QJsonArray chg = ro.value("changes").toArray();
            for (int i = 0; i < first.size(); i++)
                if (seen.at(i))
                {
                    QPair<int, QSet<int> > &e = by[st0 + i];
                    e.first += chg.at(i).toInt();
                    e.second.insert(quint8(first.at(i)));
                }
        }
    }
    QHash<QString, QJsonObject> check, clear;
    QJsonObject fill = st.o.value("fill").toObject();
    for (const QJsonValue &v : fill.value("check").toArray()) check[v.toObject().value("name").toString()] = v.toObject();
    for (const QJsonValue &v : fill.value("clear").toArray()) clear[v.toObject().value("name").toString()] = v.toObject();
    QStringList phasesReached;
    for (const QJsonValue &v : fill.value("phases_reached").toArray()) phasesReached << v.toString();

    r << QString("Sweeps: %1").arg(labels.isEmpty() ? QString("none") : labels.join(", "));
    r << QString("Fill check: %1").arg(check.isEmpty() ? QString("not done") : "phases " + phasesReached.join(" > ")
                                        + QString(", %1 min").arg(int(fill.value("check_seconds").toDouble() / 60)));
    r << "" << "Zones (verdict first)";
    int free_ = 0;
    for (const RhZone &z : setup.zones)
    {
        if (z.role != "candidate") continue;
        int busy = 0, setAt = 0, stat = 0, unread = 0;
        for (quint32 a = z.start; a <= z.end; a++)
        {
            if (!by.contains(a)) { unread++; continue; }
            const QPair<int, QSet<int> > &e = by[a];
            if (e.first) busy++; else if (e.second.size() > 1) setAt++; else stat++;
        }
        QString sweep = labels.isEmpty() ? QString("no sweep") : QString("sweep: %1 busy, %2 set at start, %3 steady%4")
                            .arg(busy).arg(setAt).arg(stat).arg(unread ? QString(", %1 not read").arg(unread) : QString());
        QString verdict;
        bool hid = hidden(st, z.start, z.end);
        if (hid)
            verdict = "NOT TESTED (ECU hides it from reads)";
        else if (z.fill && check.contains(z.name))
        {
            QJsonObject c = check[z.name];
            int ow = c.value("overwritten").toInt() + c.value("readback_bad").toInt();
            QString cl = clear.contains(z.name) ? clear[z.name].value("verdict").toString() : QString("clear check not done");
            if (ow)
            {
                QStringList ph;
                QJsonObject bp = c.value("by_phase").toObject();
                for (const QString &k : bp.keys()) if (bp.value(k).toInt()) ph << QString("%1 in %2").arg(bp.value(k).toInt()).arg(k);
                verdict = QString("IN USE: %1 bytes overwritten (%2)").arg(ow).arg(ph.join(", ").isEmpty() ? QString("right after the fill") : ph.join(", "));
            }
            else if (cl.startsWith("NOT CLEARED"))
                verdict = "NOT CLEARED AT BOOT (keep-alive RAM?)";
            else if (busy || setAt)
                verdict = "IN USE (sweep saw it change)";
            else
            {
                verdict = QString("FREE: pattern survived %1").arg(phasesReached.join(", "));
                if (!phasesReached.contains("drive")) verdict += " (no drive phase yet)";
                free_++;
            }
            sweep += "; " + cl;
        }
        else if (busy || setAt)
            verdict = "IN USE (sweep saw it change)";
        else if (labels.isEmpty())
            verdict = z.fill ? "NOT TESTED YET" : "not tested (not filled)";
        else
            verdict = z.fill ? "looks unused (read only; fill check not done)" : "looks unused (read only, not filled)";
        r << QString("  %1 %2-%3 %4 B  [%5]  %6").arg(z.name, -9).arg(rhHex(z.start), rhHex(z.end)).arg(z.size(), 5)
                 .arg(z.confidence, verdict);
        r << "      " + sweep;
    }
    r << "" << QString("%1 zone(s) FREE.").arg(free_);
    if (fill.value("active").toBool())
        r << "" << "WARNING: the test pattern may still be in the ECU (clear check not done). Key OFF 10 s.";
    const QByteArray resultsTxt = r.join("\n").toUtf8() + "\n";
    rhWriteFile(runDir + "/results.txt", resultsTxt);

    // zip of the whole run folder (without the simulated ECU image)
    QList<QPair<QString, QByteArray> > entries;
    const QString top = "RAMRESULT_" + setup.setupId;
    entries << qMakePair(top + "/setup.json", rhReadFile(setup.dir + "/setup.json"));
    QDir d(runDir);
    QStringList files;
    std::function<void(const QString &)> walk = [&](const QString &sub) {
        QDir dd(runDir + (sub.isEmpty() ? QString() : "/" + sub));
        for (const QString &f : dd.entryList(QDir::Files, QDir::Name))
            if (f != "sim_ram.bin" && !f.endsWith(".part")) files << (sub.isEmpty() ? f : sub + "/" + f);
        for (const QString &s2 : dd.entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name))
            walk(sub.isEmpty() ? s2 : sub + "/" + s2);
    };
    walk(QString());
    for (const QString &f : files)
        entries << qMakePair(top + "/" + f, rhReadFile(runDir + "/" + f));
    QString ecuId = st.o.value("ecu_id").toString("noecu");
    QString zipPath = QDir(runDir + "/../../results").absolutePath() + (sim ? "/RAMRESULT_SIM_" : "/RAMRESULT_") + setup.romId + "_" + ecuId + "_"
                      + QDateTime::currentDateTime().toString("yyyyMMdd-hhmm") + ".zip";
    QString err;
    bool ok = RhZip::write(zipPath, entries, &err);
    say(ok ? "Results saved: " + zipPath : "Results zip failed: " + err);
    emit resultsMade(ok, zipPath, QString::fromUtf8(resultsTxt));
}
