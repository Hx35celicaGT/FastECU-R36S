// R36S: dyno core (HP / torque from logs) - Part 1 engine, no UI.
// Added 2026-11-26 for the FastECU-R36S port (GPLv3). Plain C++17, no Qt, so the separate
// Dyno Calibrator can use the same file later.
// Design: claude/dyno-design-2026-11-26.md in the r36s project.
#pragma once
#include <string>
#include <vector>
#include <map>
 
namespace r36sdyno {
 
enum Method { AIRFLOW = 0, FUEL_WB = 1, FUEL_BSFC = 2, ACCEL = 3, N_METHODS = 4 };
const char *methodName(int m);              // "Airflow", "Fuel + wideband", "Fuel / BSFC", "Acceleration"
 
// Everything in dyno_setup.txt (key = value lines, # comments). Column names are log column
// names; empty = not used. Calibration numbers are written by the Dyno Calibrator or by hand.
struct Setup
{
    // hardware
    int    cylinders = 4;
    double injCc = 550, injRatedPsi = 43.5, basePsi = 43.5, latencyMs = 1.0;
    double ethanolPct = 0;                  // fixed ethanol % (0 = pump gas, 85 = E85)
    double mafScale = 1;                    // 2 = half-scale MAF
    double mafMaxV = 4.6;
    double bsfc = 0;                        // 0 = automatic from ethanol % (0.60 gas .. ~0.85 E85)
    double drivetrainLossPct = 0;           // > 0: crank estimate = WHP / (1 - loss)
    // car (Acceleration method): weight with driver + fuel, drag, rolling resistance
    double weightLb = 0;                    // 0 = Acceleration method off
    double cd = 0.32, frontalM2 = 1.9, crr = 0.013;
    // speed from gear ratios (manual): where speed / rpm matches a gear, speed = rpm in that gear
    int    speedSource = 0;                 // 0 = logged speed, 1 = gear ratios where they match,
                                            // 2 = gear ratios, whole pull (clutch holds; speed signal lags)
    double gears[6] = { 0, 0, 0, 0, 0, 0 }; // 0 = not used
    double finalDrive = 0;
    int    tireWidth = 0, tireAspect = 0;   // 215, 45 (0 = not set)
    double tireRim = 0;                     // 17 (inches)
    double tireDiaIn = 0;                   // > 0: measured / typed diameter in inches, used instead
    std::string tireSize;                   // older files: "215/45R17" or inches (read only)
    double tireCalcIn() const;              // from width / sidewall / rim (0 = not set)
    double gearTolPct = 6;                  // speed / rpm within this % of a gear = locked in that gear
    double tireDiaM() const;                // 0 = not set / not understood
    // columns
    std::string colRpm, colThrottle, colMaf, colMafV, colIdc, colPw, colWideband, colEthanol,
                colFuelPressure, colSpeed;   // colSpeed: mph, or km/h if its name says km
    // pulls / display
    double triggerPct = 80, axisMax = 300;
    int    smoothing = 1;                   // rows each side (0 = none)
    int    mainMethod = AIRFLOW;
    bool   shown[N_METHODS] = { true, false, false, false };
    std::vector<std::string> paramGraph;    // parameter graph values (under the dyno)
    // calibration numbers (0 = not calibrated -> default factor, label "Estimated HP")
    double coef[N_METHODS] = { 0, 0, 0, 0 };
    double hpAt50 = 0, roadA = 0, roadC = 0, dynoCorrection = 1;   // Part 2 / calibrator
 
    bool   calibrated(int m) const { return coef[m] > 0; }
    double factor(int m) const;             // coef, or the default (1.25 / 1.25 / 1.0 / 1.0)
    bool load(const std::string &path);     // missing file = defaults, returns false
    bool save(const std::string &path) const;
    void guessColumns(const std::vector<std::string> &names);   // fill empty pickers by name
};
 
// One log: column names + rows (NaN = empty cell)
struct Log
{
    std::vector<std::string> names;
    std::vector<std::vector<double>> rows;
    std::vector<double> time;               // per row, seconds or ms (worked out); empty = none
    int col(const std::string &name) const; // exact, then case-insensitive; -1 = none
    bool loadCsv(const std::string &path);  // for tests / the calibrator (FastECU has its own)
};
 
struct Point { double rpm, hp[N_METHODS], tq[N_METHODS]; bool mafAtMax, slip; };   // slip: not locked in the gear
struct Pull
{
    int firstRow, lastRow;                  // rows in the log
    double rpmLo, rpmHi;
    std::vector<Point> pts;                 // smoothed, one per row
    bool has[N_METHODS] = { false, false, false, false };
    std::string note;                       // e.g. "wideband column is all zeros: Fuel / BSFC used"
    int gear = 0;                           // gear found from speed / rpm (0 = not known)
};
 
// Full-throttle pulls: throttle >= trigger, at least minRows rows and 500 rpm of climb; a pull
// ends when throttle drops or rpm falls more than 300 (a shift).
std::vector<Pull> findPulls(const Log &log, const Setup &s, int minRows = 6);
// "WHP" / "Estimated HP (not calibrated)" / "Crank HP (est., 15% loss)" / "WHP (from acceleration)"
std::string hpLabel(const Setup &s, int method);
 
} // namespace r36sdyno
 