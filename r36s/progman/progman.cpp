// progman.cpp - Program Manager for FastECU-R36S (Ports menu "Program Manager")
// v1 2026-12-15
//
// Installs, updates and removes the tuning programs from the Programs zip on a USB stick.
// Terminal-style screen on the console, D-pad only: Up / Down move, A or Y do, B back.
// Built STATIC (no Qt, no bundled libraries), so a bad update of the other programs can't
// break it:   g++ -O2 -std=c++17 -static -o progman progman.cpp
// Uses unzip and zip, which are on Arch R.
//
// The Programs zip holds package.ini (written by make-release.sh / make-package-ini.sh): each
// program ("row") with its files and their sha256. The R36S's files are compared with those:
// same = Up to date, different = Update, none = Install. FastECU-Files is never touched.
// FastECU-R36S/app/installed.ini remembers which package date each row came from, so an older
// zip shows "Older" instead of "Update".
// Before an update the R36S's current files of those rows are zipped to the stick
// (Programs-backup_<unit>_<date>.zip, one only) so [Restore backup] can put them back.
//
// Run by ProgramManager.sh (which stops the menu first). Options:
//   --ports DIR      the ports folder (default: two folders up from this program)
//   --tty DEV        the screen (default: standard output)
//   --log FILE       a log of every step
//   --gamepad DEV    the gamepad (default: found in /proc/bus/input/devices)
//   --first-setup    no screen: read ports/package.ini (a Programs zip unzipped into ports by
//                    hand), write installed.ini and add the menu entries, delete package.ini
//   test only: --stick DIR (a folder instead of a USB stick), --keys-stdin (u d a y b from stdin)

#include <algorithm>
#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <fstream>
#include <linux/input.h>
#include <map>
#include <poll.h>
#include <set>
#include <sstream>
#include <string>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

using std::string;
using std::vector;

static const char *VERSION_TEXT = "Program Manager v1";

// ======================================================================= small helpers

static string g_ports, g_ttyPath, g_logPath, g_gamepadPath, g_stickOverride;
static bool g_keysStdin = false;
static int g_tty = 1;
static FILE *g_log = nullptr;

static void logf(const char *fmt, ...)
{
    if (!g_log) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_log, fmt, ap);
    va_end(ap);
    fputc('\n', g_log);
    fflush(g_log);
}

static bool exists(const string &p) { struct stat st; return lstat(p.c_str(), &st) == 0; }
static bool isDir(const string &p) { struct stat st; return stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode); }
static long long fileSize(const string &p) { struct stat st; return stat(p.c_str(), &st) == 0 ? st.st_size : -1; }

static string trim(const string &s)
{
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == string::npos) return "";
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

static bool readFile(const string &p, string &out)
{
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    std::stringstream ss;
    ss << f.rdbuf();
    out = ss.str();
    return true;
}

// write to a temp name, fsync, rename: a power cut leaves the old file or the new one
static bool writeFileSafe(const string &p, const string &data)
{
    string tmp = p + ".tmp";
    int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return false;
    size_t off = 0;
    while (off < data.size()) {
        ssize_t n = write(fd, data.data() + off, data.size() - off);
        if (n <= 0) { close(fd); unlink(tmp.c_str()); return false; }
        off += n;
    }
    fsync(fd);
    close(fd);
    return rename(tmp.c_str(), p.c_str()) == 0;
}

static bool mkdirs(const string &dir)
{
    if (dir.empty() || isDir(dir)) return true;
    size_t slash = dir.find_last_of('/');
    if (slash != string::npos && slash > 0 && !mkdirs(dir.substr(0, slash))) return false;
    return mkdir(dir.c_str(), 0755) == 0 || errno == EEXIST;
}

static void rmrf(const string &p)
{
    struct stat st;
    if (lstat(p.c_str(), &st) != 0) return;
    if (S_ISDIR(st.st_mode)) {
        if (DIR *d = opendir(p.c_str())) {
            while (dirent *e = readdir(d)) {
                string n = e->d_name;
                if (n != "." && n != "..") rmrf(p + "/" + n);
            }
            closedir(d);
        }
        rmdir(p.c_str());
    } else {
        unlink(p.c_str());
    }
}

static string dirOf(const string &p)
{
    size_t s = p.find_last_of('/');
    return s == string::npos ? "." : p.substr(0, s);
}

static string nowText()
{
    time_t t = time(nullptr);
    char buf[32];
    strftime(buf, sizeof buf, "%Y-%m-%d %H:%M", localtime(&t));
    return buf;
}

static string unitName()
{
    string h;
    if (readFile("/etc/hostname", h)) h = trim(h);
    if (h.empty()) { char b[64] = {0}; gethostname(b, sizeof b - 1); h = b; }
    string out;
    for (char c : h) out += (isalnum((unsigned char)c) || c == '-') ? c : '_';
    return out.empty() ? "R36S" : out;
}

static long long freeBytes(const string &dir)
{
    struct statvfs v;
    if (statvfs(dir.c_str(), &v) != 0) return -1;
    return (long long)v.f_bavail * v.f_frsize;
}

// run a program (no shell): args[0] is looked up in PATH; stdout goes to *out when given
static int run(const vector<string> &args, const string &cwd = "", string *out = nullptr,
               const string *input = nullptr)
{
    int outPipe[2] = {-1, -1}, inPipe[2] = {-1, -1};
    if (out && pipe(outPipe) != 0) return -1;
    if (input && pipe(inPipe) != 0) return -1;
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        if (!cwd.empty() && chdir(cwd.c_str()) != 0) _exit(126);
        int devnull = open("/dev/null", O_RDWR);
        if (input) { dup2(inPipe[0], 0); close(inPipe[0]); close(inPipe[1]); }
        else dup2(devnull, 0);
        if (out) { dup2(outPipe[1], 1); close(outPipe[0]); close(outPipe[1]); }
        else dup2(g_log ? fileno(g_log) : devnull, 1);
        dup2(g_log ? fileno(g_log) : devnull, 2);
        vector<char *> av;
        for (const string &a : args) av.push_back(const_cast<char *>(a.c_str()));
        av.push_back(nullptr);
        execvp(av[0], av.data());
        _exit(127);
    }
    if (input) {
        close(inPipe[0]);
        size_t off = 0;
        while (off < input->size()) {
            ssize_t n = write(inPipe[1], input->data() + off, input->size() - off);
            if (n <= 0) break;
            off += n;
        }
        close(inPipe[1]);
    }
    if (out) {
        close(outPipe[1]);
        out->clear();
        char buf[65536];
        ssize_t n;
        while ((n = read(outPipe[0], buf, sizeof buf)) > 0) out->append(buf, n);
        close(outPipe[0]);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

// ======================================================================= sha256

namespace sha {
static const uint32_t K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
static inline uint32_t ror(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
struct Ctx {
    uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                     0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    uint8_t buf[64];
    size_t used = 0;
    uint64_t bits = 0;
    void block(const uint8_t *p)
    {
        uint32_t w[64];
        for (int i = 0; i < 16; i++)
            w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
        for (int i = 16; i < 64; i++) {
            uint32_t s0 = ror(w[i - 15], 7) ^ ror(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = ror(w[i - 2], 17) ^ ror(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; i++) {
            uint32_t t1 = hh + (ror(e, 6) ^ ror(e, 11) ^ ror(e, 25)) + ((e & f) ^ (~e & g)) + K[i] + w[i];
            uint32_t t2 = (ror(a, 2) ^ ror(a, 13) ^ ror(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
            hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }
    void add(const uint8_t *p, size_t n)
    {
        bits += (uint64_t)n * 8;
        while (n) {
            size_t take = std::min(n, 64 - used);
            memcpy(buf + used, p, take);
            used += take; p += take; n -= take;
            if (used == 64) { block(buf); used = 0; }
        }
    }
    string hex()
    {
        uint64_t b = bits;
        uint8_t pad = 0x80;
        add(&pad, 1);
        uint8_t zero = 0;
        while (used != 56) add(&zero, 1);
        uint8_t len[8];
        for (int i = 0; i < 8; i++) len[i] = (uint8_t)(b >> (56 - 8 * i));
        add(len, 8);
        char out[65];
        for (int i = 0; i < 8; i++) snprintf(out + 8 * i, 9, "%08x", h[i]);
        return string(out, 64);
    }
};
} // namespace sha

// remembered by path + size + time, so the list comes back quickly after each action
struct ShaMemo { long long size; long long mtime; string sha; };
static std::map<string, ShaMemo> g_shaMemo;

static string sha256File(const string &p)
{
    struct stat st;
    if (stat(p.c_str(), &st) != 0) return "";
    long long mt = (long long)st.st_mtim.tv_sec * 1000000000LL + st.st_mtim.tv_nsec;
    auto it = g_shaMemo.find(p);
    if (it != g_shaMemo.end() && it->second.size == st.st_size && it->second.mtime == mt) return it->second.sha;
    int fd = open(p.c_str(), O_RDONLY);
    if (fd < 0) return "";
    sha::Ctx c;
    static uint8_t buf[1 << 16];
    ssize_t n;
    while ((n = read(fd, buf, sizeof buf)) > 0) c.add(buf, n);
    close(fd);
    if (n < 0) return "";
    string h = c.hex();
    g_shaMemo[p] = {(long long)st.st_size, mt, h};
    return h;
}

// ======================================================================= package.ini / installed.ini

struct Menu { string path, name, sortname, desc; };
struct FileEntry { string sha, path; };
struct Row {
    string id, name, kind = "core", date, commit;   // date / commit: only in backups and installed.ini
    vector<Menu> menus;
    vector<FileEntry> files;
};
struct Package {
    string kind, date, commit, forCommit, forDate, unit, zipPath;
    vector<Row> rows;
    const Row *row(const string &id) const
    {
        for (const Row &r : rows) if (r.id == id) return &r;
        return nullptr;
    }
    string rowDate(const Row &r) const { return r.date.empty() ? date : r.date; }
    string rowCommit(const Row &r) const { return r.date.empty() ? commit : r.commit; }
};

static bool isSha(const string &s)
{
    if (s.size() < 66 || s[64] != ' ') return false;
    for (int i = 0; i < 64; i++) if (!isxdigit((unsigned char)s[i])) return false;
    return true;
}

static vector<string> split(const string &s, char sep)
{
    vector<string> out;
    string cur;
    for (char c : s) {
        if (c == sep) { out.push_back(cur); cur.clear(); }
        else cur += c;
    }
    out.push_back(cur);
    return out;
}

// also reads installed.ini (same layout; file=path lines instead of sha lines)
static Package parsePackage(const string &text)
{
    Package p;
    Row *cur = nullptr;
    bool inPkg = false;
    std::istringstream in(text);
    string line;
    while (std::getline(in, line)) {
        line = trim(line);
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;
        if (line[0] == '[') {
            inPkg = line == "[package]";
            cur = nullptr;
            if (line.rfind("[program ", 0) == 0 && line.back() == ']') {
                p.rows.push_back(Row());
                cur = &p.rows.back();
                cur->id = trim(line.substr(9, line.size() - 10));
                cur->name = cur->id;
            }
            continue;
        }
        if (cur && isSha(line)) {
            cur->files.push_back({line.substr(0, 64), trim(line.substr(66))});
            continue;
        }
        size_t eq = line.find('=');
        if (eq == string::npos) continue;
        string k = trim(line.substr(0, eq)), v = trim(line.substr(eq + 1));
        if (inPkg) {
            if (k == "kind") p.kind = v;
            else if (k == "date") p.date = v;
            else if (k == "commit") p.commit = v;
            else if (k == "for_commit") p.forCommit = v;
            else if (k == "for_date") p.forDate = v;
            else if (k == "unit") p.unit = v;
        } else if (cur) {
            if (k == "name") cur->name = v;
            else if (k == "kind") cur->kind = v;
            else if (k == "date") cur->date = v;
            else if (k == "commit") cur->commit = v;
            else if (k == "file") cur->files.push_back({"", v});
            else if (k == "menu") {
                vector<string> f = split(v, '|');
                if (f.size() >= 2 && !f[0].empty())
                    cur->menus.push_back({f[0], f[1], f.size() > 2 ? f[2] : f[1], f.size() > 3 ? f[3] : ""});
            }
        }
    }
    return p;
}

static string rowText(const Row &r, bool withSha, const string &date, const string &commit)
{
    string s = "\n[program " + r.id + "]\nname=" + r.name + "\nkind=" + r.kind + "\n";
    if (!date.empty()) s += "date=" + date + "\n";
    if (!commit.empty()) s += "commit=" + commit + "\n";
    for (const Menu &m : r.menus)
        s += "menu=" + m.path + "|" + m.name + "|" + m.sortname + "|" + m.desc + "\n";
    for (const FileEntry &f : r.files)
        s += withSha ? f.sha + "  " + f.path + "\n" : "file=" + f.path + "\n";
    return s;
}

static string installedPath() { return g_ports + "/FastECU-R36S/app/installed.ini"; }

static Package loadInstalled()
{
    string t;
    if (!readFile(installedPath(), t)) return Package();
    return parsePackage(t);
}

static bool saveInstalled(const Package &inst)
{
    string s = "# Program Manager: which package each program on this R36S came from\n[package]\nkind=installed\n";
    for (const Row &r : inst.rows) s += rowText(r, false, r.date, r.commit);
    return writeFileSafe(installedPath(), s);
}

static void setInstalledRow(Package &inst, const Row &r, const string &date, const string &commit)
{
    Row n = r;
    n.date = date;
    n.commit = commit;
    for (FileEntry &f : n.files) f.sha.clear();
    for (Row &o : inst.rows) if (o.id == r.id) { o = n; return; }
    inst.rows.push_back(n);
}

static void dropInstalledRow(Package &inst, const string &id)
{
    inst.rows.erase(std::remove_if(inst.rows.begin(), inst.rows.end(),
                                   [&](const Row &r) { return r.id == id; }), inst.rows.end());
}

// ======================================================================= screen

static void out(const string &s)
{
    size_t off = 0;
    while (off < s.size()) {
        ssize_t n = write(g_tty, s.data() + off, s.size() - off);
        if (n <= 0) return;
        off += n;
    }
}

static const char *C_OFF = "\033[0m", *C_INV = "\033[7m", *C_GREEN = "\033[32m",
                  *C_YELLOW = "\033[33m", *C_CYAN = "\033[36m", *C_RED = "\033[31m",
                  *C_BOLD = "\033[1m";
static const int COLS = 78;    // 640x480 console = 80 x 30

static string fit(const string &s, int w)
{
    if ((int)s.size() >= w) return s.substr(0, w);
    return s + string(w - s.size(), ' ');
}

static void clearScreen() { out("\033[H\033[2J\033[?25l"); }

// work screen: step lines, the newest at the bottom
static vector<string> g_steps;
static string g_stepsTitle;
static void drawSteps()
{
    clearScreen();
    out(string(C_BOLD) + fit(g_stepsTitle, COLS) + C_OFF + "\n" + string(COLS, '-') + "\n");
    size_t first = g_steps.size() > 26 ? g_steps.size() - 26 : 0;
    for (size_t i = first; i < g_steps.size(); i++) out(g_steps[i].substr(0, COLS + 12) + "\n");
}
static void stepsStart(const string &title)
{
    g_stepsTitle = title;
    g_steps.clear();
    logf("=== %s (%s)", title.c_str(), nowText().c_str());
    drawSteps();
}
static void say(const string &line, const char *color = nullptr)
{
    logf("%s", line.c_str());
    g_steps.push_back(color ? string(color) + line + C_OFF : line);
    drawSteps();
}

// ======================================================================= buttons

enum Key { K_NONE, K_UP, K_DOWN, K_A, K_B, K_EOF };
static int g_pad = -1;

static string findGamepad()
{
    string t;
    if (!readFile("/proc/bus/input/devices", t)) return "";
    std::istringstream in(t);
    string line;
    while (std::getline(in, line)) {
        if (line.rfind("H: Handlers=", 0) != 0 || line.find("js") == string::npos) continue;
        std::istringstream w(line.substr(12));
        string h;
        while (w >> h) if (h.rfind("event", 0) == 0) return "/dev/input/" + h;
    }
    return "";
}

static Key mapCode(int code)
{
    switch (code) {
    case BTN_DPAD_UP: case KEY_UP: return K_UP;
    case BTN_DPAD_DOWN: case KEY_DOWN: return K_DOWN;
    case BTN_EAST: case BTN_WEST: case KEY_ENTER: return K_A;   // A or Y
    case BTN_SOUTH: case KEY_ESC: case KEY_BACKSPACE: return K_B;
    default: return K_NONE;
    }
}

// wait up to timeoutMs (-1 = forever) for a button; Up / Down repeat while held
static Key readKey(int timeoutMs)
{
    if (g_keysStdin) {
        // test mode: keys from standard input, a timeout returns at once
        for (;;) {
            int c = getchar();
            if (c == EOF) return K_EOF;
            switch (c) {
            case 'u': return K_UP;
            case 'd': return K_DOWN;
            case 'a': case 'y': return K_A;
            case 'b': return K_B;
            case '.': if (timeoutMs >= 0) return K_NONE; break;   // '.' = let a wait time out
            default: break;
            }
        }
    }
    static Key held = K_NONE;
    static long long heldSince = 0, lastRepeat = 0;
    auto nowMs = [] { timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000LL + t.tv_nsec / 1000000; };
    long long end = timeoutMs < 0 ? -1 : nowMs() + timeoutMs;
    for (;;) {
        int wait = 200;
        if (end >= 0) wait = (int)std::max(0LL, std::min<long long>(wait, end - nowMs()));
        pollfd p{g_pad, POLLIN, 0};
        int r = g_pad >= 0 ? poll(&p, 1, wait) : (usleep(wait * 1000), 0);
        if (r > 0) {
            input_event ev;
            while (read(g_pad, &ev, sizeof ev) == (ssize_t)sizeof ev) {
                if (ev.type != EV_KEY) continue;
                Key k = mapCode(ev.code);
                if (k == K_NONE) continue;
                if (ev.value == 1) {
                    if (k == K_UP || k == K_DOWN) { held = k; heldSince = lastRepeat = nowMs(); }
                    return k;
                }
                if (ev.value == 0 && k == held) held = K_NONE;
            }
        }
        long long n = nowMs();
        if (held != K_NONE && n - heldSince > 450 && n - lastRepeat > 120) { lastRepeat = n; return held; }
        if (end >= 0 && n >= end) return K_NONE;
    }
}

static void drainKeys()
{
    if (g_keysStdin || g_pad < 0) return;
    input_event ev;
    usleep(150000);
    while (read(g_pad, &ev, sizeof ev) == (ssize_t)sizeof ev) {}
}

// "A = yes   B = no" under the step lines; true = yes
static bool askSteps(const string &question)
{
    say("");
    say(question, C_YELLOW);
    say("A = yes    B = no");
    drainKeys();
    for (;;) {
        Key k = readKey(-1);
        if (k == K_A) { g_steps.pop_back(); say("  -> yes"); return true; }
        if (k == K_B || k == K_EOF) { g_steps.pop_back(); say("  -> no"); return false; }
    }
}

static void waitForA(const string &line = "A = back to the list")
{
    say("");
    say(line, C_BOLD);
    drainKeys();
    for (;;) {
        Key k = readKey(-1);
        if (k == K_A || k == K_B || k == K_EOF) return;
    }
}

// ======================================================================= stick

static string findStick()
{
    if (!g_stickOverride.empty()) return isDir(g_stickOverride) ? g_stickOverride : "";
    string t;
    if (!readFile("/proc/mounts", t)) return "";
    std::istringstream in(t);
    string dev, mp;
    while (in >> dev >> mp) {
        string rest;
        std::getline(in, rest);
        if (dev.rfind("/dev/sd", 0) == 0) {
            // /proc/mounts writes a space as \040
            string m;
            for (size_t i = 0; i < mp.size(); i++) {
                if (mp[i] == '\\' && i + 3 < mp.size()) { m += (char)strtol(mp.substr(i + 1, 3).c_str(), nullptr, 8); i += 3; }
                else m += mp[i];
            }
            return m;
        }
    }
    return "";
}

static bool lower_ends(const string &s, const string &end)
{
    if (s.size() < end.size()) return false;
    for (size_t i = 0; i < end.size(); i++)
        if (tolower((unsigned char)s[s.size() - end.size() + i]) != end[i]) return false;
    return true;
}

struct StickZips {
    vector<Package> programs;   // newest first
    Package backup;             // kind empty = none
    bool hasBackup = false;
};

static StickZips scanStick(const string &stick)
{
    StickZips z;
    DIR *d = opendir(stick.c_str());
    if (!d) return z;
    vector<string> names;
    while (dirent *e = readdir(d)) {
        string n = e->d_name;
        if (n[0] != '.' && lower_ends(n, ".zip")) names.push_back(n);
    }
    closedir(d);
    for (const string &n : names) {
        string text;
        // the zip is known by what is inside (package.ini), never by its name
        if (run({"unzip", "-p", stick + "/" + n, "package.ini"}, "", &text) != 0 || text.find("[package]") == string::npos)
            continue;
        Package p = parsePackage(text);
        p.zipPath = stick + "/" + n;
        logf("stick: %s kind=%s date=%s commit=%s rows=%zu", n.c_str(), p.kind.c_str(), p.date.c_str(),
             p.commit.c_str(), p.rows.size());
        if (p.kind == "programs" && !p.rows.empty()) z.programs.push_back(p);
        else if (p.kind == "backup" && (!z.hasBackup || p.date > z.backup.date)) { z.backup = p; z.hasBackup = true; }
    }
    std::sort(z.programs.begin(), z.programs.end(),
              [](const Package &a, const Package &b) { return a.date > b.date; });
    return z;
}

static void unmountStick(const string &stick)
{
    sync();
    if (!g_stickOverride.empty() || stick.empty()) return;
    if (umount(stick.c_str()) != 0) run({"umount", stick});
}

// ======================================================================= state of each row

enum Status { S_UPTODATE, S_UPDATE, S_OLDER, S_INSTALL, S_NOTINZIP };

struct RowState {
    string id, name, kind, unitDate, zipDate;
    Status status = S_INSTALL;
    bool onUnit = false;
};

static string shortDate(const string &d) { return d.size() >= 10 ? d.substr(5, 5) : (d.empty() ? "?" : d); }

static bool rowOnUnit(const Row &r)
{
    for (const FileEntry &f : r.files) if (exists(g_ports + "/" + f.path)) return true;
    return false;
}

static bool rowSame(const Row &r)
{
    for (const FileEntry &f : r.files) {
        string p = g_ports + "/" + f.path;
        if (!exists(p) || sha256File(p) != f.sha) return false;
    }
    return true;
}

static vector<RowState> computeStates(const Package *pkg, const Package &inst)
{
    vector<RowState> st;
    auto instRow = [&](const string &id) -> const Row * { return inst.row(id); };
    if (pkg) {
        for (const Row &r : pkg->rows) {
            RowState s;
            s.id = r.id; s.name = r.name; s.kind = r.kind;
            s.zipDate = pkg->rowDate(r);
            const Row *ir = instRow(r.id);
            s.onUnit = rowOnUnit(r) || ir;
            s.unitDate = ir ? ir->date : "";
            if (!s.onUnit) s.status = S_INSTALL;
            else if (rowSame(r)) s.status = S_UPTODATE;
            else if (!s.unitDate.empty() && s.zipDate < s.unitDate) s.status = S_OLDER;
            else s.status = S_UPDATE;
            st.push_back(s);
        }
    }
    for (const Row &r : inst.rows) {
        if (pkg && pkg->row(r.id)) continue;
        RowState s;
        s.id = r.id; s.name = r.name; s.kind = r.kind;
        s.unitDate = r.date;
        s.onUnit = true;
        s.status = S_NOTINZIP;
        st.push_back(s);
    }
    // core first, add-ons after the divider
    std::stable_sort(st.begin(), st.end(), [](const RowState &a, const RowState &b) {
        return (a.kind == "addon") < (b.kind == "addon");
    });
    return st;
}

// ======================================================================= safety checks

// a program of ours still running (it would be replaced under its feet)
static string runningProgram()
{
    DIR *d = opendir("/proc");
    if (!d) return "";
    string found;
    pid_t me = getpid();
    while (dirent *e = readdir(d)) {
        if (!isdigit((unsigned char)e->d_name[0])) continue;
        pid_t pid = atoi(e->d_name);
        if (pid == me) continue;
        string cmd;
        if (!readFile(string("/proc/") + e->d_name + "/cmdline", cmd)) continue;
        for (char &c : cmd) if (c == 0) c = ' ';
        // our programs run through the bundled loader, so look at the whole command line
        if (cmd.find("FastECU-R36S/") != string::npos && cmd.find("/progman") == string::npos) {
            found = trim(cmd).substr(0, 60);
            break;
        }
    }
    closedir(d);
    return found;
}

// ======================================================================= menu entries (gamelist.xml)

static string xmlEsc(const string &s)
{
    string o;
    for (char c : s) {
        if (c == '&') o += "&amp;";
        else if (c == '<') o += "&lt;";
        else if (c == '>') o += "&gt;";
        else o += c;
    }
    return o;
}

static string gamelistPath() { return g_ports + "/gamelist.xml"; }

// adds only what is missing: an existing entry keeps its name (Tune Manager renames its own)
static int addMenus(const vector<Menu> &menus)
{
    string g;
    if (!readFile(gamelistPath(), g) || g.find("</gameList>") == string::npos)
        g = "<?xml version=\"1.0\"?>\n<gameList>\n</gameList>\n";
    int added = 0;
    for (const Menu &m : menus) {
        if (g.find("<path>./" + m.path + "</path>") != string::npos) continue;
        string b = "\t<game>\n\t\t<path>./" + m.path + "</path>\n\t\t<name>" + xmlEsc(m.name) +
                   "</name>\n\t\t<sortname>" + xmlEsc(m.sortname) + "</sortname>\n\t\t<desc>" +
                   xmlEsc(m.desc) + "</desc>\n\t</game>\n";
        size_t end = g.rfind("</gameList>");
        size_t lineStart = g.rfind('\n', end);
        lineStart = lineStart == string::npos ? end : lineStart + 1;
        g.insert(lineStart, b);
        added++;
    }
    if (added) writeFileSafe(gamelistPath(), g);
    return added;
}

static int removeMenus(const vector<Menu> &menus)
{
    string g;
    if (!readFile(gamelistPath(), g)) return 0;
    int removed = 0;
    for (const Menu &m : menus) {
        size_t at = g.find("<path>./" + m.path + "</path>");
        if (at == string::npos) continue;
        size_t start = g.rfind("<game", at);
        size_t end = g.find("</game>", at);
        if (start == string::npos || end == string::npos) continue;
        end += 7;
        size_t ls = g.rfind('\n', start);
        start = ls == string::npos ? 0 : ls + 1;
        if (end < g.size() && g[end] == '\n') end++;
        g.erase(start, end - start);
        removed++;
    }
    if (removed) writeFileSafe(gamelistPath(), g);
    return removed;
}

static void menuRefreshPrep()
{
    // the menu reads gamelist.xml again; the launchers' copies of app/ for cards that can't run
    // programs are made again from the new files
    rmrf("/storage/.config/emulationstation/gamelist_cache");
    mkdirs("/storage/.config/emulationstation/gamelist_cache");
    const char *home = getenv("HOME");
    rmrf("/root/.local/share/FastECU-R36S");
    if (home && *home) rmrf(string(home) + "/.local/share/FastECU-R36S");
}

// ======================================================================= backup

static string backupName() { return "Programs-backup_" + unitName() + "_" + nowText().substr(0, 10) + ".zip"; }

// The R36S's current files of these rows -> backup zip on the stick. A backup made for the same
// Programs zip is added to (it keeps "the R36S as it was before this Programs zip"); any other
// backup is replaced. Returns false only when it failed in a way worth asking about.
static bool makeBackup(const string &stick, const Package &pkg, const vector<string> &ids,
                       const Package &inst, const StickZips &zips)
{
    Package bk;
    bool addTo = zips.hasBackup && zips.backup.forCommit == pkg.commit && zips.backup.forDate == pkg.date;
    if (addTo) bk = zips.backup;
    vector<string> files;
    long long bytes = 0;
    int newRows = 0, alreadyIn = 0;
    for (const string &id : ids) {
        const Row *r = pkg.row(id);
        if (!r) continue;
        if (bk.row(id)) { alreadyIn++; continue; }     // already in the backup for this zip
        const Row *ir = inst.row(id);
        Row b;
        b.id = r->id; b.name = r->name; b.kind = r->kind; b.menus = r->menus;
        b.date = ir && !ir->date.empty() ? ir->date : "?";
        b.commit = ir ? ir->commit : "";
        // the files that are on the R36S now: the zip's list plus the ones installed.ini knows
        std::set<string> paths;
        for (const FileEntry &f : r->files) paths.insert(f.path);
        if (ir) for (const FileEntry &f : ir->files) paths.insert(f.path);
        for (const string &p : paths) {
            string full = g_ports + "/" + p;
            struct stat st;
            if (stat(full.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) continue;
            b.files.push_back({sha256File(full), p});
            files.push_back(p);
            bytes += st.st_size;
        }
        if (b.files.empty()) continue;      // nothing on the R36S yet (Install): nothing to save
        bk.rows.push_back(b);
        newRows++;
    }
    if (newRows == 0) {
        say(alreadyIn ? "  backup for this zip already on the stick" : "  nothing on the R36S yet: no backup needed");
        return true;
    }

    long long free = freeBytes(stick);
    long long need = bytes + (addTo ? fileSize(zips.backup.zipPath) : 0) + 20LL * 1024 * 1024;
    if (free >= 0 && free < need) {
        say("  stick too full for the backup (" + std::to_string(need >> 20) + " MB needed, " +
            std::to_string(free >> 20) + " MB free)", C_YELLOW);
        return false;
    }

    bk.kind = "backup";
    bk.date = nowText();
    bk.forCommit = pkg.commit;
    bk.forDate = pkg.date;
    bk.unit = unitName();
    string ini = "# Program Manager backup: the R36S's programs before the Programs zip of " + pkg.date +
                 "\n[package]\nkind=backup\ndate=" + bk.date + "\ncommit=\nfor_commit=" + bk.forCommit +
                 "\nfor_date=" + bk.forDate + "\nunit=" + bk.unit + "\n";
    for (const Row &r : bk.rows) ini += rowText(r, true, r.date, r.commit);

    string work = g_ports + "/.progman-backup";
    rmrf(work);
    mkdirs(work);
    if (!writeFileSafe(work + "/package.ini", ini)) { say("  could not write the backup list", C_RED); return false; }

    string finalName = stick + "/" + backupName();
    string tmp = stick + "/Programs-backup.tmp";
    unlink(tmp.c_str());
    say("  saving " + std::to_string(files.size()) + " files (" + std::to_string(bytes >> 20) +
        " MB) to the stick, about " + std::to_string(std::max(10LL, bytes / (3LL << 20))) + " s...");
    bool ok = true;
    if (addTo) ok = run({"cp", zips.backup.zipPath, tmp}) == 0;
    string list;
    for (const string &f : files) list += f + "\n";
    // -1 = fast; -X no extra attributes; -@ = file names from the list
    ok = ok && run({"zip", "-q", "-1", "-X", tmp, "-@"}, g_ports, nullptr, &list) == 0;
    ok = ok && run({"zip", "-q", "-X", "-j", tmp, work + "/package.ini"}) == 0;
    if (ok) {
        int fd = open(tmp.c_str(), O_RDONLY);
        if (fd >= 0) { fsync(fd); close(fd); }
        ok = run({"unzip", "-tq", tmp}) == 0;
    }
    if (ok) {
        if (zips.hasBackup && zips.backup.zipPath != finalName) unlink(zips.backup.zipPath.c_str());
        ok = rename(tmp.c_str(), finalName.c_str()) == 0;
        sync();
    }
    rmrf(work);
    if (!ok) {
        unlink(tmp.c_str());
        say("  backup FAILED", C_RED);
        return false;
    }
    say("  backup saved: " + finalName.substr(stick.size() + 1));
    return true;
}

// ======================================================================= install / remove

// install these rows from pkg (a Programs zip or the backup); Program Manager itself last
static bool installRows(const Package &pkg, vector<string> ids, Package &inst, bool fromBackup,
                        const string &stick, const StickZips &zips)
{
    std::stable_sort(ids.begin(), ids.end(), [](const string &a, const string &b) {
        return (a == "progman") < (b == "progman");
    });
    say("Checking that no tuning program is running...");
    string busy = runningProgram();
    if (!busy.empty()) {
        say("  still running: " + busy, C_RED);
        say("  Close it (or restart the R36S) and try again.", C_RED);
        return false;
    }

    if (!fromBackup) {
        say("Backup of the programs on the R36S...");
        if (!makeBackup(stick, pkg, ids, inst, zips) && !askSteps("No backup. Install anyway?"))
            return false;
    }

    // what to take out of the zip
    vector<string> files;
    long long bytes = 0;
    for (const string &id : ids)
        if (const Row *r = pkg.row(id)) for (const FileEntry &f : r->files) files.push_back(f.path);
    long long zipBytes = fileSize(pkg.zipPath);
    long long free = freeBytes(g_ports);
    if (free >= 0 && zipBytes > 0 && free < zipBytes * 3) {
        say("  not enough room on the R36S (" + std::to_string(free >> 20) + " MB free)", C_RED);
        return false;
    }

    string stage = g_ports + "/.progman-new";
    rmrf(stage);
    mkdirs(stage);
    say("Unpacking " + std::to_string(files.size()) + " files from the stick...");
    vector<string> args = {"unzip", "-o", "-q", pkg.zipPath, "-d", stage};
    for (const string &f : files) args.push_back(f);
    if (run(args) != 0) {
        say("  unzip FAILED: nothing was changed", C_RED);
        rmrf(stage);
        return false;
    }

    say("Checking every file (sha256)...");
    for (const string &id : ids) {
        const Row *r = pkg.row(id);
        if (!r) continue;
        for (const FileEntry &f : r->files) {
            string p = stage + "/" + f.path;
            if (sha256File(p) != f.sha) {
                say("  DIFFERENT: " + f.path, C_RED);
                say("  The zip on the stick is damaged: nothing was changed.", C_RED);
                say("  Copy the zip to the stick again.", C_RED);
                rmrf(stage);
                return false;
            }
            bytes += fileSize(p);
            int fd = open(p.c_str(), O_RDONLY);   // on the card before the rename
            if (fd >= 0) { fsync(fd); close(fd); }
        }
    }
    say("  all " + std::to_string(files.size()) + " files OK (" + std::to_string(bytes >> 20) + " MB)");

    for (const string &id : ids) {
        const Row *r = pkg.row(id);
        if (!r) continue;
        say("Installing " + r->name + "...");
        std::set<string> now;
        for (const FileEntry &f : r->files) {
            string dst = g_ports + "/" + f.path;
            mkdirs(dirOf(dst));
            if (rename((stage + "/" + f.path).c_str(), dst.c_str()) != 0) {
                say("  could not put " + f.path + " in place (" + strerror(errno) + ")", C_RED);
                rmrf(stage);
                return false;
            }
            now.insert(f.path);
        }
        // files this program had before that the new one no longer has
        int gone = 0;
        if (const Row *old = inst.row(id))
            for (const FileEntry &f : old->files)
                if (!now.count(f.path) && unlink((g_ports + "/" + f.path).c_str()) == 0) gone++;
        if (gone) say("  " + std::to_string(gone) + " old files removed");
        string d = pkg.rowDate(*r), c = pkg.rowCommit(*r);
        setInstalledRow(inst, *r, d == "?" ? "" : d, c);
        saveInstalled(inst);
        int added = addMenus(r->menus);
        if (added) say("  " + std::to_string(added) + " menu entries added");
    }
    rmrf(stage);
    menuRefreshPrep();
    sync();
    say("Done.", C_GREEN);
    return true;
}

static bool removeRow(const Package *pkg, const string &id, Package &inst)
{
    const Row *r = pkg ? pkg->row(id) : nullptr;
    const Row *ir = inst.row(id);
    string busy = runningProgram();
    if (!busy.empty()) {
        say("  still running: " + busy, C_RED);
        return false;
    }
    std::set<string> paths;
    vector<Menu> menus;
    if (r) { for (const FileEntry &f : r->files) paths.insert(f.path); menus = r->menus; }
    if (ir) { for (const FileEntry &f : ir->files) paths.insert(f.path); if (menus.empty()) menus = ir->menus; }
    int n = 0;
    for (const string &p : paths)
        if (unlink((g_ports + "/" + p).c_str()) == 0) n++;
    say("  " + std::to_string(n) + " files removed");
    int m = removeMenus(menus);
    if (m) say("  " + std::to_string(m) + " menu entries removed");
    dropInstalledRow(inst, id);
    saveInstalled(inst);
    menuRefreshPrep();
    sync();
    say("Done. FastECU-Files was not touched.", C_GREEN);
    return true;
}

// ======================================================================= main screen

struct Item {
    enum Type { ROW, DIVIDER, UPDATE_ALL, RESTORE, DELETE_ZIP, DELETE_OLDER, EXIT } type;
    int row = -1;
};

static const char *statusText(Status s)
{
    switch (s) {
    case S_UPTODATE: return "Up to date";
    case S_UPDATE: return "Update";
    case S_OLDER: return "Older";
    case S_INSTALL: return "Install";
    case S_NOTINZIP: return "Not in zip";
    }
    return "";
}
static const char *statusColor(Status s)
{
    switch (s) {
    case S_UPTODATE: return C_GREEN;
    case S_UPDATE: case S_OLDER: return C_YELLOW;
    case S_INSTALL: return C_CYAN;
    default: return C_OFF;
    }
}

// a small list of choices under a title; returns the index or -1 for B
static int choose(const string &title, const vector<string> &lines, const vector<string> &choices)
{
    int sel = 0;
    drainKeys();
    for (;;) {
        clearScreen();
        out(string(C_BOLD) + fit(title, COLS) + C_OFF + "\n" + string(COLS, '-') + "\n");
        for (const string &l : lines) out(l + "\n");
        out("\n");
        for (int i = 0; i < (int)choices.size(); i++)
            out(i == sel ? string(C_INV) + " > " + fit(choices[i], 40) + C_OFF + "\n" : "   " + choices[i] + "\n");
        out("\n" + string(COLS, '-') + "\nUp/Down = move    A = do    B = back\n");
        Key k = readKey(-1);
        if (k == K_UP && sel > 0) sel--;
        else if (k == K_DOWN && sel + 1 < (int)choices.size()) sel++;
        else if (k == K_A) return sel;
        else if (k == K_B || k == K_EOF) return -1;
    }
}

static bool confirm(const string &title, const vector<string> &lines)
{
    return choose(title, lines, {"Yes", "No"}) == 0;
}

static int mainLoop()
{
    Package inst = loadInstalled();
    string stick;
    // ---- wait for the stick
    for (;;) {
        stick = findStick();
        if (!stick.empty()) break;
        clearScreen();
        out(string(C_BOLD) + VERSION_TEXT + C_OFF + "\n" + string(COLS, '-') + "\n\n");
        out("Plug in the USB stick with the Programs zip.\n\n");
        out("(A transfer that is ON in Tune Manager must be OFF.)\n\n");
        out("B = exit\n");
        Key k = readKey(1000);
        if (k == K_B || k == K_EOF) return 0;
    }
    logf("stick: %s", stick.c_str());

    int sel = -1;     // -1 = put the cursor on [Update all] (or the first row)
    string note;
    for (;;) {
        clearScreen();
        out(string(C_BOLD) + VERSION_TEXT + C_OFF + "\n" + string(COLS, '-') + "\n");
        out("Reading the stick...\n");
        StickZips zips = scanStick(stick);
        const Package *pkg = zips.programs.empty() ? nullptr : &zips.programs[0];
        out("Checking the programs on the R36S...\n");
        vector<RowState> st = computeStates(pkg, inst);

        bool anyUpdate = false, allGood = pkg != nullptr;
        for (const RowState &s : st) {
            if (s.status == S_UPDATE && s.onUnit) anyUpdate = true;
            if (s.onUnit && s.status != S_UPTODATE && s.status != S_NOTINZIP) allGood = false;
        }
        vector<Item> items;
        bool divider = false;
        for (int i = 0; i < (int)st.size(); i++) {
            if (st[i].kind == "addon" && !divider) { items.push_back({Item::DIVIDER}); divider = true; }
            items.push_back({Item::ROW, i});
        }
        items.push_back({Item::DIVIDER});
        if (anyUpdate) items.push_back({Item::UPDATE_ALL});
        if (zips.hasBackup) items.push_back({Item::RESTORE});
        if (allGood) items.push_back({Item::DELETE_ZIP});
        if (zips.programs.size() > 1) items.push_back({Item::DELETE_OLDER});
        items.push_back({Item::EXIT});
        // the divider rows are skipped by the cursor; start on Update all when it is there
        if (sel < 0 || sel >= (int)items.size() || items[sel].type == Item::DIVIDER) {
            sel = 0;
            for (int i = 0; i < (int)items.size(); i++) if (items[i].type == Item::UPDATE_ALL) sel = i;
            while (items[sel].type == Item::DIVIDER) sel++;
        }

        // ---- draw + keys (redraw only; the stick is read again after an action)
        for (bool again = true; again;) {
            clearScreen();
            string head = string(VERSION_TEXT) + "   Stick: ";
            head += pkg ? "Programs " + pkg->date + " (" + pkg->commit + ")" : "no Programs zip";
            out(string(C_BOLD) + fit(head, COLS) + C_OFF + "\n");
            out(fit("                     R36S     Zip", COLS) + "\n");
            out(string(COLS, '-') + "\n");
            for (int i = 0; i < (int)items.size(); i++) {
                const Item &it = items[i];
                string text, color;
                switch (it.type) {
                case Item::DIVIDER:
                    out(i + 1 < (int)items.size() && items[i + 1].type == Item::ROW ? "  -- Add-ons --\n" : string(COLS, '-') + "\n");
                    continue;
                case Item::ROW: {
                    const RowState &s = st[it.row];
                    char buf[128];
                    snprintf(buf, sizeof buf, "%-18s %-8s %-8s ", s.name.c_str(),
                             s.onUnit ? shortDate(s.unitDate).c_str() : "-",
                             s.status == S_NOTINZIP ? "-" : shortDate(s.zipDate).c_str());
                    text = buf;
                    text += (s.status == S_INSTALL && s.kind == "addon") ? "Not installed" : statusText(s.status);
                    color = (s.status == S_INSTALL && s.kind == "addon") ? C_OFF : statusColor(s.status);
                    break;
                }
                case Item::UPDATE_ALL: text = "[Update all]          (installed programs only)"; break;
                case Item::RESTORE: text = "[Restore backup]      (" + zips.backup.date + ")"; break;
                case Item::DELETE_ZIP: text = "[Delete zip from stick]  everything is up to date"; break;
                case Item::DELETE_OLDER: text = "[Delete older zip]    (" + zips.programs.back().date + ")"; break;
                case Item::EXIT: text = "[Exit]"; break;
                }
                if (i == sel) out(string(C_INV) + "> " + fit(text, COLS - 2) + C_OFF + "\n");
                else out("  " + color + text + C_OFF + "\n");
            }
            out(string(COLS, '-') + "\n");
            if (!note.empty()) out(string(C_YELLOW) + note + C_OFF + "\n");
            out("Up/Down = move    A = do    B = exit\n");

            Key k = readKey(-1);
            if (k == K_UP || k == K_DOWN) {
                int d = k == K_UP ? -1 : 1, n = sel + d;
                while (n >= 0 && n < (int)items.size() && items[n].type == Item::DIVIDER) n += d;
                if (n >= 0 && n < (int)items.size()) sel = n;
                continue;
            }
            if (k == K_EOF) { unmountStick(stick); return 0; }
            if (k == K_B) {
                if (confirm("Exit Program Manager?", {"The stick is made safe to pull out."})) {
                    unmountStick(stick);
                    return 0;
                }
                continue;
            }
            if (k != K_A) continue;
            again = false;
            note.clear();
            const Item &it = items[sel];

            if (it.type == Item::EXIT) {
                unmountStick(stick);
                clearScreen();
                out("The USB stick can be pulled out.\n");
                return 0;
            }
            if (it.type == Item::ROW) {
                const RowState &s = st[it.row];
                vector<string> opts;
                vector<int> act;   // 1 install/update, 2 remove
                if (pkg && s.status != S_NOTINZIP) {
                    opts.push_back(s.status == S_INSTALL ? "Install" : s.status == S_UPDATE ? "Update"
                                   : s.status == S_OLDER ? "Install the OLDER one from the zip" : "Install again (repair)");
                    act.push_back(1);
                }
                if (s.kind == "addon" && s.onUnit) { opts.push_back("Remove"); act.push_back(2); }
                if (opts.empty()) { note = s.name + ": nothing to do (core program, not in this zip)"; break; }
                opts.push_back("Back");
                act.push_back(0);
                vector<string> info = {
                    "On the R36S: " + string(s.onUnit ? (s.unitDate.empty() ? "yes (date not known)" : s.unitDate) : "no"),
                    "In the zip:  " + string(s.status == S_NOTINZIP ? "no" : s.zipDate),
                    "Status:      " + string(statusText(s.status))};
                int c = choose(s.name, info, opts);
                if (c < 0 || act[c] == 0) break;
                if (act[c] == 1) {
                    vector<string> warn = {s.name + " from the Programs zip of " + pkg->date + "."};
                    if (s.onUnit) warn.push_back("The R36S's copy is saved to the stick first (backup).");
                    if (s.status == S_OLDER) warn.push_back("The zip is OLDER than what is on the R36S.");
                    if (!confirm(opts[c] + ": " + s.name + "?", warn)) break;
                    stepsStart(opts[c] + ": " + s.name);
                    installRows(*pkg, {s.id}, inst, false, stick, zips);
                } else {
                    if (!confirm("Remove " + s.name + "?", {"Only the program files are removed.",
                                                            "FastECU-Files (cars, logs, ROMs) stays."}))
                        break;
                    stepsStart("Remove: " + s.name);
                    removeRow(pkg, s.id, inst);
                }
                waitForA();
            } else if (it.type == Item::UPDATE_ALL) {
                vector<string> ids, names;
                for (const RowState &s : st)
                    if (s.onUnit && s.status == S_UPDATE) { ids.push_back(s.id); names.push_back("  " + s.name); }
                names.insert(names.begin(), "These are updated from the Programs zip of " + pkg->date + ":");
                names.push_back("");
                names.push_back("Their copies on the R36S are saved to the stick first (backup).");
                if (!confirm("Update all?", names)) break;
                stepsStart("Update all");
                installRows(*pkg, ids, inst, false, stick, zips);
                waitForA();
            } else if (it.type == Item::RESTORE) {
                vector<string> ids, lines = {"Puts back the programs saved on " + zips.backup.date + ":"};
                for (const Row &r : zips.backup.rows) {
                    ids.push_back(r.id);
                    lines.push_back("  " + r.name + "   (from " + r.date + ")");
                }
                lines.push_back("");
                lines.push_back("The backup stays on the stick.");
                if (!confirm("Restore backup?", lines)) break;
                stepsStart("Restore backup");
                installRows(zips.backup, ids, inst, true, stick, zips);
                waitForA();
            } else if (it.type == Item::DELETE_ZIP || it.type == Item::DELETE_OLDER) {
                const Package &z = it.type == Item::DELETE_ZIP ? zips.programs[0] : zips.programs.back();
                string name = z.zipPath.substr(stick.size() + 1);
                if (!confirm("Delete from the stick?", {name, "Programs zip of " + z.date}))
                    break;
                unlink(z.zipPath.c_str());
                sync();
                logf("deleted %s", z.zipPath.c_str());
                note = "Deleted: " + name;
            }
        }
    }
}

// ======================================================================= first setup (no screen)

static int firstSetup()
{
    string text;
    string ini = g_ports + "/package.ini";
    if (!readFile(ini, text)) { fprintf(stderr, "no %s\n", ini.c_str()); return 1; }
    Package pkg = parsePackage(text);
    Package inst = loadInstalled();
    int same = 0, menus = 0;
    for (const Row &r : pkg.rows) {
        bool on = rowOnUnit(r), ok = on && rowSame(r);
        printf("%-18s %s\n", r.name.c_str(), !on ? "not on this R36S" : ok ? "same as package.ini" : "different (shows Update)");
        if (ok) { setInstalledRow(inst, r, pkg.date, pkg.commit); same++; }
        if (on) menus += addMenus(r.menus);
    }
    saveInstalled(inst);
    unlink(ini.c_str());
    menuRefreshPrep();
    sync();
    printf("installed.ini: %d programs recorded; %d menu entries added; package.ini removed\n", same, menus);
    return 0;
}

// ======================================================================= main

int main(int argc, char **argv)
{
    bool first = false;
    for (int i = 1; i < argc; i++) {
        string a = argv[i];
        auto val = [&]() { return i + 1 < argc ? string(argv[++i]) : string(); };
        if (a == "--ports") g_ports = val();
        else if (a == "--tty") g_ttyPath = val();
        else if (a == "--log") g_logPath = val();
        else if (a == "--gamepad") g_gamepadPath = val();
        else if (a == "--stick") g_stickOverride = val();
        else if (a == "--keys-stdin") g_keysStdin = true;
        else if (a == "--first-setup") first = true;
        else if (a == "--version") { printf("%s\n", VERSION_TEXT); return 0; }
        else { fprintf(stderr, "unknown option %s\n", a.c_str()); return 2; }
    }
    if (g_ports.empty()) {
        char buf[4096];
        ssize_t n = readlink("/proc/self/exe", buf, sizeof buf - 1);
        if (n > 0) { buf[n] = 0; g_ports = dirOf(dirOf(dirOf(buf))); }   // ports/FastECU-R36S/app/progman
    }
    // full paths: zip and unzip run from inside the ports folder
    for (string *p : {&g_ports, &g_stickOverride}) {
        char real[4096];
        if (!p->empty() && realpath(p->c_str(), real)) *p = real;
    }
    if (!g_logPath.empty()) g_log = fopen(g_logPath.c_str(), "a");
    logf("%s started %s, ports %s", VERSION_TEXT, nowText().c_str(), g_ports.c_str());
    if (!isDir(g_ports + "/FastECU-R36S")) {
        fprintf(stderr, "no FastECU-R36S folder in %s\n", g_ports.c_str());
        return 1;
    }
    if (first) return firstSetup();

    if (!g_ttyPath.empty()) {
        g_tty = open(g_ttyPath.c_str(), O_WRONLY);
        if (g_tty < 0) g_tty = 1;
    }
    if (!g_keysStdin) {
        if (g_gamepadPath.empty()) g_gamepadPath = findGamepad();
        g_pad = open(g_gamepadPath.c_str(), O_RDONLY | O_NONBLOCK);
        logf("gamepad: %s (%s)", g_gamepadPath.c_str(), g_pad >= 0 ? "open" : strerror(errno));
    }
    int rc = mainLoop();
    out("\033[0m\n");
    logf("ended %s", nowText().c_str());
    return rc;
}
