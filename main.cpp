// Modified for FastECU-R36S (R36S handheld running Arch R) by Victor, 2026.
// See CHANGES-R36S.md for what changed. Original FastECU: https://github.com/miikasyvanen/fastecu-oem (GPLv3).
#include <QCommandLineParser>
#include "mainwindow.h"

#include <QApplication>
#include <QTimer>      // R36S: open a ROM given on the command line
#include <QFileInfo>
 
#ifdef Q_OS_LINUX
// R36S: crash note. When FastECU crashes it writes the chain of functions that led there to
// stderr, which the R36S launcher puts at the end of fastecu-debug.log (part of the report zip).
// Only plain write() / backtrace in the handler: nothing that can lock or allocate.
#include <execinfo.h>
#include <signal.h>
#include <unistd.h>
#include <cstring>
 
static void r36sCrashWrite(const char *s)
{
    ssize_t r = write(STDERR_FILENO, s, strlen(s));
    (void)r;
}
 
static void r36sCrashHex(unsigned long v)
{
    char buf[19] = "0x";
    char tmp[16];
    int n = 0;
    do { tmp[n++] = "0123456789abcdef"[v & 0xf]; v >>= 4; } while (v && n < 16);
    for (int i = 0; i < n; i++)
        buf[2 + i] = tmp[n - 1 - i];
    buf[2 + n] = 0;
    r36sCrashWrite(buf);
}
 
static void r36sCrashHandler(int sig, siginfo_t *info, void *)
{
    const char *name = sig == SIGSEGV ? "SIGSEGV (bad memory access)" : sig == SIGABRT ? "SIGABRT (abort)"
                     : sig == SIGBUS ? "SIGBUS" : sig == SIGFPE ? "SIGFPE" : sig == SIGILL ? "SIGILL" : "signal";
    r36sCrashWrite("\n=== FastECU CRASH: ");
    r36sCrashWrite(name);
    r36sCrashWrite(", address ");
    r36sCrashHex(info ? (unsigned long)info->si_addr : 0);
    r36sCrashWrite("\nBuilt " __DATE__ " " __TIME__ ". Functions, newest first:\n");
    void *frames[48];
    int count = backtrace(frames, 48);
    backtrace_symbols_fd(frames, count, STDERR_FILENO);
    r36sCrashWrite("=== end of crash note\n");
    signal(sig, SIG_DFL);   // then crash as before (exit code 139 for SIGSEGV)
    raise(sig);
}
 
static void r36sInstallCrashNote()
{
    void *warm[2];
    backtrace(warm, 2);     // loads what backtrace needs now, not inside the crash handler
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = r36sCrashHandler;
    sa.sa_flags = SA_SIGINFO | SA_RESETHAND;
    sigemptyset(&sa.sa_mask);
    const int sigs[] = { SIGSEGV, SIGABRT, SIGBUS, SIGFPE, SIGILL };
    for (int s : sigs)
        sigaction(s, &sa, nullptr);
}
#endif

int main(int argc, char *argv[])
{
#ifdef Q_OS_LINUX
    r36sInstallCrashNote();   // R36S: crash note in fastecu-debug.log
#endif
    bool debug_console = false;

    QCommandLineParser cmdParser;
    cmdParser.setApplicationDescription("FastECU - software to work on and modify ECUs");
    cmdParser.addHelpOption();
    QCommandLineOption cmdHost(QStringList() << "s" << "host",
                               "Remote host address and port, for example 127.0.0.1:33314, local:33315",
                               "host:port");
    cmdParser.addOption(cmdHost);
    QCommandLineOption cmdPassword(QStringList() << "p" << "password",
                                   "Remote host password",
                                   "password");
    cmdParser.addOption(cmdPassword);
    QCommandLineOption cmdDebug(QStringList() << "d" << "debug",
                                "Enable console debug output");
    cmdParser.addOption(cmdDebug);
        cmdParser.addPositionalArgument("rom", "ROM file to open at start (Tune Manager \"Open in FastECU\", \"Open With\")", "[rom]");   // R36S

    //Locate debug option before QCommandLineParser to open console properly
    for (int i = 1; i < argc; i++)
    {
        if (!strcmp(argv[i], "-d") ||
            !strcmp(argv[i], "--debug") ||
            !strcmp(argv[i],  "-debug"))
            debug_console = true;
    }

#ifdef _WIN32
    if (!debug_console)
    {
        if (AttachConsole(ATTACH_PARENT_PROCESS)) {
            freopen("CONOUT$", "w", stdout);
            freopen("CONOUT$", "w", stderr);
        }
    }
    else
    {
        if (AttachConsole(ATTACH_PARENT_PROCESS) || AllocConsole()) {
            freopen("CONOUT$", "w", stdout);
            freopen("CONOUT$", "w", stderr);
        }
    }
#endif

    int return_code;

    do
    {
        QApplication a(argc, argv);

        //Parser works only after QApplication initialization
        cmdParser.process(a);

        QString addr = cmdParser.value(cmdHost);
        QString password = cmdParser.value(cmdPassword);

        MainWindow w(addr, password, nullptr);

        QScreen *screen = QGuiApplication::primaryScreen();
        QRect  screenGeometry = screen->geometry();
        w.move(screenGeometry.center() - w.rect().center());

        w.show();


        // R36S: open a ROM given on the command line, once (not again after a restart)
        static bool r36sRomOpened = false;
        const QStringList r36sRoms = cmdParser.positionalArguments();
        if (!r36sRomOpened && !r36sRoms.isEmpty())
        {
            r36sRomOpened = true;
            const QString rom = QFileInfo(r36sRoms.first()).absoluteFilePath();
            QTimer::singleShot(0, &w, [&w, rom]() { w.r36s_open_rom_at_start(rom); });
        }

        return_code = a.exec();
    } while (return_code == RESTART_CODE);

    return return_code;
}
