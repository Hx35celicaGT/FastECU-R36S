# FastECU-R36S changes

FastECU-R36S is an unofficial port of [FastECU](https://github.com/miikasyvanen/fastecu-oem)
to the R36S handheld running [Arch R](https://github.com/archr-linux/Arch-R).
It is based on upstream commit `d7198f1` ("Cleanup.", 2026-07-25).

Every modified source file starts with a notice saying it was modified, by whom and when,
as GPLv3 section 5(a) requires. Changed code is marked with `// R36S:` comments.

## Modified files

| File | What changed |
|---|---|
| `log_operations_ssm.cpp` | Most of the port: corrected math for logged values; logging fixes; `log_setup.txt` in `FastECU-Files` chooses what is shown and logged; "Log values" window with warning limits and math channels; full-screen 6-box live panel with min/max; switch logging; RomRaider extended parameters (`ecuparam`) matched by ECU ID; Arduino Nano as an extra log device (talks to the FTDI chip directly when the kernel has no serial driver); CSV written to the card about once a second; CSV viewer with live graph (desktop 2); D-pad friendly "Set value" window; pointer that hides when not in use; L1/R1 desktops; 3D graph turned with drag or arrow keys; 2D/3D graph crosshair, zoom and readout; A acts on the calibration list while the pointer is hidden; Help > Controls (PC / R36S) page. |
| `mainwindow.cpp`, `mainwindow.h` | Layout for the 640 x 480 screen: 6-box panel (2 across, 3 down), status bar kept on screen, narrower left panel, long ECU text no longer widens the window, centred splash; L1/R1 desktop switching; buttons ignored while a ROM read/write runs; map window menu (Copy Table, Paste Table, Send To Graph); calibration list D-pad (Right/Left open/close categories, Y opens, A ticks/unticks, keeps its place); F6-F9 run Send To Graph / Copy Table on the map in front; Help > Controls menu item; Auto toolbar icon size. |
| `menu_actions.cpp` | Copy/Paste Table and Send To Graph; guards so Logging/CSV/Connect/Disconnect can't be triggered during a ROM read/write; "Set value" uses the D-pad window and accepts `=value`; `log_setup.txt` is re-read when Logging starts; CSV status box; tapping a ticked map always closes it (and frees it). |
| `file_actions.cpp`, `file_actions.h` | Reads RomRaider extended parameters, storage type and endianness. |
| `logbox.cpp` | Minimum font sizes so labels stay readable on the small screen. |
| `calibration_treewidget.cpp` | The Calibration Data list takes the D-pad after it is tapped; clear blue highlight on the selected item. |
| `settings.cpp` | Settings window fits the 640 x 480 screen; toolbar icon size can be Auto (13 on a small screen, 32 on a PC). |
| `config/fastecu.cfg` | Toolbar icon size defaults to Auto. |
| `main.cpp` | A ROM file given on the command line opens at start (Tune Manager "Open in FastECU", Open With); crash note (function chain to stderr). |
| `serial_port/J2534_linux.cpp`, `serial_port/J2534_linux.h` | Tactrix (OpenPort 2.0) on Linux: all waiting bytes read at once; 2.5 mm AUX jack (LM-2, ECF-1, AEM); a read gives up only between ECU replies, with a 1 s stop, and never writes past its buffer (no more lost rows on long K-line lists). |
| `serial_port/serial_port_actions.cpp` / `.h`, `serial_port/serial_port_actions_direct.cpp` / `.h` | Tactrix 2.5 mm AUX jack open / read / close; an OpenPort is never tried as a plain serial cable; the J2534 object is replaced safely (no crash on Disconnect / Refresh); no log line for empty reads. |
| `calibration_treewidget.h` | Calibration list folders (e.g. "Vmod") stay open while FastECU runs. |
| `FastECU.pro` | R36S files added (r36s_dyno, r36s_flash_record, r36s_record_guard); -rdynamic for the crash note. |
| `log_operations_ssm.cpp` (since 11-14) | CSV viewer: math channels shared with Logger Setup + math builder; Edit menu, View values, quick views, table view (Send To CSV Viewer), Formula file per ECU ID and ECU ID in CSV names, number box; Innovate ECF-1 and AEM on the Tactrix AUX; dyno (Edit > Dyno pulls / Dyno view / Dyno settings, Ctrl+D, FN + D-pad up); PC windows for the CSV viewer and 2D/3D. |
| `menu_actions.cpp`, `mainwindow.cpp`, `mainwindow.h` (since 11-15) | Set value fixes (static-label tables, float writes, rounding, 16/32-bit byte order); inc/dec limits and step sizes; map cell colours; calibration list folders; Save calibration as (ID_revision_date_time); Undo map edits (Ctrl+Z / FN+Select); Send To CSV Viewer (F8). |

## Added files

| Path | Purpose |
|---|---|
| `r36s/` | Launcher, packaging script, tester README and build notes for the R36S. |
| `r36s/FastECU-Files/`, `r36s/fastecu.cfg.template` | Folder layout for ROMs, definitions and datalogs, and first-start settings pointing FastECU at it. |
| `r36s/gamepad_mouse/` | Turns the R36S buttons and sticks into a mouse and keyboard for FastECU. |
| `r36s_dyno.h`, `r36s_dyno.cpp` | Dyno engine (plain C++11, no Qt): finds full-throttle pulls, HP / torque by Airflow, Fuel + wideband, Fuel / BSFC and Acceleration; reads / writes `dyno_setup.txt` in the car's folder. |
| `r36s_flash_record.h`, `r36s_flash_record.cpp` | Flash record: one line in the car's `flash_history.txt` after every ROM flash / read (result, ECU ID, file, md5, size, ROM ID). |
| `r36s_record_guard.h`, `r36s_record_guard.cpp` | Recording guard: while a CSV records, windows that wait for an answer don't open; the status bar flashes red. |
| `ecureader/` | ecuReader: reads codes (Subaru SSM, OBD2 + freeze frame) and learned values (IAM, A/F learning, knock table) for Tune Manager's Read ECU / Build Tune Report. Read only. |
| `tunemanager/` | Tune Manager: car projects (ROMs, logs, notes, picture), switching cars / None, Internal / Custom definitions per car, Read ECU and Build Tune Report (with ecuReader), Data Transfer screen (USB stick or phone / PC: tune report, receive zip, definitions, tuning files, whole card, device report), Settings screen on the R36S. | car projects (ROMs, logs, notes, picture), switching cars / None, Data Transfer screen (Send / Receive zip, tuning, definitions, whole card, device report), Settings screen on the R36S. |
| `ramholetool/`, `RamHoleTool.sh` | RAM Hole Finder: free-RAM test on the R36S (Ports), results sent as a zip over USB. |
| `tools/ramtest/` | ramtest_pc: the PC side of the RAM test (Python). |
| `r36s/TuneManager.sh`, `r36s/Settings.sh`, `r36s/ShutDown.sh`, `r36s/Voryn.sh` | Ports menu launchers (CPU lock in each). |
| `r36s/fastecu-transfer.sh` | All USB transfers (zip send / receive, tuning, definitions, whole card); finishes a transfer left on after a power-off. |
| `r36s/r36s-settings.sh`, `r36s/r36s-report.sh` | Settings (volume, brightness, music, pointer speed, CPU limit ...) and the device report (start / end / transfer history). |
| `r36s/vtkbd/` | Turns the console keyboard off so button presses don't print text between screens. |
| `r36s/add-menu-entries.sh`, `r36s/remove-old-transfer-entries.sh` | Ports menu (gamelist) set-up and removal of the old transfer entries. |
| `r36s/progman/`, `r36s/ProgramManager.sh`, `r36s/make-package-ini.sh` | Program Manager (Ports): installs / updates / removes the programs from the Programs zip on a USB stick, backup to the stick first, Restore backup; static C++, no Qt. make-package-ini.sh writes the zip's package.ini (every file + sha256). |
| `CHANGES-R36S.md` | This file. |
| `.github/ISSUE_TEMPLATE/` | Test report form. |

## History

The full history is in the git log (`git log d7198f1..`). In short:

| Date | Change |
|---|---|
| 2026-09-28 | Port baseline: screen layout, logging fixes, log setup file, Log values window. |
| 2026-09-30 to 10-02 | Arduino Nano log device; status bar and CSV box; Set value window; L1/R1 desktops. |
| 2026-10-03 | CSV viewer on desktop 2; pointer hides when not in use. |
| 2026-10-06 | `FASTECU_FILES` sets the Files folder. |
| 2026-10-21 | Copy/Paste Table, Send To Graph; turn the 3D graph. |
| 2026-10-22 | Warning limits and math channels in Log values; live CSV graph; packaging for testers (`r36s/`). |
| 2026-10-24 | Settings dialog fits 640x480, toolbar icon size Auto (13 on R36S, 32 on PC); 2D/3D graph crosshair, zoom and readout; calibration list D-pad (A ticks/unticks, Y opens, blue highlight, keeps its place); tapping a ticked map closes it; F6-F9 / FN + D-pad send to graph and Copy Table; Help > Controls (PC / R36S); gamepad_mouse FN + D-pad. |
| 2026-10-25 | Tester config template: toolbar icon size Auto. |
| 2026-11-04 to 11-05 | Arduino: `arduino_channels.txt` fallback for the isolated port, CH340 support; Arduino values listed after ECU values. |
| 2026-11-06 to 11-07 | Logging freeze fix (Tactrix resync, gentler Nano reads); Tactrix jack: LM-2 logging, `logging_state` guard. |
| 2026-11-11 | Tactrix read takes all waiting bytes at once (R36S logging lag). |
| 2026-11-14 to 11-17 | CSV page line between graphs; Set value fixes (static-label tables, float writes, rounding, 16/32-bit byte order); map cell colours; inc/dec limits and step sizes; calibration list folders; Logger Setup External tab (USB + Tactrix AUX), AEM, log setups, key hints; Arduino direct-read status. |
| 2026-11-18 | CSV viewer math channels shared with Logger Setup; math builder. |
| 2026-11-19 | CSV viewer Edit menu + View values; Save calibration as (ID_revision_date_time, on-screen keyboard); Undo map edits (Ctrl+Z / FN+Select, gamepad_mouse); CSV viewer table view (Send To CSV Viewer F8, dot, trail, readout). |
| 2026-11-20 | Formula file per ECU ID; ECU ID in CSV names; number box for warning limits and math numbers; quick views keep their own table on/off; F7 = Send To 2D/3D Graph. |
| 2026-11-21 | Innovate ECF-1; setups load their quick views / hidden values; FastECU.sh keeps button presses off the console. |
| 2026-11-22 | Log folder setting kept (`logfiles_directory`). |
| 2026-11-23 | Tune Manager (car projects, switching, None, Tunes / Logs, Open in FastECU, R36S mode); ROM from the command line; console keyboard off (vtkbd); transfers follow the Tune Manager car; Definitions transfer. |
| 2026-11-25 | PC: CSV viewer and 2D/3D as normal windows; Tune Manager Data Transfer screen (zip send / receive), transfers leave the Ports menu; Settings + Shut Down in Ports, CPU lock in every launcher, pointer speed + stick calibration live, menu music preview; volume and brightness kept. |
| 2026-11-26 | Device report (history, Send report, report in Send zip); dyno engine; Edit > Dyno pulls in this log; Edit > Dyno view. |
| 2026-11-27 | Dyno settings window, Ctrl+D, FN + D-pad up; palette colours like the CSV viewer; Acceleration method (wheel HP from speed), car settings, time-based smoothing; speed from gear ratios; tire width / sidewall / rim. |
| 2026-11-28 | Quiet build (no warnings from `log_operations_ssm.cpp`); unused Open-other CSV code removed. |
| 2026-11-29 | 2D/3D no longer off centre on the R36S (long CSV viewer top line widened the desktops window); CSV viewer FN+R1 = next quick view, FN+L1 = Dyno view on / off; calibration list Y opens and closes maps; Help > Controls up to date. |
| 2026-12-03 | Dark theme: gauge min / max, unit and border follow the theme; Tune Manager opens at the active car. |
| 2026-12-04 | Logging: warning alarm when a box turns red (warning_alarm.wav), repeated every 1 s while it stays red. |
| 2026-12-07 | RAM Hole Finder (`ramholetool/`, new program): free-RAM test on the R36S with USB zip transfer and a CPU cap; `tools/ramtest/` ramtest_pc 1.1 for the PC side. |
| 2026-12-11 | Disconnect stops Logging / Log to CSV first (stop read sent, 6 boxes hidden); no crash from the interface being replaced while a timer ran (Disconnect with gauges, Refresh); Connect skips left-over logging frames (no more ECU ID 3F8000..); no log line for empty reads |
| 2026-12-11 | Connect: Tactrix check tried 3 times, an OpenPort is never tried as a plain serial cable (the silent yellow -> red fails); Refresh picks the Tactrix port by itself; a failed Connect shows why (no Tactrix / no ECU) with Try again (Y) / Cancel (B); Connect with Logging still on (Tactrix pulled while logging) stops Logging first, CSV saved |
| 2026-12-11 | Start = connect if needed + 6 boxes + CSV, Start again = all off (CSV saved); FN+Start = 6 boxes only, FN+Start while logging = CSV on / off; nothing left ticked after a failed Connect. |
| 2026-12-11 | CSV viewer quick views save as you go (next view, Quick views..., closing the viewer, quit, Save / Open setup); each quick view holds its own sent table this session (F8 goes to the view on screen); rename keeps it, values not in the log on screen are kept in the view. |
| 2026-12-11 | Tune Manager: an example folder without car.ini is not listed as an owner; Internal / Custom definitions per car (EcuFlash folder, RomRaider files, logger), recorded in car.ini; Custom definitions travel in the car zip. |
| 2026-12-12 | Record = connect + 6 boxes + CSV, Logging (play) = 6 boxes only; R36S Start = record, FN+Start = Logging (gamepad_mouse); an unplugged Tactrix is found within 1 s: disconnected the normal way (status red, CSV saved). |
| 2026-12-12 | Key off while logging (no ECU reply for 3 s): disconnected the normal way, CSV saved, status yellow "ECU not answering (key off?)". |
| 2026-12-12 | Key-off check pauses while a window (Logger Setup, message) is open, so changing gauges no longer turns the status yellow. |
| 2026-12-12 | ECU quiet for 3 s while logging: yellow "ECU not answering" notice only (nothing stops, back to green when it answers); time in a window (Logger Setup) doesn't count, so changing gauges no longer turns it yellow. Replaces the key-off disconnect. |
| 2026-12-12 | Changing gauges while logging restarts Logging with the new list (gauges stay up and live, a recording CSV goes on in a new file); while "ECU not answering" (yellow) the values are asked for again every 3 s, and when the ECU answers it goes green, the gauges go live and a recording CSV goes on in a new file. |
| 2026-12-12 | Connect stops a still-streaming ECU first (A8 00, leftovers thrown away) and only accepts a real init reply (80 f0 10 LL ff, LL >= 40), so Connect after the Tactrix USB was pulled while logging no longer gets a wrong ECU ID / lost gauges. |
| 2026-12-12 | Record (R36S Start, Ctrl+L) while recording = all off, CSV saved (was CSV off only); while 6 boxes only = CSV on. Crash note: a crash writes the function chain to stderr (end of fastecu-debug.log on the R36S); -rdynamic for the names. |
| 2026-12-13 | ecuReader 0.1 (new program, ecureader/): Reads learned values (warm run count, IAM, A/F A-D, knock table), Subaru codes (SSM) and OBD2 codes + freeze frame (CAN, K-line fallback). Read only. All addresses from the car's logger file and ROM definition. Run by hand for now; Tune Manager later. |
| 2026-12-13 | Tune Manager: Read ECU button (tm_report.h/.cpp, tm_window, .pro): Black screen running ecuReader: [Codes] (Subaru + OBD2 codes, freeze frame) and [Learning] (warm runs, IAM, A/F A-D, knock table). Step lines with %, [Try again] when no Tactrix / no ECU. Read only. Newest line kept in view; PC ignores mouse clicks. Finds ecuReader next to the app (R36S, through the loader) or in ecureader/build (PC). Stage 1 of the Tune Report. |
| 2026-12-13 | Tune Manager: Build Tune Report replaces Send zip (tm_report, tm_core, tm_zip, tm_transfer, tm_window): Black screen: [Ready] (ecuReader --report) / [Skip] / [Cancel], then [Zip] (at most 15 MB: everything but logs, then logs newest first; the rest listed in tune_report/not_in_this_zip.txt) or [Full]. Zip = the car + <car>/tune_report/ + device report; _TuneReport in the name when the ECU was read; tune_report/ that came back is never resent. R36S: Data Transfer row, "unplug the OBD cable" step, then the FASTECU drive. PC: the Send zip button. Zip progress %. Mouse pointer hidden on the R36S ECU screens. |
| 2026-12-14 | Flash record: r36s_flash_record.h/.cpp (new), mainwindow.cpp, FastECU.pro: <car>/flash_history.txt: one line after every ROM flash / read (date, ok / failed from the module's own message box, ECU ID from its log, file, md5 of the bytes written, size, ROM ID). Test write and a cancel before the ECU answers write nothing. A different ECU ID than the record's last one: warning + note. |
| 2026-12-14 | ecuReader 0.2 (ecureader/er_defs, main.cpp): Knock-table labels from the last good flash in flash_history.txt, else the newest date in the ROM file names, else file dates. report.txt: ROM ID with its file and why, last flash + same-bytes check, what reset learning, last 5 record lines. Plain wording for the table count; axes on their own lines; "no Tactrix found" without "()"; learned_raw.txt counted. |
| 2026-12-14 | Tune Manager: Receive zip merges flash_history.txt (tm_core.cpp): Lines from both sides, oldest first, each once; a flash on this device after its last zip is kept (noted in the result). |
| 2026-12-14 | K-line logging: no more lost rows on long lists (serial_port/J2534_linux.cpp, log_operations_ssm.cpp): The Tactrix read gave up after 100 ms when an AUX jack frame came in, even halfway through an ECU reply, so long replies (over ~41 data bytes) lost their first 32-byte pieces and 10-60 % of the rows. It now gives up only between replies (1 s hard stop). The logger also joins the pieces into whole, checksum-checked frames. PC, 61-byte list: 40 % missed before, 0 % after. |
| 2026-12-14 | Logger Setup data meter (log_operations_ssm.cpp): Shows the ECU data per row and rows a second as you pick values (4-byte values count 4, switches by address). Green up to 45 bytes, orange past it (slower rows, nothing lost). |
| 2026-12-14 | Tune Manager pointer (tunemanager/tm_report.h/.cpp): The mouse pointer is hidden while Read ECU / Build Tune Report is open and comes back when it closes. |
| 2026-12-14 | Recording guard: r36s_record_guard.h/.cpp (new), mainwindow.cpp, FastECU.pro; Tactrix read guards (serial_port/J2534_linux.cpp): While a CSV records, windows that wait for an answer (Logger Setup, Set value, Settings, CSV viewer windows ...) don't open; the status bar flashes red "Stop CSV recording to make changes". Such a window stopped the logging read, and the waiting replies were then written in a rush with the wrong times. Message boxes, gauges, desktops, CSV live view, Record/Stop, Disconnect and quit still work; gauges only (no CSV) blocks nothing. Tactrix read: 1 s stop checked every loop, a reply never written past its buffer. |
| 2026-12-14 | Recording guard, part 2 (r36s_record_guard.h/.cpp, mainwindow.cpp): A blocked window is never put on the screen (it flashed up on the R36S); while a CSV records Logger Setup is not built at all, only the red flash (building it held up the logging read on Purple). |
| 2026-12-14 | Menus (log_operations_ssm.cpp: r36sDeskMenuBar, desktop switcher): CSV / 2D/3D desktops: Help did not close when its title was clicked again and the D-pad got stuck on it; every menu of that bar now closes on a click on its own title, and Left / Right closes it and opens the next one (wraps round). All windows: L1 / R1 with a menu open closes it and switches the desktop (it moved the menu's highlight before). |
| 2026-12-14 | Tune Manager: USB stick Save / Load (new tm_usb; tm_transfer, tm_window, tm_report, .pro): Data Transfer: Build Tune Report, Send report and Receive zip ask "USB stick / Phone / PC". The stick is found where Arch R mounts it (/var/media); a save writes .tmp, syncs, reads it back from the stick and compares, renames, unmounts, then "Safe to remove". The R36S replaces only the zip it wrote last time of the same kind (.usb-written.txt). Load lists the car zips on the stick's top level (one: ask; several: pick); a loaded zip is deleted from the stick, a refused one stays. |
| 2026-12-15 | Tune Manager: Definitions from the USB stick (tm_core, tm_transfer): Data Transfer > Definitions asks "USB stick / Phone / PC". USB stick: a definitions zip (definitions/ at the top with .xml files) replaces all of FastECU-Files/definitions; a backup of the old ones goes on the stick first (Definitions-backup_<unit>_<date>.zip, only the newest kept; load it the same way to go back), the old folder also goes to the Recycle-Bin; the loaded zip is removed from the stick. Cars' own definitions are not touched. Also: no menu flash before Build Tune Report's "Where to?". |
| 2026-12-15 | Program Manager (new r36s/progman/, ProgramManager.sh, make-package-ini.sh; make-release.sh): a new Ports entry that installs / updates / removes the programs from the Programs zip on a USB stick, backup to the stick first, Restore backup; static, no Qt. make-release.sh: ecuReader, RamHole Tool, Program Manager and package.ini in the zip. |
| 2026-12-15 | Program Manager fixes (ProgramManager.sh, r36s-report.sh, make-release.sh): CPU limit in Program Manager's launcher (froze on the list without it). Device report includes programmanager-debug.log. make-release.sh takes RamHole Tool from the chroot's /root/ramholetool build (the zip had the PC build) and stops if any program in the zip is not ARM aarch64. ramholetool/build/ out of git. |
| 2026-12-16 | ProgramManager.sh, .gitignore: the CPU-limit block was in the launcher twice; one copy removed (no change in what it does). .gitignore: ramholetool/build/ line was joined to the line above; split. |