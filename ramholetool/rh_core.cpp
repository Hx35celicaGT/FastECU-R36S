// rh_core.cpp - see rh_core.h
#include "rh_core.h"
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>

QString rhHex(quint32 a) { return QString("0xFF%1").arg(a & 0xFFFFFF, 6, 16, QChar('0')).toUpper().replace("0XFF", "0xFF"); }

bool rhParseAddr(const QString &t, quint32 *a)
{
    QString s = t.trimmed().toLower();
    if (s.startsWith("0x")) s = s.mid(2);
    bool ok = false;
    quint64 v = s.toULongLong(&ok, 16);
    if (!ok) return false;
    *a = quint32(v & 0xFFFFFF);
    return true;
}

bool rhWriteFile(const QString &path, const QByteArray &data)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path + ".part");
    if (!f.open(QIODevice::WriteOnly) || f.write(data) != data.size())
        return false;
    f.flush();
    f.close();
    QFile::remove(path);
    return QFile::rename(path + ".part", path);
}

QByteArray rhReadFile(const QString &path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

// ================================================================ setup
bool RhSetup::load(const QString &setupJson, QString *err)
{
    QJsonParseError pe;
    QJsonDocument d = QJsonDocument::fromJson(rhReadFile(setupJson), &pe);
    if (!d.isObject())
    {
        if (err) *err = "setup.json can't be read: " + pe.errorString();
        return false;
    }
    json = d.object();
    dir = QFileInfo(setupJson).absolutePath();
    if (json.value("format").toString() != "ramtest-setup")
    {
        if (err) *err = "not a RAM test setup (format)";
        return false;
    }
    setupId = json.value("setup_id").toString();
    created = json.value("created").toString();
    QJsonObject rom = json.value("rom").toObject();
    romId = rom.value("rom_id").toString();
    romFile = rom.value("file").toString();
    cpu = rom.value("cpu").toString();
    ecuIds.clear();
    for (const QJsonValue &v : json.value("ecu").toObject().value("ecu_ids").toArray())
        ecuIds << v.toString().toUpper();
    QJsonObject ram = json.value("ram").toObject();
    bool ok1 = rhParseAddr(ram.value("start").toString(), &ramStart);
    bool ok2 = rhParseAddr(ram.value("end").toString(), &ramEnd);
    if (!ok1 || !ok2)
    {
        if (err) *err = "setup.json: ram.start / ram.end missing";
        return false;
    }
    zones.clear();
    for (const QJsonValue &v : json.value("zones").toArray())
    {
        QJsonObject z = v.toObject();
        RhZone r;
        r.name = z.value("name").toString();
        r.role = z.value("role").toString();
        r.confidence = z.value("confidence").toString();
        r.note = z.value("note").toString();
        r.fill = z.value("fill").toBool();
        if (!rhParseAddr(z.value("start").toString(), &r.start) || !rhParseAddr(z.value("end").toString(), &r.end))
        {
            if (err) *err = "zone " + r.name + ": bad address";
            return false;
        }
        zones << r;
    }
    QJsonObject link = json.value("link").toObject();
    readBlock = qBound(1, link.value("read_block").toInt(64), 128);
    writeBlock = qBound(1, link.value("write_block").toInt(32), 128);
    plan.clear();
    QJsonArray p = json.value("plan").toArray();
    for (int i = 0; i < p.size(); i++)
    {
        QJsonObject s = p.at(i).toObject();
        RhStep st;
        st.index = i;
        st.step = s.value("step").toString();
        st.label = s.value("label").toString();
        st.prompt = s.value("prompt").toString();
        st.pattern = s.value("pattern").toString("A5").toUpper();
        st.passes = s.value("passes").toInt();
        st.secs = s.value("secs").toInt();
        st.maxSecs = s.value("max_secs").toInt(2700);
        st.optional = s.value("optional").toBool();
        st.cold = s.value("cold").toBool();
        for (const QJsonValue &ph : s.value("phases").toArray())
            st.phases << ph.toString();
        if (st.phases.isEmpty())
            st.phases << "keyon" << "start" << "idle" << "drive";
        plan << st;
    }
    return true;
}

QList<RhZone> RhSetup::fillZones() const
{
    QList<RhZone> out;
    for (const RhZone &z : zones)
        if (z.fill) out << z;
    return out;
}

QList<RhZone> RhSetup::protectedZones() const
{
    QList<RhZone> out;
    for (const RhZone &z : zones)
        if (z.role == "protected") out << z;
    return out;
}

// The R36S checks again what the PC build checked: the owner's car is on the line.
QStringList RhSetup::problems() const
{
    QStringList e;
    static const QRegularExpression idRe("^[0-9A-F]{10}$");
    if (setupId.isEmpty()) e << "no setup_id";
    if (ecuIds.isEmpty()) e << "no ECU ID in the setup: it can't know which ECU it may use";
    for (const QString &id : ecuIds)
        if (!idRe.match(id).hasMatch()) e << "odd ECU ID " + id;
    if (ramStart > ramEnd || ramStart < 0xFF0000) e << "odd RAM range";
    QList<RhZone> fills = fillZones();
    if (fills.isEmpty()) e << "no zone to fill";
    for (const RhZone &z : zones)
        if (z.start > z.end || z.start < ramStart || z.end > ramEnd)
            e << "zone " + z.name + " is not inside RAM";
    for (const RhZone &f : fills)
    {
        if (f.role != "candidate") e << "zone " + f.name + " is filled but is not a candidate";
        for (const RhZone &p : protectedZones())
            if (f.start <= p.end && p.start <= f.end)
                e << "fill zone " + f.name + " overlaps protected zone " + p.name;
        for (const RhZone &g : fills)
            if (&g != &f && g.name < f.name && f.start <= g.end && g.start <= f.end)
                e << "fill zones " + g.name + " and " + f.name + " overlap";
    }
    static const QStringList known = QStringList() << "check_ecu" << "probe" << "sweep" << "key_cycle"
                                                   << "fill_check" << "finish" << "clear_check";
    int fillAt = -1, finishAt = -1, clearAt = -1;
    for (const RhStep &s : plan)
    {
        if (!known.contains(s.step)) e << "unknown plan step " + s.step;
        if (s.step == "fill_check" && fillAt < 0) fillAt = s.index;
        if (s.step == "finish" && fillAt >= 0 && finishAt < 0) finishAt = s.index;
        if (s.step == "clear_check" && finishAt >= 0 && clearAt < 0) clearAt = s.index;
        if (s.step == "fill_check" && !QRegularExpression("^([0-9A-F]{2})+$").match(s.pattern).hasMatch())
            e << "fill pattern must be hex bytes";
    }
    if (plan.isEmpty() || plan.first().step != "check_ecu") e << "plan must start with check_ecu";
    if (fillAt >= 0 && (finishAt < 0 || clearAt < 0)) e << "plan: fill_check must be followed by finish and clear_check";
    return e;
}

// ================================================================ state
bool RhState::load(const QString &file)
{
    path = file;
    QJsonDocument d = QJsonDocument::fromJson(rhReadFile(file));
    o = d.isObject() ? d.object() : QJsonObject();
    return d.isObject();
}

bool RhState::save() const
{
    return rhWriteFile(path, QJsonDocument(o).toJson(QJsonDocument::Indented));
}

QString RhState::stepStatus(int i) const
{
    return o.value("steps").toObject().value(QString::number(i)).toObject().value("status").toString();
}

bool RhState::stepDone(int i) const
{
    const QString s = stepStatus(i);
    return s == "done" || s == "skipped";
}

void RhState::setStep(int i, const QString &status)
{
    QJsonObject steps = o.value("steps").toObject();
    QJsonObject s;
    s["status"] = status;
    s["time"] = QDateTime::currentDateTime().toString("yyyy-MM-dd hh:mm:ss");
    steps[QString::number(i)] = s;
    o["steps"] = steps;
}

void RhState::resetSteps(const QList<int> &idx)
{
    QJsonObject steps = o.value("steps").toObject();
    for (int i : idx)
        steps.remove(QString::number(i));
    o["steps"] = steps;
}

// ================================================================ zip (stored)
quint32 RhZip::crc32(const QByteArray &d)
{
    static quint32 table[256];
    static bool made = false;
    if (!made)
    {
        for (quint32 i = 0; i < 256; i++)
        {
            quint32 c = i;
            for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
        made = true;
    }
    quint32 c = 0xFFFFFFFFu;
    for (char ch : d) c = table[(c ^ quint8(ch)) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

static quint32 le32(const QByteArray &b, int at) { return quint8(b[at]) | quint8(b[at + 1]) << 8 | quint8(b[at + 2]) << 16 | quint32(quint8(b[at + 3])) << 24; }
static quint16 le16(const QByteArray &b, int at) { return quint16(quint8(b[at]) | quint8(b[at + 1]) << 8); }
static void put32(QByteArray &b, quint32 v) { for (int i = 0; i < 4; i++) b.append(char((v >> (8 * i)) & 0xFF)); }
static void put16(QByteArray &b, quint16 v) { b.append(char(v & 0xFF)); b.append(char(v >> 8)); }

bool RhZip::read(const QString &zipFile, QList<QPair<QString, QByteArray> > *entries, QString *err)
{
    QByteArray z = rhReadFile(zipFile);
    int eocd = -1;
    for (int i = z.size() - 22; i >= qMax(0, z.size() - 22 - 65535); i--)
        if (le32(z, i) == 0x06054b50) { eocd = i; break; }
    if (eocd < 0) { if (err) *err = "not a zip file"; return false; }
    int count = le16(z, eocd + 10);
    int cd = int(le32(z, eocd + 16));
    for (int n = 0, p = cd; n < count; n++)
    {
        if (p + 46 > z.size() || le32(z, p) != 0x02014b50) { if (err) *err = "zip directory damaged"; return false; }
        int method = le16(z, p + 10);
        quint32 crc = le32(z, p + 16), csize = le32(z, p + 20);
        int nlen = le16(z, p + 28), xlen = le16(z, p + 30), clen = le16(z, p + 32);
        int local = int(le32(z, p + 42));
        QString name = QString::fromUtf8(z.mid(p + 46, nlen));
        p += 46 + nlen + xlen + clen;
        if (name.endsWith('/')) continue;
        if (method != 0) { if (err) *err = "zip entry " + name + " is compressed: make the setup again with ramtest_pc.py 1.1 or newer"; return false; }
        if (local + 30 > z.size() || le32(z, local) != 0x04034b50) { if (err) *err = "zip entry damaged"; return false; }
        int start = local + 30 + le16(z, local + 26) + le16(z, local + 28);
        QByteArray data = z.mid(start, int(csize));
        if (data.size() != int(csize) || crc32(data) != crc) { if (err) *err = "zip entry " + name + " is damaged (CRC)"; return false; }
        entries->append(qMakePair(name, data));
    }
    return true;
}

bool RhZip::write(const QString &zipFile, const QList<QPair<QString, QByteArray> > &entries, QString *err)
{
    QByteArray out, cd;
    QDateTime now = QDateTime::currentDateTime();
    quint16 dtime = quint16(now.time().hour() << 11 | now.time().minute() << 5 | now.time().second() / 2);
    quint16 ddate = quint16((now.date().year() - 1980) << 9 | now.date().month() << 5 | now.date().day());
    for (const QPair<QString, QByteArray> &e : entries)
    {
        QByteArray name = e.first.toUtf8();
        quint32 crc = crc32(e.second);
        quint32 at = quint32(out.size());
        put32(out, 0x04034b50); put16(out, 20); put16(out, 0x0800); put16(out, 0);
        put16(out, dtime); put16(out, ddate); put32(out, crc);
        put32(out, quint32(e.second.size())); put32(out, quint32(e.second.size()));
        put16(out, quint16(name.size())); put16(out, 0);
        out += name; out += e.second;
        put32(cd, 0x02014b50); put16(cd, 20); put16(cd, 20); put16(cd, 0x0800); put16(cd, 0);
        put16(cd, dtime); put16(cd, ddate); put32(cd, crc);
        put32(cd, quint32(e.second.size())); put32(cd, quint32(e.second.size()));
        put16(cd, quint16(name.size())); put16(cd, 0); put16(cd, 0); put16(cd, 0); put16(cd, 0);
        put32(cd, 0); put32(cd, at);
        cd += name;
    }
    quint32 cdAt = quint32(out.size());
    out += cd;
    put32(out, 0x06054b50); put16(out, 0); put16(out, 0);
    put16(out, quint16(entries.size())); put16(out, quint16(entries.size()));
    put32(out, quint32(cd.size())); put32(out, cdAt); put16(out, 0);
    if (!rhWriteFile(zipFile, out)) { if (err) *err = "can't write " + zipFile; return false; }
    QList<QPair<QString, QByteArray> > back;                 // read it back before saying OK
    if (!read(zipFile, &back, err) || back.size() != entries.size()) { if (err && err->isEmpty()) *err = "zip check failed"; return false; }
    return true;
}
