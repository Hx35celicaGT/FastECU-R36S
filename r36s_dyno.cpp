// R36S: dyno core - see r36s_dyno.h. Added 2026-11-26 (GPLv3).
#include "r36s_dyno.h"
#include <cmath>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <algorithm>
#include <cctype>
 
namespace r36sdyno {
 
static const double NaN = std::nan("");
 
const char *methodName(int m)
{
    static const char *n[] = { "Airflow", "Fuel + wideband", "Fuel / BSFC", "Acceleration" };
    return m >= 0 && m < N_METHODS ? n[m] : "?";
}
 
static std::string trim(const std::string &s)
{
    size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
}
static std::string lower(std::string s)
{
    for (char &c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}
 
double Setup::tireCalcIn() const
{
    if (tireWidth <= 0 || tireAspect <= 0 || tireRim <= 0) return 0;
    return tireRim + 2.0 * tireWidth * tireAspect / 100.0 / 25.4;
}
 
double Setup::tireDiaM() const
{
    if (tireDiaIn > 0) return tireDiaIn * 0.0254;
    if (tireCalcIn() > 0) return tireCalcIn() * 0.0254;
    std::string t;                          // "215/45R17", "215/45 r17", "P215/45ZR17" ... -> "215/45R17"
    for (char ch : tireSize) if (ch != ' ') t += ch;
    size_t d0 = t.find_first_of("0123456789");
    if (d0 == std::string::npos) return 0;
    t = t.substr(d0);
    int w = 0, a = 0; double rim = 0;
    if (std::sscanf(t.c_str(), "%d/%d%*[A-Za-z-]%lf", &w, &a, &rim) == 3 && w > 0 && a > 0 && rim > 0)
        return (rim * 25.4 + 2.0 * w * a / 100.0) / 1000.0;
    if (t.find('/') != std::string::npos) return 0;
    double inches = std::atof(t.c_str());
    return inches > 10 && inches < 60 ? inches * 0.0254 : 0;
}
 
double Setup::factor(int m) const
{
    if (coef[m] > 0) return coef[m];
    return m == FUEL_BSFC || m == ACCEL ? 1.0 : 1.25;
}
 
// ---------------------------------------------------------------- dyno_setup.txt
 
bool Setup::load(const std::string &path)
{
    std::ifstream f(path);
    if (!f) return false;
    std::string line;
    paramGraph.clear();
    while (std::getline(f, line))
    {
        line = trim(line);
        if (line.empty() || line[0] == '#') continue;
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = lower(trim(line.substr(0, eq))), v = trim(line.substr(eq + 1));
        double d = std::atof(v.c_str());
        if      (k == "cylinders") cylinders = std::max(1, (int)d);
        else if (k == "injector_cc") injCc = d;
        else if (k == "injector_rated_psi") injRatedPsi = d;
        else if (k == "base_fuel_psi") basePsi = d;
        else if (k == "latency_ms") latencyMs = d;
        else if (k == "ethanol_pct") ethanolPct = d;
        else if (k == "maf_scale") mafScale = d;
        else if (k == "maf_max_v") mafMaxV = d;
        else if (k == "bsfc") bsfc = d;
        else if (k == "drivetrain_loss_pct") drivetrainLossPct = d;
        else if (k == "weight_lb") weightLb = d;
        else if (k == "cd") cd = d;
        else if (k == "frontal_area_m2") frontalM2 = d;
        else if (k == "rolling_resistance") crr = d;
        else if (k == "col_speed") colSpeed = v;
        else if (k == "speed_source") speedSource = (int)d;
        else if (k.compare(0, 5, "gear_") == 0 && k.size() == 6 && k[5] >= '1' && k[5] <= '6') gears[k[5] - '1'] = d;
        else if (k == "final_drive") finalDrive = d;
        else if (k == "tire_size") tireSize = v;
        else if (k == "tire_width_mm") tireWidth = (int)d;
        else if (k == "tire_sidewall_pct") tireAspect = (int)d;
        else if (k == "tire_rim_in") tireRim = d;
        else if (k == "tire_diameter_in") tireDiaIn = d;
        else if (k == "gear_match_pct") gearTolPct = d;
        else if (k == "col_rpm") colRpm = v;
        else if (k == "col_throttle") colThrottle = v;
        else if (k == "col_maf") colMaf = v;
        else if (k == "col_maf_v") colMafV = v;
        else if (k == "col_idc") colIdc = v;
        else if (k == "col_pulse_width") colPw = v;
        else if (k == "col_wideband") colWideband = v;
        else if (k == "col_ethanol") colEthanol = v;
        else if (k == "col_fuel_pressure") colFuelPressure = v;
        else if (k == "trigger_pct") triggerPct = d;
        else if (k == "axis_max") axisMax = d;
        else if (k == "smoothing") smoothing = std::max(0, (int)d);
        else if (k == "main_method") mainMethod = std::min(std::max((int)d, 0), N_METHODS - 1);
        else if (k == "shown")
            for (int m = 0; m < N_METHODS; m++) shown[m] = v.find(char('0' + m)) != std::string::npos;
        else if (k == "param_graph") paramGraph.push_back(v);
        else if (k == "coef_airflow") coef[AIRFLOW] = d;
        else if (k == "coef_fuel_wideband") coef[FUEL_WB] = d;
        else if (k == "coef_fuel_bsfc") coef[FUEL_BSFC] = d;
        else if (k == "coef_acceleration") coef[ACCEL] = d;
        else if (k == "road_hp_at_50") hpAt50 = d;
        else if (k == "road_a") roadA = d;
        else if (k == "road_c") roadC = d;
        else if (k == "dyno_correction") dynoCorrection = d > 0 ? d : 1;
    }
    if (!tireSize.empty() && tireWidth <= 0 && tireDiaIn <= 0)   // older file: "215/45R17" -> 3 fields
    {
        std::string t;
        for (char ch : tireSize) if (ch != ' ') t += ch;
        size_t d0 = t.find_first_of("0123456789");
        int w = 0, a = 0; double rim = 0;
        if (d0 != std::string::npos && std::sscanf(t.c_str() + d0, "%d/%d%*[A-Za-z-]%lf", &w, &a, &rim) == 3)
            { tireWidth = w; tireAspect = a; tireRim = rim; }
        else if (d0 != std::string::npos && t.find('/') == std::string::npos)
            tireDiaIn = std::atof(t.c_str() + d0);
    }
    tireSize.clear();
    return true;
}
 
bool Setup::save(const std::string &path) const
{
    std::ofstream f(path);
    if (!f) return false;
    std::string sh;
    for (int m = 0; m < N_METHODS; m++) if (shown[m]) sh += char('0' + m);
    f << "# FastECU dyno setup (Edit > Dyno settings). Travels with the car in Send / Receive zip.\n"
      << "# Methods: 0 = Airflow, 1 = Fuel + wideband, 2 = Fuel / BSFC, 3 = Acceleration\n"
      << "cylinders = " << cylinders << "\ninjector_cc = " << injCc
      << "\ninjector_rated_psi = " << injRatedPsi << "\nbase_fuel_psi = " << basePsi
      << "\nlatency_ms = " << latencyMs << "\nethanol_pct = " << ethanolPct
      << "\nmaf_scale = " << mafScale << "\nmaf_max_v = " << mafMaxV << "\nbsfc = " << bsfc
      << "\ndrivetrain_loss_pct = " << drivetrainLossPct
      << "\nweight_lb = " << weightLb << "\ncd = " << cd << "\nfrontal_area_m2 = " << frontalM2
      << "\nrolling_resistance = " << crr << "\nspeed_source = " << speedSource
      << "\ngear_1 = " << gears[0] << "\ngear_2 = " << gears[1] << "\ngear_3 = " << gears[2]
      << "\ngear_4 = " << gears[3] << "\ngear_5 = " << gears[4] << "\ngear_6 = " << gears[5]
      << "\nfinal_drive = " << finalDrive << "\ntire_width_mm = " << tireWidth << "\ntire_sidewall_pct = " << tireAspect
      << "\ntire_rim_in = " << tireRim << "\ntire_diameter_in = " << tireDiaIn << "\ngear_match_pct = " << gearTolPct
      << "\ncol_rpm = " << colRpm << "\ncol_throttle = " << colThrottle << "\ncol_maf = " << colMaf
      << "\ncol_maf_v = " << colMafV << "\ncol_idc = " << colIdc << "\ncol_pulse_width = " << colPw
      << "\ncol_wideband = " << colWideband << "\ncol_ethanol = " << colEthanol
      << "\ncol_fuel_pressure = " << colFuelPressure << "\ncol_speed = " << colSpeed
      << "\ntrigger_pct = " << triggerPct << "\naxis_max = " << axisMax << "\nsmoothing = " << smoothing
      << "\nmain_method = " << mainMethod << "\nshown = " << sh << "\n";
    for (const std::string &p : paramGraph) f << "param_graph = " << p << "\n";
    f << "# Calibration (Dyno Calibrator or by hand; 0 = not calibrated)\n"
      << "coef_airflow = " << coef[AIRFLOW] << "\ncoef_fuel_wideband = " << coef[FUEL_WB]
      << "\ncoef_fuel_bsfc = " << coef[FUEL_BSFC] << "\ncoef_acceleration = " << coef[ACCEL]
      << "\nroad_hp_at_50 = " << hpAt50
      << "\nroad_a = " << roadA << "\nroad_c = " << roadC << "\ndyno_correction = " << dynoCorrection << "\n";
    return (bool)f;
}
 
// Fill empty pickers from the log's names (RomRaider, FastECU and Arduino names)
void Setup::guessColumns(const std::vector<std::string> &names)
{
    auto pick = [&](std::string &col, std::initializer_list<const char *> wants, const char *avoid = nullptr) {
        if (!col.empty()) return;
        for (const char *w : wants)
            for (const std::string &n : names)
            {
                std::string l = lower(n);
                if (l.find(w) != std::string::npos && !(avoid && l.find(avoid) != std::string::npos))
                    { col = n; return; }
            }
    };
    pick(colRpm, { "engine speed" });
    pick(colThrottle, { "throttle opening", "throttle", "accelerator" });
    pick(colMafV, { "sensor voltage", "air flow sensor voltage", "maf voltage" });
    pick(colMaf, { "mass airflow (g/s)", "mass air flow", "mass airflow" }, "voltage");
    pick(colIdc, { "injector duty" });
    if (colIdc.empty()) pick(colPw, { "pulse width" });
    pick(colWideband, { "wideband" });
    pick(colEthanol, { "ethanol" });
    pick(colFuelPressure, { "fuel pressure" });
    pick(colSpeed, { "speed (arduino)", "vehicle speed" });
}
 
// ---------------------------------------------------------------- log
 
int Log::col(const std::string &name) const
{
    if (name.empty()) return -1;
    for (size_t i = 0; i < names.size(); i++) if (names[i] == name) return (int)i;
    std::string l = lower(name);
    for (size_t i = 0; i < names.size(); i++) if (lower(names[i]) == l) return (int)i;
    return -1;
}
 
bool Log::loadCsv(const std::string &path)
{
    std::ifstream f(path);
    if (!f) return false;
    std::string line;
    names.clear(); rows.clear();
    if (!std::getline(f, line)) return false;
    std::stringstream hs(line);
    for (std::string c; std::getline(hs, c, ',');) { c = trim(c); if (!c.empty()) names.push_back(c); }
    const bool timeFirst = !names.empty() && lower(names[0]).compare(0, 4, "time") == 0;
    while (std::getline(f, line))
    {
        if (trim(line).empty()) continue;
        std::vector<double> r(names.size(), NaN);
        std::stringstream ls(line);
        std::string c;
        for (size_t i = 0; i < names.size() && std::getline(ls, c, ','); i++)
        {
            c = trim(c);
            char *end = nullptr;
            double d = std::strtod(c.c_str(), &end);
            if (!c.empty() && end && *end == 0) r[i] = d;
        }
        if (timeFirst) time.push_back(r[0]);
        rows.push_back(r);
    }
    return true;
}
 
// ---------------------------------------------------------------- the math
 
static double val(const Log &l, int row, int c) { return c < 0 ? NaN : l.rows[row][c]; }
 
std::string hpLabel(const Setup &s, int m)
{
    if (m == ACCEL && s.drivetrainLossPct <= 0) return "WHP (from acceleration)";
    if (m != ACCEL && !s.calibrated(m)) return "Estimated HP (not calibrated)";
    if (s.drivetrainLossPct > 0)
    {
        char b[64];
        std::snprintf(b, sizeof b, "Crank HP (est., %g%% loss)", s.drivetrainLossPct);
        return b;
    }
    return "WHP";
}
 
std::vector<Pull> findPulls(const Log &log, const Setup &s0, int minRows)
{
    Setup s = s0;
    s.guessColumns(log.names);
    const int cR = log.col(s.colRpm), cT = log.col(s.colThrottle), cM = log.col(s.colMaf),
              cMV = log.col(s.colMafV), cI = log.col(s.colIdc), cP = log.col(s.colPw),
              cW = log.col(s.colWideband), cE = log.col(s.colEthanol), cF = log.col(s.colFuelPressure),
              cS = log.col(s.colSpeed);
    // time in seconds: the log's time column, ms when its steps are big (RomRaider "Time (msec)")
    std::vector<double> tsec;
    if (log.time.size() == log.rows.size() && log.rows.size() > 2)
    {
        std::vector<double> dt;
        for (size_t i = 1; i < log.time.size(); i++) dt.push_back(log.time[i] - log.time[i - 1]);
        std::sort(dt.begin(), dt.end());
        const double scale = dt[dt.size() / 2] > 20 ? 0.001 : 1.0;
        for (double t : log.time) tsec.push_back(t * scale);
    }
    const bool accelOk = s.weightLb > 0 && cS >= 0 && !tsec.empty();
    const double kmh = lower(s.colSpeed).find("km") != std::string::npos ? 1.0 / 3.6 : 0.44704;   // -> m/s
    std::vector<Pull> out;
    if (cR < 0 || cT < 0) return out;
 
    // wideband column all zeros / empty (unplugged)? -> no Fuel + wideband
    bool wbOk = false;
    if (cW >= 0)
        for (size_t i = 0; i < log.rows.size() && !wbOk; i++) { double w = log.rows[i][cW]; wbOk = w == w && w > 0.5; }
 
    // 1. the row ranges
    std::vector<std::pair<int, int>> ranges;
    int start = -1;
    const int n = (int)log.rows.size();
    for (int i = 0; i <= n; i++)
    {
        double t = i < n ? val(log, i, cT) : NaN;
        bool on = t == t && t >= s.triggerPct;
        if (on && start >= 0 && val(log, i, cR) < val(log, i - 1, cR) - 300) on = false;   // shift
        if (on && start < 0) start = i;
        else if (!on && start >= 0)
        {
            int last = i - 1;
            if (last - start + 1 >= minRows && val(log, last, cR) - val(log, start, cR) >= 500)
                ranges.push_back({ start, last });
            start = on ? i : -1;
        }
    }
 
    // 2. HP per row and method
    for (auto rg : ranges)
    {
        Pull p;
        p.firstRow = rg.first; p.lastRow = rg.second;
        std::vector<Point> raw;
        for (int i = rg.first; i <= rg.second; i++)
        {
            Point pt{};
            pt.rpm = val(log, i, cR);
            for (int m = 0; m < N_METHODS; m++) pt.hp[m] = NaN;
            // Airflow
            double maf = val(log, i, cM);
            if (maf == maf) { pt.hp[AIRFLOW] = maf * s.mafScale * s.factor(AIRFLOW); p.has[AIRFLOW] = true; }
            double mv = val(log, i, cMV);
            pt.mafAtMax = mv == mv && mv >= s.mafMaxV;
            // Fuel flow (g/s)
            double eth = val(log, i, cE);
            double e = std::min(std::max((eth == eth ? eth : s.ethanolPct) / 100.0, 0.0), 1.0);
            double cycleMs = 120000.0 / std::max(1.0, pt.rpm), duty = NaN;
            double idc = val(log, i, cI), pw = val(log, i, cP);
            if (idc == idc) duty = idc / 100.0 - s.latencyMs / cycleMs;
            else if (pw == pw) duty = (pw - s.latencyMs) / cycleMs;
            if (duty == duty)
            {
                duty = std::max(0.0, duty);
                double fp = val(log, i, cF), psi = fp == fp && fp > 5 ? fp : s.basePsi;
                double cc = s.injCc * std::sqrt(psi / s.injRatedPsi);
                double dens = 0.745 * (1 - e) + 0.789 * e;            // g/cc
                double fuel = s.cylinders * cc * duty * dens / 60.0;  // g/s
                double w = val(log, i, cW);
                if (wbOk && w == w && w > 0.5)
                {
                    double lambda = w < 2 ? w : w / 14.7;            // gas-scale AFR or lambda
                    double stoich = 14.7 * (1 - e) + 9.0 * e;
                    pt.hp[FUEL_WB] = fuel * lambda * stoich * s.factor(FUEL_WB);
                    p.has[FUEL_WB] = true;
                }
                double bsfc = s.bsfc > 0 ? s.bsfc : 0.60 + 0.30 * e;  // lb/hp/hr
                pt.hp[FUEL_BSFC] = fuel * 3600.0 / 453.6 / bsfc * s.factor(FUEL_BSFC);
                p.has[FUEL_BSFC] = true;
            }
            if (s.drivetrainLossPct > 0)
                for (int m = 0; m < N_METHODS; m++) pt.hp[m] /= (1 - s.drivetrainLossPct / 100.0);
            raw.push_back(pt);
        }
        // Acceleration: speed smoothed by a straight-line fit over +-k rows -> speed + acceleration
        if (accelOk)
        {
            // window in TIME, not rows: logs run 3 to 15+ rows a second. +-1.0 s, +0.15 s per smoothing step
            const double hw = 1.0 + 0.15 * s.smoothing;
            const double mass = s.weightLb * 0.45359, rho = 1.2, g = 9.81;
            // speed per row in m/s: logged, or from rpm in the gear it is locked in
            const int n0 = rg.first, nn0 = rg.second - rg.first + 1;
            std::vector<double> spd(nn0, NaN);
            for (int i = 0; i < nn0; i++) { double v = val(log, n0 + i, cS); if (v == v) spd[i] = v * kmh; }
            const double dia = s.tireDiaM();
            std::vector<char> mode(nn0, 0);   // 1 = speed from rpm (locked in the gear), 0 = logged speed
            if ((s.speedSource == 1 || s.speedSource == 2) && s.finalDrive > 0 && dia > 0)
            {
                // the gear: the one whose rpm speed is closest to the logged speed on most rows
                int count[7] = { 0, 0, 0, 0, 0, 0, 0 };
                for (int i = 0; i < nn0; i++)
                {
                    const double rpm = val(log, n0 + i, cR);
                    if (!(spd[i] > 0) || !(rpm > 300)) continue;
                    int bestG = 0; double bestE = 1e9;
                    for (int gi = 0; gi < 6; gi++)
                    {
                        if (s.gears[gi] <= 0) continue;
                        const double vg = rpm / (s.gears[gi] * s.finalDrive) / 60.0 * 3.14159265 * dia;
                        const double e = std::fabs(spd[i] / vg - 1);
                        if (e < bestE) { bestE = e; bestG = gi + 1; }
                    }
                    if (bestG) count[bestG]++;
                }
                int best = 0;
                for (int gi = 1; gi <= 6; gi++) if (count[gi] > count[best]) best = gi;
                if (best > 0)
                {
                    p.gear = best;
                    // logged / rpm speed per row; its median = the speedometer's own error
                    std::vector<double> rs(nn0, NaN), ratio;
                    for (int i = 0; i < nn0; i++)
                    {
                        rs[i] = val(log, n0 + i, cR) / (s.gears[best - 1] * s.finalDrive) / 60.0 * 3.14159265 * dia;
                        if (spd[i] > 0 && rs[i] > 0) ratio.push_back(spd[i] / rs[i]);
                    }
                    std::sort(ratio.begin(), ratio.end());
                    const double med = ratio.empty() ? 1.0 : ratio[ratio.size() / 2];
                    // rpm gives the SHAPE (smooth), the logged speed the SCALE: a wrong tire size or a
                    // speedometer error can't make the HP jump between speed sources
                    for (int i = 0; i < nn0; i++) rs[i] *= med;
                    // locked from the first row where it matches and keeps matching (70% of the rest):
                    // from there on speed = rpm in the gear (smooth); before it = slip / lag, logged speed
                    std::vector<char> ok(nn0, 0);
                    for (int i = 0; i < nn0; i++)
                        ok[i] = spd[i] > 0 && rs[i] > 0 && std::fabs(spd[i] / rs[i] - 1) <= s.gearTolPct / 100.0;
                    int start = s.speedSource == 2 ? 0 : nn0;   // 2 = clutch holds: rpm speed for the whole pull
                    for (int i = 0; i < nn0 && start == nn0; i++)
                    {
                        if (!ok[i]) continue;
                        int good = 0;
                        for (int j = i; j < nn0; j++) good += ok[j];
                        if (good >= 0.7 * (nn0 - i)) start = i;
                    }
                    int slipRows = 0;
                    for (int i = 0; i < nn0; i++)
                    {
                        if (i >= start && rs[i] > 0) { spd[i] = rs[i]; mode[i] = 1; }
                        else { raw[i].slip = true; slipRows++; }
                    }
                    char b[200];
                    char off[64] = "";
                    if (std::fabs(med - 1) > 0.03)
                        std::snprintf(off, sizeof off, " (speed %+.0f%% vs gears / tire)", (med - 1) * 100);
                    std::snprintf(b, sizeof b, "gear %d%s, speed from rpm%s", best, off,
                                  slipRows ? "; not locked in part (slip / speed lag?): logged speed there, dotted" : "");
                    p.note = b;
                }
                else
                    p.note = "no gear matched speed / rpm: logged speed used";
            }
            for (int i = rg.first; i <= rg.second; i++)
            {
                int a = i, b = i;
                while (a > rg.first && tsec[i] - tsec[a - 1] <= hw) a--;
                while (b < rg.second && tsec[b + 1] - tsec[i] <= hw) b++;
                double mt = 0, mv = 0; int nn = 0;
                const char md = mode[i - n0];
                for (int j = a; j <= b; j++) { double v = spd[j - n0]; if (v == v && mode[j - n0] == md) { mt += tsec[j]; mv += v; nn++; } }
                if (nn < 3) continue;
                mt /= nn; mv /= nn;
                double sxy = 0, sxx = 0;
                for (int j = a; j <= b; j++) { double v = spd[j - n0]; if (v == v && mode[j - n0] == md) { sxy += (tsec[j] - mt) * (v - mv); sxx += (tsec[j] - mt) * (tsec[j] - mt); } }
                if (sxx <= 0) continue;
                const double acc = sxy / sxx, v = mv + acc * (tsec[i] - mt);
                double w = mass * acc * v + 0.5 * rho * s.cd * s.frontalM2 * v * v * v + s.crr * mass * g * v;
                double hp = w / 745.7 * s.factor(ACCEL);
                if (s.drivetrainLossPct > 0) hp /= (1 - s.drivetrainLossPct / 100.0);
                raw[i - rg.first].hp[ACCEL] = hp;
                p.has[ACCEL] = true;
            }
        }
        if (cW >= 0 && !wbOk) p.note += std::string(p.note.empty() ? "" : "; ") + "wideband column is all zeros: Fuel / BSFC used instead";
        // 3. smooth (+/- smoothing rows), torque
        for (size_t i = 0; i < raw.size(); i++)
        {
            Point pt = raw[i];
            for (int m = 0; m < N_METHODS; m++)
            {
                double sum = 0; int k = 0;
                for (int j = (int)i - s.smoothing; j <= (int)i + s.smoothing; j++)
                    if (j >= 0 && j < (int)raw.size() && raw[j].hp[m] == raw[j].hp[m]) { sum += raw[j].hp[m]; k++; }
                pt.hp[m] = k ? sum / k : NaN;
                pt.tq[m] = pt.rpm > 0 ? pt.hp[m] * 5252.0 / pt.rpm : NaN;
            }
            p.pts.push_back(pt);
        }
        p.rpmLo = raw.front().rpm; p.rpmHi = raw.front().rpm;
        for (const Point &pt : raw) { p.rpmLo = std::min(p.rpmLo, pt.rpm); p.rpmHi = std::max(p.rpmHi, pt.rpm); }
        out.push_back(p);
    }
    return out;
}
 
} // namespace r36sdyno
 