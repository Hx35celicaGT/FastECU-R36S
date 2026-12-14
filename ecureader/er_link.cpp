// er_link.cpp - see er_link.h. The SSM part follows rh_link / ram_sniffer.py; the CAN and K-line OBD2
// parts follow dtc_read.py, which was tested on the Forester (2026-12-12 / 13).
#include "er_link.h"
#include <QDateTime>
#include <QDir>
#include <QThread>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

static qint64 nowMs() { return QDateTime::currentMSecsSinceEpoch(); }
static void sleepMs(int ms) { if (ms > 0) QThread::msleep(ms); }

// ================================================================ port
bool Tactrix::openPort(const QString &device, QString *err)
{
    dev = device;
    fd = ::open(dev.toLocal8Bit().constData(), O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (fd < 0)
    {
        if (err) *err = QString("Can't open %1: %2").arg(dev, QString::fromLocal8Bit(strerror(errno)));
        return false;
    }
    termios t;
    if (tcgetattr(fd, &t) == 0)                   // USB CDC: speed is ignored, raw mode matters
    {
        cfmakeraw(&t);
        cfsetispeed(&t, B115200);
        cfsetospeed(&t, B115200);
        t.c_cc[VMIN] = 0;
        t.c_cc[VTIME] = 0;
        tcsetattr(fd, TCSANOW, &t);
    }
    // Tactrix check, 3 tries with a flush (FastECU lesson 2026-12-11: the first check after a
    // plug-in is sometimes missed).
    bool alive = false;
    for (int t2 = 0; t2 < 3 && !alive; t2++)
    {
        tcflush(fd, TCIOFLUSH);
        buf.clear(); raw.clear();
        writeAll("ati\r\n");
        qint64 end = nowMs() + 700;
        while (nowMs() < end && !raw.contains("ari"))
        {
            pump();
            sleepMs(10);
        }
        alive = raw.contains("ari");
    }
    if (!alive)
    {
        if (err) *err = "Tactrix not answering: unplug it and plug it back in";
        ::close(fd);
        fd = -1;
        return false;
    }
    buf.clear(); rx.clear(); canFrames.clear(); errors.clear();
    cmd("ata");
    vb = readVbatt();
    return true;
}

void Tactrix::closePort()
{
    if (fd < 0)
        return;
    stopChannel();
    ::close(fd);
    fd = -1;
}

void Tactrix::stopChannel()
{
    if (fd < 0 || ch == 0)
        return;
    cmd(QString("atc%1").arg(ch).toLatin1(), QByteArray(), 50);
    ch = 0;
}

void Tactrix::writeAll(const QByteArray &d)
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

void Tactrix::cmd(const QByteArray &text, const QByteArray &extra, int waitMs)
{
    writeAll(text + "\r\n" + extra);
    sleepMs(waitMs);
    pump();
}

double Tactrix::readVbatt()
{
    int mark = raw.size();
    writeAll("atr 16\r\n");                       // OBD pin 16, reply "arr 16 12345" (mV)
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

// Splits the Tactrix stream into frames. "ar" + channel digit + length byte + frame;
// text replies (aro, are, ari, arr, arf...) end with \n.
void Tactrix::pump()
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
        if (b.startsWith("ar") && b.at(2) >= '1' && b.at(2) <= '9')
        {
            if (b.size() < 4)
                break;
            int ln = quint8(b.at(3));
            if (b.size() < 4 + ln)
                break;
            const QByteArray frame = b.mid(4, ln);
            const char chan = b.at(2);
            if (chan == '3' && ln && (frame.at(0) == 0x00 || frame.at(0) == 0x02))
                rx.append(frame.mid(1));                         // K-line data; echo / indications dropped
            else if (chan == '6' && ln > 5 && quint8(frame.at(0)) != 0x10)
                canFrames << frame.mid(5);                       // type + 4-byte time dropped; 10 = our send
            b.remove(0, 4 + ln);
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
                if (b.size() > 200) { b.remove(0, 2); continue; }
                break;
            }
            b.remove(0, k + 1);
        }
        else
        {
            int k = b.indexOf("ar", 1);
            if (k > 0) b.remove(0, k);
            else b = b.right(1);
        }
    }
}

// ================================================================ SSM
bool Tactrix::startSsm()
{
    stopChannel();
    cmd("ato3 512 4800 3");                       // ISO9141, NO_CHECKSUM, 4800
    // same SET_CONFIG as FastECU set_j2534_iso9141_timings(): LOOPBACK 0, P1_MAX 1, P3_MIN 0,
    // P4_MIN 0, PARITY none, TINIL 25
    const int pars[6][2] = { {3, 0}, {7, 1}, {10, 0}, {12, 0}, {22, 0}, {20, 25} };
    for (int i = 0; i < 6; i++)
        cmd(QString("ats3 %1 %2").arg(pars[i][0]).arg(pars[i][1]).toLatin1(), QByteArray(), 50);
    cmd("atf3 1 0 4", QByteArray(8, '\0'));
    ch = 3;
    sleepMs(100);
    pump();
    rx.clear();
    return true;
}

QByteArray Tactrix::ssm(const QByteArray &payload, int timeoutMs, bool *okOut)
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
                    return QByteArray();
                if (okOut) *okOut = true;
                return msg.mid(4, ln);
            }
        }
        sleepMs(2);
    }
    return QByteArray();
}

QString Tactrix::ecuId()
{
    // Stop a logging stream that may still run (FastECU lesson 2026-12-12: after a USB pull the
    // ECU keeps streaming), throw away what comes, then ask for the ECU ID. Only a real init reply
    // counts: FF first and at least 40 bytes (the Forester sends 105).
    bool ok = false;
    ssm(QByteArray("\xA8\x00\x00\x00\x07", 5), 300, &ok);
    sleepMs(200);
    pump();
    rx.clear();
    for (int t = 0; t < 3; t++)
    {
        QByteArray r = ssm(QByteArray(1, char(0xBF)), 2000, &ok);
        if (ok && r.size() >= 40 && quint8(r.at(0)) == 0xFF)
            return QString::fromLatin1(r.mid(4, 5).toHex()).toUpper();
        sleepMs(200);
        pump();
        rx.clear();
    }
    return QString();
}

bool Tactrix::readBlock(quint32 a, int n, QByteArray *out)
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

void Tactrix::read(quint32 a, int n, QByteArray *data, QByteArray *okMask,
                   const std::function<void(int, int)> &progress)
{
    *data = QByteArray(n, '\0');
    *okMask = QByteArray(n, '\0');
    std::function<void(quint32, int, int)> readInto = [&](quint32 addr, int ln, int off) {
        for (int t = 0; t < 2; t++)
        {
            QByteArray r;
            if (readBlock(addr, ln, &r) && r.size() == ln)
            {
                for (int i = 0; i < ln; i++) { (*data)[off + i] = r.at(i); (*okMask)[off + i] = 1; }
                return;
            }
        }
        if (ln > 1)
        {
            int h = ln / 2;
            readInto(addr, h, off);
            readInto(addr + h, ln - h, off + h);
        }
    };
    for (int pos = 0; pos < n; pos += 64)
    {
        readInto(a + pos, qMin(64, n - pos), pos);
        if (progress) progress(qMin(pos + 64, n), n);
    }
}

bool Tactrix::readList(const QList<quint32> &addrs, QList<int> *vals,
                       const std::function<void(int, int)> &progress)
{
    vals->clear();
    for (int i = 0; i < addrs.size(); i += 32)
    {
        const int cnt = qMin(32, addrs.size() - i);
        QByteArray req;
        req.append(char(0xA8)).append(char(0x00));
        for (int k = 0; k < cnt; k++)
        {
            const quint32 a = addrs.at(i + k);
            req.append(char((a >> 16) & 0xFF)).append(char((a >> 8) & 0xFF)).append(char(a & 0xFF));
        }
        QByteArray r;
        bool ok = false;
        for (int t = 0; t < 2 && !(ok && r.size() == cnt + 1 && quint8(r.at(0)) == 0xE8); t++)
            r = ssm(req, 1500, &ok);
        if (!(ok && r.size() == cnt + 1 && quint8(r.at(0)) == 0xE8))
            return false;
        for (int k = 0; k < cnt; k++)
            vals->append(quint8(r.at(1 + k)));
        if (progress) progress(i + cnt, addrs.size());
    }
    return true;
}

// ================================================================ OBD2 over CAN
bool Tactrix::startCan()
{
    stopChannel();
    cmd("ato6 0 500000 6");
    // flow-control filter: mask FFFFFFFF, pattern 7E8 (ECU reply), flow control sent as 7E0;
    // 64 = ISO15765_FRAME_PAD, as FastECU (unpadded requests are ignored by the ECU)
    cmd("atf6 3 64 4", QByteArray::fromHex("FFFFFFFF000007E8000007E0"));
    ch = 6;
    canFrames.clear();
    return true;
}

QList<QByteArray> Tactrix::canRequest(const QByteArray &data, int waitMs)
{
    const QByteArray msg = QByteArray::fromHex("000007E0") + data;
    pump();
    canFrames.clear();
    writeAll(QString("att6 %1 64\r\n").arg(msg.size()).toLatin1() + msg);
    QList<QByteArray> out;
    qint64 end = nowMs() + waitMs;
    while (nowMs() < end)
    {
        pump();
        for (const QByteArray &f : canFrames)
            if (f.startsWith(QByteArray::fromHex("000007E8")) && f.size() > 4)
                out << f.mid(4);
        canFrames.clear();
        if (!out.isEmpty() && quint8(out.first().at(0)) != 0x7F)     // got the answer
            break;
        sleepMs(5);
    }
    return out;
}

// ================================================================ OBD2 over K-line
bool Tactrix::startKline9141(QString *why)
{
    stopChannel();
    sleepMs(3000);                                // K-line quiet after the SSM session
    cmd("ato3 512 10400 3");
    const int pars[6][2] = { {3, 0}, {7, 35}, {10, 0}, {12, 0}, {22, 0}, {20, 25} };   // P1_MAX 35 as FastECU
    for (int i = 0; i < 6; i++)
        cmd(QString("ats3 %1 %2").arg(pars[i][0]).arg(pars[i][1]).toLatin1(), QByteArray(), 50);
    cmd("atf3 1 0 4", QByteArray(8, '\0'));
    ch = 3;
    const int errs = errors.size();
    int mark = raw.size();
    writeAll("atw3 51 0\r\n");                    // 5-baud wake-up, address 0x33
    qint64 end = nowMs() + 4000;
    while (nowMs() < end)
    {
        pump();
        if (errors.size() > errs || raw.mid(mark).contains("aro"))
            break;
        sleepMs(20);
    }
    if (errors.size() > errs)
    {
        if (why) *why = "5-baud wake-up got no answer (" + errors.last() + ")";
        return false;
    }
    rx.clear();
    return true;
}

QList<QByteArray> Tactrix::klineRequest(const QByteArray &data, int waitMs)
{
    QByteArray pkt = QByteArray::fromHex("686AF1") + data;
    quint8 s = 0;
    for (char c : pkt) s += quint8(c);
    pkt.append(char(s));
    pump();
    rx.clear();
    writeAll(QString("att3 %1 0\r\n").arg(pkt.size()).toLatin1() + pkt);
    sleepMs(waitMs);
    pump();
    QList<QByteArray> out;
    const QByteArray &b = rx;
    int i = 0;
    while (i + 4 < b.size() + 1)
    {
        if (quint8(b.at(i)) == 0x48 && i + 2 < b.size() && quint8(b.at(i + 1)) == 0x6B)
        {
            int j = b.indexOf(QByteArray("\x48\x6B", 2), i + 3);
            const QByteArray fr = b.mid(i, (j > 0 ? j : b.size()) - i);
            quint8 sum = 0;
            for (int k = 0; k < fr.size() - 1; k++) sum += quint8(fr.at(k));
            if (fr.size() >= 5 && sum == quint8(fr.at(fr.size() - 1)))
                out << fr.mid(3, fr.size() - 4);
            i = j > 0 ? j : b.size();
        }
        else
            i++;
    }
    sleepMs(60);                                  // P3_MIN between requests
    return out;
}

// ================================================================ misc
QString Tactrix::lastDiag() const
{
    QString s = "Tactrix sent: " + QString::fromLatin1(raw.right(200).toHex(' '));
    s += "\nK-line bytes: " + (rx.isEmpty() ? QString("(none)") : QString::fromLatin1(rx.toHex(' ')));
    if (!errors.isEmpty())
        s += "\nTactrix errors: " + errors.join("; ");
    return s;
}

QStringList Tactrix::findTactrix(QString *report)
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
        QByteArray got;
        for (int tr = 0; tr < 3 && !got.contains("ari"); tr++)
        {
            tcflush(f, TCIOFLUSH);
            const char q[] = "ati\r\n";
            if (::write(f, q, sizeof q - 1) < 0) break;
            qint64 end = nowMs() + 600;
            while (nowMs() < end && !got.contains("ari"))
            {
                char tmp[512];
                ssize_t n = ::read(f, tmp, sizeof tmp);
                if (n > 0) got.append(tmp, int(n)); else sleepMs(10);
            }
        }
        ::close(f);
        if (got.contains("ari"))
            found << path;
        if (report) *report += path + (got.contains("ari") ? ": Tactrix\n" : ": no Tactrix reply\n");
    }
    return found;
}
