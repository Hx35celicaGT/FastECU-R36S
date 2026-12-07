// rh_link.h - RAM Hole Tool: talking to the ECU (SSM over K-line through a Tactrix OpenPort 2.0)
// C++ port of ram_sniffer.py v1.2 (Tactrix + Ecu classes). Plain C++11 + Qt 5 core, no Python.
#pragma once
#include <QByteArray>
#include <QString>
#include <QStringList>
#include <functional>

// One SSM target: the real ECU through a Tactrix, or a simulated ECU for practice / tests.
// Addresses are 24-bit SSM addresses (0xFF50B0 for RAM 0xFFFF50B0).
class SsmPort
{
public:
    virtual ~SsmPort() {}
    virtual bool open(QString *err) = 0;
    virtual void close() = 0;
    virtual QString ecuId() = 0;                                   // "4E12087007", or "" = no reply
    virtual bool readBlock(quint32 a, int n, QByteArray *out) = 0; // one SSM A0 read (n <= 128)
    virtual bool writeBlock(quint32 a, const QByteArray &d) = 0;   // one SSM B0 write
    virtual double vbatt() { return -1; }                          // OBD pin 16 volts, -1 = unknown
    virtual QString name() const = 0;
    virtual QString lastDiag() const { return QString(); }        // what came back, for "no reply" messages

    int requests = 0;
    int failures = 0;

    // Read n bytes in blocks; a block that fails twice is split in halves (same as ram_sniffer).
    // ok[i] = 1 where byte i was read.
    void read(quint32 a, int n, int block, QByteArray *data, QByteArray *ok,
              const std::function<bool()> &stop = std::function<bool()>());
private:
    void readInto(quint32 a, int ln, QByteArray *data, QByteArray *ok, int off);
};

// The real thing: /dev/ttyACMx, Tactrix text protocol, ISO9141 channel 3, 4800 baud.
class TactrixPort : public SsmPort
{
public:
    explicit TactrixPort(const QString &device) : dev(device) {}
    ~TactrixPort() { close(); }
    bool open(QString *err) override;
    void close() override;
    QString ecuId() override;
    bool readBlock(quint32 a, int n, QByteArray *out) override;
    bool writeBlock(quint32 a, const QByteArray &d) override;
    double vbatt() override { return vb; }
    QString name() const override { return dev; }
    QString lastDiag() const override;

    // /dev/ttyACM* that answer like a Tactrix ("ari ..." to "ati"); first one is the one to use
    static QStringList findTactrix(QString *report);

private:
    QString dev;
    int fd = -1;
    double vb = -1;
    QByteArray buf;     // raw bytes from the Tactrix not parsed yet
    QByteArray rx;      // K-line data bytes received
    QByteArray raw;     // last 4000 raw bytes (diagnostics)
    QStringList errors;

    void cmd(const QByteArray &text, const QByteArray &extra = QByteArray(), int waitMs = 150);
    void writeAll(const QByteArray &d);
    void pump();
    QByteArray ssm(const QByteArray &payload, int timeoutMs = 1500, bool *ok = nullptr);
    double readVbatt();
};

// Practice / test ECU. RAM image kept in a file so key cycles (boot clears) can be shown.
//   hidden:  FF0000-FF1FFF reads as FF (like the 2007 Forester)
//   boot clears FF4000-FFBFBB (simBoot), FF2000-FF3FFF keeps its values (keep-alive)
//   busy:    FF6000-FF60FF changes on every read; FF5BE0 changes at idle (like the real car)
//   env RH_SIM_HIT=FFA500-FFA51F@20 : that range gets overwritten 20 s after the fill
//   env RH_SIM_NOCLEAR=FFA600-FFA6FF : that range is NOT cleared at boot (keep-alive test)
//   env RH_SIM_ECU=4E12087007 (default), RH_SIM_DELAY_MS=2 per read
class SimPort : public SsmPort
{
public:
    explicit SimPort(const QString &stateFile) : file(stateFile) {}
    bool open(QString *err) override;
    void close() override;
    QString ecuId() override;
    bool readBlock(quint32 a, int n, QByteArray *out) override;
    bool writeBlock(quint32 a, const QByteArray &d) override;
    double vbatt() override { return 12.6; }
    QString name() const override { return "simulated ECU"; }
    static void boot(const QString &stateFile);     // key cycle: clears normal RAM
    static void writeVariables(QByteArray &ram);
private:
    QString file;
    QByteArray ram;                                 // FF0000-FFBFFF
    qint64 fillTimeMs = 0;
    unsigned tick = 0;
    void save();
};
