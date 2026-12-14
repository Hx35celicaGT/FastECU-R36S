// er_link.h - ecuReader: talking to the ECU through a Tactrix OpenPort 2.0 (text protocol on /dev/ttyACMx).
// Based on RAM Hole Tool's rh_link (C++ copy of ram_sniffer.py) plus what dtc_read.py proved on the car:
//   SSM      ISO9141 channel 3, 4800 baud (K-line) - learned values, Subaru codes
//   OBD2     CAN: ISO15765 channel 6, 500 kbit/s, 7E0 -> 7E8, frames padded to 8 bytes (64 = FRAME_PAD)
//            K-line: ISO9141 channel 3, 10400 baud, 5-baud wake-up (atw3 51 0) - older cars, untested
// Plain C++11 + Qt core. Read only: there is no write command in this file.
#pragma once
#include <QByteArray>
#include <QList>
#include <QString>
#include <QStringList>
#include <functional>

class Tactrix
{
public:
    ~Tactrix() { closePort(); }

    // Opens the port and checks the Tactrix answers ("ati" -> "ari"), up to 3 tries with a flush.
    bool openPort(const QString &dev, QString *err);
    void closePort();
    double vbatt() const { return vb; }
    QString device() const { return dev; }

    // ---- SSM (K-line, 4800)
    bool startSsm();
    void stopChannel();                                   // closes whichever channel is open
    QString ecuId();                                      // "" = no real init reply (3 tries)
    bool readBlock(quint32 a, int n, QByteArray *out);    // one A0 read, n <= 64
    // n bytes in 64-byte blocks; a block that fails twice is split. okMask[i] = 1 where byte i was read.
    void read(quint32 a, int n, QByteArray *data, QByteArray *okMask,
              const std::function<void(int done, int total)> &progress = std::function<void(int, int)>());
    // single bytes with the A8 list read, 32 per request. Returns false if a batch got no reply.
    bool readList(const QList<quint32> &addrs, QList<int> *vals,
                  const std::function<void(int done, int total)> &progress = std::function<void(int, int)>());

    // ---- OBD2 over CAN
    bool startCan();
    QList<QByteArray> canRequest(const QByteArray &data, int waitMs = 1000);   // replies from 7E8

    // ---- OBD2 over K-line (ISO9141, 5-baud wake-up). Waits 3 s for the line to go quiet first.
    bool startKline9141(QString *why);
    QList<QByteArray> klineRequest(const QByteArray &data, int waitMs = 600); // without header / sum

    QString lastDiag() const;
    static QStringList findTactrix(QString *report);

private:
    QString dev;
    int fd = -1;
    int ch = 0;                 // open channel: 3 (ISO9141) or 6 (ISO15765), 0 = none
    double vb = -1;
    QByteArray buf;             // raw bytes from the Tactrix not parsed yet
    QByteArray rx;              // K-line data bytes (channel 3)
    QList<QByteArray> canFrames;// channel 6 received frames: 4-byte ID + data
    QByteArray raw;             // last 4000 raw bytes (diagnostics)
    QStringList errors;

    void cmd(const QByteArray &text, const QByteArray &extra = QByteArray(), int waitMs = 150);
    void writeAll(const QByteArray &d);
    void pump();
    QByteArray ssm(const QByteArray &payload, int timeoutMs = 1500, bool *ok = nullptr);
    double readVbatt();
};
