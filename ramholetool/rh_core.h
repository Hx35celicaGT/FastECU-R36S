// rh_core.h - RAM Hole Tool: setup files, safety checks, run state, plain (stored) zips.
// Setup = what ramtest_pc.py build makes (ram-test-kit-design-2026-12-06.md).
#pragma once
#include <QByteArray>
#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>

struct RhZone
{
    QString name, role, confidence, note;   // role: protected / candidate / info
    quint32 start = 0, end = 0;             // 24-bit SSM addresses, end inclusive
    bool fill = false;
    int size() const { return int(end - start + 1); }
};

struct RhStep
{
    int index = 0;                          // position in the setup's plan
    QString step;                           // check_ecu probe sweep key_cycle fill_check finish clear_check
    QString label, prompt, pattern;
    int passes = 0, secs = 0, maxSecs = 0;
    bool optional = false, cold = false;
    QStringList phases;
};

struct RhSetup
{
    QString dir;                            // folder holding setup.json
    QString setupId, romId, romFile, cpu, created;
    QStringList ecuIds;
    quint32 ramStart = 0, ramEnd = 0;
    QList<RhZone> zones;
    QList<RhStep> plan;
    int readBlock = 64, writeBlock = 32;
    QJsonObject json;

    bool load(const QString &setupJson, QString *err);
    QStringList problems() const;           // safety checks (same rules as the PC build); empty = OK
    QList<RhZone> fillZones() const;
    QList<RhZone> protectedZones() const;
};

// Run state, one per setup: <files>/ramtest/runs/<setup_id>/state.json
struct RhState
{
    QString path;
    QJsonObject o;
    bool load(const QString &file);
    bool save() const;
    bool stepDone(int i) const;
    QString stepStatus(int i) const;         // "" / done / skipped
    void setStep(int i, const QString &status);
    void resetSteps(const QList<int> &idx);
};

// Plain zip (stored entries only: the PC tool writes them like that). No zlib needed.
namespace RhZip
{
    quint32 crc32(const QByteArray &d);
    // name -> data. Fails (err) on compressed entries.
    bool read(const QString &zipFile, QList<QPair<QString, QByteArray> > *entries, QString *err);
    bool write(const QString &zipFile, const QList<QPair<QString, QByteArray> > &entries, QString *err);
}

QString rhHex(quint32 a);                    // 0xFFFF50B0 style, like the PC tool / RAM map
bool rhParseAddr(const QString &t, quint32 *a);   // any of FFFF50B0, 0xFFFF50B0, FF50B0 -> 0xFF50B0
bool rhWriteFile(const QString &path, const QByteArray &data);   // temp name, then rename
QByteArray rhReadFile(const QString &path);
