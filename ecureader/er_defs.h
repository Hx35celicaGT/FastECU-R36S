// er_defs.h - ecuReader: what to read and how to show it, all from the car's own files.
//   Logger definitions (RomRaider format): <ecuparam> entries for this ECU ID, <dtcode> list
//   ROM definition (EcuFlash format) + the car's ROM file: the knock table's RPM / load break points
// Nothing car-specific is in the code: a car whose files lack an entry gets "not available".
#pragma once
#include <QByteArray>
#include <QList>
#include <QString>
#include <QStringList>

struct Param
{
    bool found = false;
    QString id, name, file;           // file = logger file it came from
    quint32 addr = 0;                 // 24-bit SSM address (0xFF2D8C)
    int len = 1;
    int stride = 0;                   // extra attribute on table entries (FLKC Table Start)
    QString storage = "uint8";        // float, uint8, uint16, int8, int16, uint32
    QString expr = "x";
    QString units;

    int size() const;                                       // bytes per value from storage
    bool decode(const QByteArray &bytes, double *out) const; // bytes (big endian) -> converted value
};

struct DtCode
{
    QString name;
    quint32 tmp = 0, mem = 0;
    int bit = 0;
};

class LoggerDefs
{
public:
    // files: in order of preference (the car's own logger file first, then the standard one)
    void load(const QStringList &files, const QString &ecuId);
    Param find(const QString &namePrefix) const;            // first entry whose name starts with it
    QList<DtCode> dtcodes;                                  // from the first file that has a list
    QString dtcodeFile;
    QStringList loaded, problems;
private:
    QList<Param> params;
};

struct Axis
{
    bool found = false;
    QString name;
    QList<double> edges;      // n edges = n+1 ranges
};

class RomInfo
{
public:
    // Finds the EcuFlash ROM definition whose <ecuid> is this ECU ID under carDir/definitions,
    // the newest .bin in carDir/roms with that ROM's internal ID, and reads the two axis tables.
    void load(const QString &carDir, const QString &ecuId);
    QString romId, defFile, binFile, problem;
    Axis rows, cols;          // Fine Correction Rows (RPM) / Fine Correction Columns (Load)
};

// x-expressions from the definitions: numbers, x, + - * / &, parentheses, unary minus
double evalExpr(const QString &expr, double x, bool *ok);
QString fmtNum(double v, int decimals);
