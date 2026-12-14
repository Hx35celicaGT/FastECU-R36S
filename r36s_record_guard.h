// R36S: recording guard. While a CSV log is recording, windows that wait for an answer (Logger
// Setup, Set value, Settings, Save calibration as, the CSV viewer's windows ...) do not open: the
// logging read cannot run while such a window is open, so the ECU replies pile up and are then
// written in a rush with the wrong times. The window closes again at once (its code sees a normal
// Cancel) and the status bar flashes red: "Stop CSV recording to make changes".
// Message boxes still open (FastECU's own warnings and questions). Without a CSV (gauges only)
// nothing is blocked.
// Part of FastECU-R36S (see CHANGES-R36S.md). Original FastECU: GPLv3.
#pragma once

#include <functional>

class QMainWindow;

// Call once from the MainWindow constructor. isRecording: true while a CSV is being written.
void r36sRecordGuardInstall(QMainWindow *mainWindow, std::function<bool()> isRecording);
