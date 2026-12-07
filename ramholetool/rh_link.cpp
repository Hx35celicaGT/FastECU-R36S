// rh_link.cpp - see rh_link.h. The Tactrix part follows ram_sniffer.py v1.2 line by line,
// so it talks to the Tactrix exactly the way the tested Python tool did.
#include "rh_link.h"
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QThread>
#include <QtGlobal>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

static qint64 nowMs() { return QDateTime::currentMSecsSinceEpoch(); }
static void sleepMs(int ms) { if (ms > 0) QThread::msleep(ms); }

// ================================================================ SsmPort::read
void SsmPort::read(quint32 a, int n, int block, QByteArray *data, QByteArray *ok,
                   const std::function<bool()> &stop)
{
    *data = QByteArray(n, '\0');
    *ok = QByteArray(n, '\0');
    for (int pos = 0; pos < n; pos += block)
    {
        if (stop && stop())
            return;
        readInto(a + pos, qMin(block, n - pos), data, ok, pos);
    }
}

void SsmPort::readInto(quint32 a, int ln, QByteArray *data, QByteArray *ok, int off)
{
    for (int t = 0; t < 2; t++)
    {
        QByteArray r;
        requests++;
        if (readBlock(a, ln, &r) && r.size() == ln)
        {
            for (int i = 0; i < ln; i++)
            {
                (*data)[off + i] = r.at(i);
                (*ok)[off + i] = 1;
            }
            return;
        }
        failures++;
    }
    if (ln > 1)                                   // split and try the halves
    {
        int h = ln / 2;
        readInto(a, h, data, ok, off);
        readInto(a + h, ln - h, data, ok, off + h);
    }
}

// ================================================================ TactrixPort
bool TactrixPort::open(QString *err)
{
    fd = ::open(dev.toLocal8Bit().constData(), O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (fd < 0)
    {
        if (err) *err = QString("Can't open %1: %2").arg(dev, QString::fromLocal8Bit(strerror(errno)));
        return false;
    }
    termios t;
    if (tcgetattr(fd, &t) == 0)                   // USB CDC: speed is ignored, but raw mode matters
    {
        cfmakeraw(&t);
        cfsetispeed(&t, B115200);
        cfsetospeed(&t, B115200);
        t.c_cc[VMIN] = 0;
        t.c_cc[VTIME] = 0;
        tcsetattr(fd, TCSANOW, &t);
    }
    tcflush(fd, TCIOFLUSH);
    buf.clear(); rx.clear(); raw.clear(); errors.clear();
    cmd("ata");
    cmd("ato3 512 4800 3");                       // protocol ISO9141, ISO9141_NO_CHECKSUM, 4800
    // same SET_CONFIG as FastECU set_j2534_iso9141_timings():
    // LOOPBACK 0, P1_MAX 1, P3_MIN 0, P4_MIN 0, PARITY none, TINIL 25
    const int pars[6][2] = { {3, 0}, {7, 1}, {10, 0}, {12, 0}, {22, 0}, {20, 25} };
    for (int i = 0; i < 6; i++)
        cmd(QString("ats3 %1 %2").arg(pars[i][0]).arg(pars[i][1]).toLatin1(), QByteArray(), 50);
    cmd("atf3 1 0 4", QByteArray(8, '\0'));       // pass-all filter, as FastECU
    vb = readVbatt();
    sleepMs(100);
    pump();
    rx.clear();
    return true;
}

void TactrixPort::close()
{
    if (fd < 0)
        return;
    cmd("atc3", QByteArray(), 50);
    ::close(fd);
    fd = -1;
}

void TactrixPort::writeAll(const QByteArray &d)
{
    int done = 0;
    qint64 until = nowMs() + 1000;
    while (done < d.size() && nowMs() < until)
    {
        ssize_t w = ::write(fd, d.constData() + done, d.size() - done);
        if (w > 0)
            done += int(w);
        else if (w < 0 && errno != EAGAIN && errno != EINTR)
            return;
        else
            sleepMs(1);
    }
}

void TactrixPort::cmd(const QByteArray &text, const QByteArray &extra, int waitMs)
{
    writeAll(text + "\r\n" + extra);
    sleepMs(waitMs);
    pump();
}

double TactrixPort::readVbatt()
{
    // OBD pin 16 voltage. Reply looks like "arr 16 12345" (mV)
    int mark = raw.size();
    writeAll("atr 16\r\n");
    sleepMs(200);
    pump();
    const QString txt = QString::fromLatin1(raw.mid(mark));
    for (const QString &line : txt.split('\n'))
    {
        const QStringList p = line.trimmed().split(' ', Qt::SkipEmptyParts);
        bool ok = false;
        if (!p.isEmpty() && p.first() == "arr")
        {
            int mv = p.last().toInt(&ok);
            if (ok)
                return mv / 1000.0;
        }
    }
    return -1;
}

void TactrixPort::pump()
{
    if (fd < 0)
        return;
    char tmp[4096];
    for (;;)
    {
        ssize_t n = ::read(fd, tmp, sizeof tmp);
        if (n <= 0)
            break;
        buf.append(tmp, int(n));
        raw.append(tmp, int(n));
    }
    if (raw.size() > 4000)
        raw = raw.right(4000);
    QByteArray &b = buf;
    while (b.size() >= 3)
    {
        if (b.startsWith("ar3"))
        {
            if (b.size() < 5)
                break;
            int ln = quint8(b.at(3));
            if (b.size() < 4 + ln)
                break;
            QByteArray frame = b.mid(4, ln);
            if (ln && (frame.at(0) == 0x00 || frame.at(0) == 0x02))   // NORM_MSG / START_OF_MESSAGE: data
                rx.append(frame.mid(1));
            b.remove(0, 4 + ln);                                     // TX echo / indications dropped
        }
        else if (b.startsWith("aro"))
        {
            int k = b.indexOf('\n');
            if (k < 0) break;
            b.remove(0, k + 1);
        }
        else if (b.startsWith("are"))
        {
            int k = b.indexOf('\n');
            if (k < 0) break;
            errors << QString::fromLatin1(b.left(k)).trimmed();
            if (errors.size() > 20) errors.removeFirst();
            b.remove(0, k + 1);
        }
        else if (b.startsWith("ar"))
        {
            int k = b.indexOf('\n');
            if (k < 0)
            {
                if (b.size() > 200) { b.remove(0, 2); continue; }    // never stall on garbage
                break;
            }
            b.remove(0, k + 1);                                      // ari / other text replies
        }
        else
        {
            int k = b.indexOf("ar", 1);
            if (k > 0) b.remove(0, k);
            else b = b.right(1);
        }
    }
}

QByteArray TactrixPort::ssm(const QByteArray &payload, int timeoutMs, bool *okOut)
{
    if (okOut) *okOut = false;
    QByteArray pkt;
    pkt.append(char(0x80)).append(char(0x10)).append(char(0xF0)).append(char(payload.size()));
    pkt.append(payload);
    quint8 sum = 0;
    for (char c : pkt) sum += quint8(c);
    pkt.append(char(sum));
    pump();
    rx.clear();
    writeAll(QString("att3 %1 0\r\n").arg(pkt.size()).toLatin1() + pkt);
    qint64 end = nowMs() + timeoutMs;
    while (nowMs() < end)
    {
        pump();
        int i = rx.indexOf(QByteArray("\x80\xF0\x10", 3));
        if (i >= 0 && rx.size() >= i + 4)
        {
            int ln = quint8(rx.at(i + 3));
            int total = 4 + ln + 1;
            if (rx.size() >= i + total)
            {
                QByteArray msg = rx.mid(i, total);
                quint8 s = 0;
                for (int k = 0; k < total - 1; k++) s += quint8(msg.at(k));
                if (s != quint8(msg.at(total - 1)))
                    return QByteArray();                             // bad checksum
                if (okOut) *okOut = true;
                return msg.mid(4, ln);
            }
        }
        sleepMs(2);
    }
    return QByteArray();
}

QString TactrixPort::ecuId()
{
    bool ok = false;
    QByteArray r = ssm(QByteArray(1, char(0xBF)), 2000, &ok);
    if (!ok || r.size() < 9 || quint8(r.at(0)) != 0xFF)
        return QString();
    return QString::fromLatin1(r.mid(4, 5).toHex()).toUpper();
}

bool TactrixPort::readBlock(quint32 a, int n, QByteArray *out)
{
    QByteArray req;
    req.append(char(0xA0)).append(char(0x00))
       .append(char((a >> 16) & 0xFF)).append(char((a >> 8) & 0xFF)).append(char(a & 0xFF))
       .append(char(n - 1));
    bool ok = false;
    QByteArray r = ssm(req, 1500, &ok);
    if (!ok || r.size() != n + 1 || quint8(r.at(0)) != 0xE0)
        return false;
    *out = r.mid(1);
    return true;
}

bool TactrixPort::writeBlock(quint32 a, const QByteArray &d)
{
    QByteArray req;
    req.append(char(0xB0)).append(char((a >> 16) & 0xFF)).append(char((a >> 8) & 0xFF)).append(char(a & 0xFF));
    req.append(d);
    bool ok = false;
    QByteArray r = ssm(req, 1500, &ok);
    return ok && !r.isEmpty() && quint8(r.at(0)) == 0xF0;
}

QString TactrixPort::lastDiag() const
{
    QString s = "Tactrix sent: " + QString::fromLatin1(raw.right(200).toHex(' '));
    s += "\nK-line bytes: " + (rx.isEmpty() ? QString("(none)") : QString::fromLatin1(rx.toHex(' ')));
    if (!errors.isEmpty())
        s += "\nTactrix errors: " + errors.join("; ");
    return s;
}

QStringList TactrixPort::findTactrix(QString *report)
{
    QStringList found;
    const QStringList devs = QDir("/dev").entryList(QStringList() << "ttyACM*", QDir::System, QDir::Name);
    for (const QString &d : devs)
    {
        const QString path = "/dev/" + d;
        int f = ::open(path.toLocal8Bit().constData(), O_RDWR | O_NOCTTY | O_NONBLOCK);
        if (f < 0)
        {
            if (report) *report += path + ": can't open\n";
            continue;
        }
        termios t;
        if (tcgetattr(f, &t) == 0) { cfmakeraw(&t); t.c_cc[VMIN] = 0; t.c_cc[VTIME] = 0; tcsetattr(f, TCSANOW, &t); }
        tcflush(f, TCIOFLUSH);
        const char q[] = "ati\r\n";
        if (::write(f, q, sizeof q - 1) < 0) { ::close(f); continue; }
        QByteArray got;
        qint64 end = nowMs() + 600;
        while (nowMs() < end && !got.contains("ari"))
        {
            char tmp[512];
            ssize_t n = ::read(f, tmp, sizeof tmp);
            if (n > 0) got.append(tmp, int(n)); else sleepMs(10);
        }
        ::close(f);
        if (got.contains("ari"))
            found << path;
        if (report) *report += path + (got.contains("ari") ? ": Tactrix\n" : ": no Tactrix reply\n");
    }
    return found;
}

// ================================================================ SimPort
static const quint32 SIM_LO = 0xFF0000, SIM_HI = 0xFFBFFF;

static bool simRange(const char *env, quint32 *s, quint32 *e, int *secs)
{
    QString v = qEnvironmentVariable(env);
    if (v.isEmpty()) return false;
    QString r = v.section('@', 0, 0);
    if (secs) *secs = v.contains('@') ? v.section('@', 1).toInt() : 0;
    bool ok1 = false, ok2 = false;
    *s = r.section('-', 0, 0).toUInt(&ok1, 16) & 0xFFFFFF;
    *e = r.section('-', 1).toUInt(&ok2, 16) & 0xFFFFFF;
    return ok1 && ok2 && *s <= *e;
}

bool SimPort::open(QString *)
{
    QFile f(file);
    if (f.open(QIODevice::ReadOnly))
    {
        QByteArray all = f.readAll();
        if (all.size() == int(SIM_HI - SIM_LO + 1) + 8)
        {
            ram = all.left(SIM_HI - SIM_LO + 1);
            memcpy(&fillTimeMs, all.constData() + ram.size(), 8);
        }
    }
    if (ram.isEmpty())
    {
        ram = QByteArray(SIM_HI - SIM_LO + 1, '\0');
        for (quint32 a = 0xFF2000; a <= 0xFF3FFF; a++)        // keep-alive / learned values
            if ((a * 2654435761u) % 5 == 0) ram[a - SIM_LO] = char((a * 37) & 0xFF);
        ram[0xFF2000 - SIM_LO] = char(0xAA); ram[0xFF2001 - SIM_LO] = 0x55;
        writeVariables(ram);
    }
    return true;
}

// What the "ECU program" writes into normal RAM after every boot: steady variables everywhere
// except the free holes of the E2UE102I test setup (so a practice run finds some FREE zones).
void SimPort::writeVariables(QByteArray &ram)
{
    static const quint32 vars[][2] = { {0xFF4000, 0xFF50AF}, {0xFF5BE4, 0xFF6FFF}, {0xFF7408, 0xFF873B},
                                       {0xFF882C, 0xFF9027}, {0xFF921C, 0xFF98BB}, {0xFF998C, 0xFF9E37},
                                       {0xFF9F28, 0xFFA48B}, {0xFFB4E0, 0xFFBF8F} };
    for (const auto &r : vars)
        for (quint32 a = r[0]; a <= r[1]; a++)
            if ((a * 2654435761u) % 7 == 0) ram[a - SIM_LO] = char((a * 37) & 0xFF);
}

void SimPort::save()
{
    QDir().mkpath(QFileInfo(file).absolutePath());
    QFile f(file + ".part");
    if (f.open(QIODevice::WriteOnly))
    {
        f.write(ram);
        f.write(reinterpret_cast<const char *>(&fillTimeMs), 8);
        f.close();
        QFile::remove(file);
        f.rename(file);
    }
}

void SimPort::close() { save(); }

QString SimPort::ecuId()
{
    sleepMs(50);
    QString id = qEnvironmentVariable("RH_SIM_ECU");
    return id.isEmpty() ? QString("4E12087007") : id.toUpper();
}

bool SimPort::readBlock(quint32 a, int n, QByteArray *out)
{
    int d = qEnvironmentVariableIsSet("RH_SIM_DELAY_MS") ? qEnvironmentVariableIntValue("RH_SIM_DELAY_MS") : 2;
    sleepMs(d);
    tick++;
    if (a < SIM_LO || a + n - 1 > SIM_HI)
        return false;
    quint32 hs, he; int secs = 0;
    if (simRange("RH_SIM_HIT", &hs, &he, &secs) && fillTimeMs && nowMs() - fillTimeMs >= secs * 1000LL)
        for (quint32 x = hs; x <= he; x++) ram[x - SIM_LO] = char(0x11);
    for (quint32 x = 0xFF6000; x <= 0xFF60FF; x++)           // busy bytes
        ram[x - SIM_LO] = char((x + tick) & 0xFF);
    ram[0xFF5BE0 - SIM_LO] = char(tick & 0xFF);
    QByteArray r = ram.mid(a - SIM_LO, n);
    for (int i = 0; i < n; i++)
        if (a + i <= 0xFF1FFF) r[i] = char(0xFF);            // hidden from SSM, like the real ECU
    *out = r;
    return true;
}

bool SimPort::writeBlock(quint32 a, const QByteArray &d)
{
    sleepMs(2);
    if (a < SIM_LO || a + d.size() - 1 > SIM_HI)
        return false;
    for (int i = 0; i < d.size(); i++)
        ram[a + i - SIM_LO] = d.at(i);
    quint32 hs, he;
    if (simRange("RH_SIM_HIT", &hs, &he, nullptr) && a <= he && a + d.size() - 1 >= hs && !fillTimeMs)
        fillTimeMs = nowMs();
    return true;
}

void SimPort::boot(const QString &stateFile)
{
    SimPort s(stateFile);
    s.open(nullptr);
    quint32 ns = 1, ne = 0;
    bool keep = simRange("RH_SIM_NOCLEAR", &ns, &ne, nullptr);
    for (quint32 a = 0xFF4000; a <= 0xFFBFBB; a++)
        if (!(keep && a >= ns && a <= ne))
            s.ram[a - SIM_LO] = 0;
    writeVariables(s.ram);
    s.fillTimeMs = 0;
    s.save();
}
