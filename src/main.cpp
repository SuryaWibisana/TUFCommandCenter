// TUFCommandCenter: fan control for the ASUS TUF Gaming A15 (2022), FA507R series.
#define NOMINMAX
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <shlobj.h>
#include <tlhelp32.h>
#include <dwmapi.h>
#include <objidl.h>
#include <gdiplus.h>
#include <atomic>
#include <condition_variable>
#include <cwchar>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include "fan.h"
#include "gpu.h"
#include "update.h"
using namespace Gdiplus;
using std::wstring;

#define WIDE2(x) L##x
#define WIDE(x) WIDE2(x)
#define WVERSION WIDE(VERSION)
constexpr UINT WM_TRAY = WM_APP + 1, WM_SNAP = WM_APP + 2, WM_SHOWME = WM_APP + 3, WM_UPD = WM_APP + 4;
constexpr UINT_PTR T_REAPPLY = 1, T_COPIED = 2, T_CHECK = 3;

// ---------- Settings ----------
static wstring g_ini;
static wstring wide(const std::string& s) { return wstring(s.begin(), s.end()); }
static std::string narrow(const wstring& s) { std::string o; for (wchar_t c : s) o += c < 128 ? char(c) : '?'; return o; }
static wstring load(const wstring& k) { wchar_t b[256]; GetPrivateProfileStringW(L"TUFCommandCenter", k.c_str(), L"", b, 256, g_ini.c_str()); return b; }
static void save(const wstring& k, const wstring& v) { WritePrivateProfileStringW(L"TUFCommandCenter", k.c_str(), v.c_str(), g_ini.c_str()); }
static wstring key(const wchar_t* what, int mode, int fanNo) { return wstring(what) + std::to_wstring(mode) + (fanNo ? L"_gpu" : L"_cpu"); }

static const wchar_t* RUN = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
static bool autostart() { return RegGetValueW(HKEY_CURRENT_USER, RUN, L"TUFCommandCenter", RRF_RT_REG_SZ, nullptr, nullptr, nullptr) == ERROR_SUCCESS; }
static void setAutostart(bool on) {
    if (!on) { RegDeleteKeyValueW(HKEY_CURRENT_USER, RUN, L"TUFCommandCenter"); return; }
    wchar_t exe[MAX_PATH]; GetModuleFileNameW(nullptr, exe, MAX_PATH);
    wstring c = L"\"" + wstring(exe) + L"\" --tray";
    RegSetKeyValueW(HKEY_CURRENT_USER, RUN, L"TUFCommandCenter", REG_SZ, c.c_str(), DWORD((c.size() + 1) * 2));
}
// Version 1.0 was called FanDeck. Its settings and startup entry are taken over once.
static void takeOverOldName(const wstring& appdata) {
    if (GetFileAttributesW(g_ini.c_str()) == INVALID_FILE_ATTRIBUTES) {
        std::vector<wchar_t> b(32768);
        if (GetPrivateProfileSectionW(L"FanDeck", b.data(), DWORD(b.size()), (appdata + L"\\FanDeck\\settings.ini").c_str())) WritePrivateProfileSectionW(L"TUFCommandCenter", b.data(), g_ini.c_str());
    }
    if (RegGetValueW(HKEY_CURRENT_USER, RUN, L"FanDeck", RRF_RT_REG_SZ, nullptr, nullptr, nullptr) == ERROR_SUCCESS) { RegDeleteKeyValueW(HKEY_CURRENT_USER, RUN, L"FanDeck"); setAutostart(true); }
}
static bool lightFlag(const wchar_t* name) {
    DWORD v = 0, n = 4;
    return RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", name, RRF_RT_REG_DWORD, nullptr, &v, &n) == ERROR_SUCCESS && v == 1;
}
static wstring product() {
    wchar_t b[128] = L""; DWORD n = sizeof b;
    RegGetValueW(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\BIOS", L"SystemProductName", RRF_RT_REG_SZ, nullptr, b, &n);
    return b;
}
static wstring rival() {
    wstring found;
    HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (s == INVALID_HANDLE_VALUE) return found;
    PROCESSENTRY32W e{}; e.dwSize = sizeof e;
    for (BOOL ok = Process32FirstW(s, &e); ok; ok = Process32NextW(s, &e)) {
        if (!_wcsicmp(e.szExeFile, L"GHelper.exe")) found = L"G-Helper";
        else if (!_wcsicmp(e.szExeFile, L"FanDeck.exe")) found = L"FanDeck, the old version,";
        else if (found.empty() && !_wcsnicmp(e.szExeFile, L"ArmouryCrate", 12)) found = L"Armoury Crate";
    }
    CloseHandle(s);
    return found;
}

// ---------- Worker: every firmware call happens on this one thread ----------
enum class Link { Starting, Ok, NoDriver, WrongModel };
struct Snapshot {
    Link link = Link::Starting; fan::Reading r; int mode = -1; bool haveFactory = false; fan::Curve factory[3][2]; bool real[3][2] = {};
    bool gpuAsleep = false; std::string gpuNote, notes[3][2];
    bool result = false, resultOk = false; wstring rival;
};
struct Want { int mode = -1; bool custom = false, full = false, setMode = true; fan::Curve c[2]; };

class Worker {
    HWND hwnd; bool demo; wstring model;
    std::mutex m; std::condition_variable cv; std::thread th;
    std::unique_ptr<Want> want; bool stop = false, restore = false; int restoreMode = 0;
    void post(const Snapshot& s) { auto* p = new Snapshot(s); if (!PostMessageW(hwnd, WM_SNAP, 0, LPARAM(p))) delete p; }
    static bool apply(fan::Firmware& fw, const Want& w) {
        if (w.setMode && !fw.setMode(w.mode)) return false;
        if (!w.full && !w.custom) return true;
        if (w.setMode) Sleep(150); // the firmware loads its own curve first
        fan::Curve f = fan::fullSpeed();
        bool ok = true;
        for (int i = 0; i < 2; i++) ok = fw.setCurve(i, w.full ? f : w.c[i]) && ok;
        if (!ok) fw.setMode(w.mode); // never leave one fan custom and the other not
        return ok;
    }
    void run() {
        Snapshot s; HANDLE h = INVALID_HANDLE_VALUE; fan::FakeLaptop lap; fan::Io io;
        if (demo) { for (int i = 0; i < 9; i++) lap.advance(); io = [&](const fan::Bytes& in, uint8_t (&o)[16]) { return lap(in, o); }; }
        else {
            io = [&](const fan::Bytes& in, uint8_t (&o)[16]) { DWORD n = 0; return DeviceIoControl(h, fan::IOCTL, (void*)in.data(), DWORD(in.size()), o, 16, &n, nullptr) != 0; };
        }
        fan::Firmware fw(io);
        fan::RawIo raw = [&](const fan::Bytes& in, uint8_t* o, int size) {
            if (demo) { uint8_t b[16]; lap(in, b); memcpy(o, b, 16); return 16; }
            DWORD n = 0; return DeviceIoControl(h, fan::IOCTL, (void*)in.data(), DWORD(in.size()), o, DWORD(size), &n, nullptr) ? int(n) : -int(GetLastError());
        };
        bool fits = demo || model.find(L"FA507R") != wstring::npos;
        for (int beat = 0;; beat++) {
            if (!fits) s.link = Link::WrongModel;
            else if (!demo && h == INVALID_HANDLE_VALUE) {
                h = CreateFileW(L"\\\\.\\ATKACPI", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
                s.link = h == INVALID_HANDLE_VALUE ? Link::NoDriver : Link::Ok;
            } else s.link = Link::Ok;
            std::unique_ptr<Want> job; bool quitting;
            { std::lock_guard<std::mutex> l(m); if (s.link == Link::Ok) job = std::move(want); quitting = stop; }
            s.result = false;
            if (s.link == Link::Ok) {
                if (!s.haveFactory) {
                    s.mode = fw.mode(); s.haveFactory = true;
                    for (int k = 0; k < 3; k++) for (int i = 0; i < 2; i++) {
                        // Kept from the first run: a later read could return a custom curve instead.
                        wstring n = key(L"asus", k, i);
                        if (!demo && fan::parse(narrow(load(n)), s.factory[k][i])) { s.real[k][i] = true; s.notes[k][i] = "saved"; continue; }
                        s.real[k][i] = fan::factoryCurve(raw, i, k, s.factory[k][i], s.notes[k][i]);
                        if (s.real[k][i]) { if (!demo) save(n, wide(fan::text(s.factory[k][i]))); }
                        else s.factory[k][i] = fan::fallback(k, i == 1);
                    }
                }
                if (job && !quitting) { s.result = true; s.resultOk = apply(fw, *job); }
                if (quitting) { if (restore) fw.setMode(restoreMode); break; }
                if (demo) lap.advance();
                s.r = fw.sensors(); s.gpuAsleep = false;
                if (s.r.temp[1] < 0 && !demo) {
                    gpu::Power p = gpu::power(); s.gpuAsleep = p == gpu::Power::Asleep;
                    // Asking the driver can keep the GPU awake, so only ask while someone is looking.
                    if (s.gpuAsleep) s.gpuNote = "asleep";
                    else if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) s.gpuNote = "not read in tray";
                    else s.r.temp[1] = gpu::temperature(s.gpuNote);
                }
            } else if (quitting) break;
            if (beat % 5 == 0) s.rival = demo ? L"" : rival();
            post(s);
            std::unique_lock<std::mutex> l(m);
            cv.wait_for(l, std::chrono::milliseconds(1000), [&] { return stop || (want && s.link == Link::Ok); });
        }
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    }
public:
    Worker(HWND w, bool d, wstring p) : hwnd(w), demo(d), model(std::move(p)) { th = std::thread([this] { run(); }); }
    void send(const Want& w) {
        std::lock_guard<std::mutex> l(m);
        bool mustSet = w.setMode || (want && want->setMode);
        want = std::make_unique<Want>(w); want->setMode = mustSet;
        cv.notify_all();
    }
    void finish(bool backToAsus, int mode) {
        { std::lock_guard<std::mutex> l(m); stop = true; restore = backToAsus; restoreMode = mode; cv.notify_all(); }
        if (th.joinable()) th.join();
    }
};

// ---------- Look ----------
struct Theme { ARGB bg, card, line, text, dim, accent, onAccent, track, warn, bad, cpu, gpu; };
static const Theme DARK{0xFF14171A, 0xFF1D2226, 0xFF313A40, 0xFFF0F3F4, 0xFFA0ABB1, 0xFFFFA23A, 0xFF2A1600, 0xFF343E45, 0xFFF2C14B, 0xFFFF7A6B, 0xFFFFA23A, 0xFF5CB8FF};
static const Theme LIGHT{0xFFF3F4F5, 0xFFFFFFFF, 0xFFD9DEE1, 0xFF181E22, 0xFF58646B, 0xFFA85200, 0xFFFFFFFF, 0xFFD5DBDF, 0xFF8A5E00, 0xFFBF3328, 0xFFA85200, 0xFF0F67AD};

constexpr float W = 440, H = 688;
enum Hit { None = -1, HSilent, HBalanced, HTurbo, HCustom, HTabCpu, HTabGpu, HReset, HPlot, HFull, HAuto, HDiag, HUpdate, HITS };
static const RectF PLOT(66, 322, 332, 176);
static RectF area(int h) {
    switch (h) {
        case HSilent: return {20, 178, 128, 40};
        case HBalanced: return {156, 178, 128, 40};
        case HTurbo: return {292, 178, 128, 40};
        case HCustom: return {20, 226, 400, 40};
        case HTabCpu: return {32, 280, 76, 28};
        case HTabGpu: return {112, 280, 76, 28};
        case HReset: return {300, 280, 108, 28};
        case HPlot: return {PLOT.X - 12, PLOT.Y - 10, PLOT.Width + 24, PLOT.Height + 20};
        case HFull: return {20, 542, 400, 40};
        case HAuto: return {20, 584, 400, 40};
        case HDiag: return {300, 630, 120, 26};
        case HUpdate: return {20, 654, 400, 26};
    }
    return {};
}

struct App {
    HWND hwnd = nullptr; bool demo = false, light = false; Worker* worker = nullptr; update::Updater* updater = nullptr; update::Report upd; wstring model;
    Snapshot s; int mode = -1; bool custom[3] = {}; fan::Curve mine[3][2]; bool haveMine = false, full = false, autorun = false;
    int tab = 0, hover = None, focus = None, point = 0, hoverPoint = -1; int checks = 0; bool drag = false, copied = false, failed = false;
    HICON tray = nullptr; wstring tip; UINT taskbarMsg = 0; std::deque<wstring> log; ULONGLONG t0 = GetTickCount64();

    int shown() const { return mode >= 0 ? mode : s.mode >= 0 ? s.mode : 0; }
    bool ready() const { return s.link == Link::Ok && haveMine; }
    bool editing() const { return ready() && custom[shown()] && !full; }
    const fan::Curve& curve() const { int k = shown(); return custom[k] ? mine[k][tab] : s.factory[k][tab]; }
    void say(const wstring& t) { if (log.size() > 80) log.pop_front(); log.push_back(std::to_wstring((GetTickCount64() - t0) / 1000) + L"s " + t); }
    void paint() { InvalidateRect(hwnd, nullptr, FALSE); }

    void apply(bool setMode) {
        if (!ready()) return;
        if (mode < 0) { mode = shown(); }
        Want w; w.mode = mode; w.custom = custom[mode]; w.full = full; w.setMode = setMode; w.c[0] = mine[mode][0]; w.c[1] = mine[mode][1];
        worker->send(w); checks = 0; SetTimer(hwnd, T_CHECK, 5000, nullptr);
        if (!demo) save(L"mode", std::to_wstring(mode));
        static const wchar_t* n[] = {L"Balanced", L"Turbo", L"Silent"};
        say(wstring(L"apply ") + n[mode] + (full ? L", full speed" : custom[mode] ? L", own curve" : L", ASUS curve"));
    }
    bool updBusy() const { return upd.state == update::State::Checking || upd.state == update::State::Installing || upd.state == update::State::Restart; }
    wstring updText() const {
        switch (upd.state) {
            case update::State::Checking: return L"Checking for updates...";
            case update::State::Current: return L"Up to date. Check again";
            case update::State::Available: return L"Update to " + upd.text;
            case update::State::Installing: case update::State::Restart: return L"Updating...";
            case update::State::Failed: return upd.text + L". Try again";
            default: return L"Check for updates";
        }
    }
    void onUpdate(const update::Report& r) {
        upd = r; say(L"update: " + updText()); paint();
        if (r.state == update::State::Restart) { DestroyWindow(hwnd); return; }
        if (r.state == update::State::Available && !r.asked) {
            NOTIFYICONDATAW d{}; d.cbSize = sizeof d; d.hWnd = hwnd; d.uID = 1; d.uFlags = NIF_INFO; d.dwInfoFlags = NIIF_INFO | NIIF_RESPECT_QUIET_TIME;
            wcscpy(d.szInfoTitle, L"TUFCommandCenter update"); wcsncpy(d.szInfo, (L"Version " + r.text + L" is ready to install. Click to open TUFCommandCenter.").c_str(), 255);
            Shell_NotifyIconW(NIM_MODIFY, &d);
        }
    }
    void storeCurves() { if (!demo) for (int i = 0; i < 2; i++) save(key(L"curve", mode, i), wide(fan::text(mine[mode][i]))); }

    void onSnap(const Snapshot& n) {
        Link was = s.link; bool first = n.haveFactory && !haveMine;
        if (n.link != was) say(n.link == Link::Ok ? L"driver open" : n.link == Link::NoDriver ? L"no ATKACPI driver" : L"model not supported");
        s = n;
        if (n.result) { failed = !n.resultOk; say(n.resultOk ? L"firmware accepted it" : L"firmware refused it"); if (failed) full = false; }
        if (first) {
            haveMine = true;
            for (int k = 0; k < 3; k++) for (int i = 0; i < 2; i++) {
                fan::Curve c;
                mine[k][i] = !demo && fan::parse(narrow(load(key(L"curve", k, i))), c) ? fan::tidy(c) : s.factory[k][i];
                say(key(L"factory", k, i) + (s.real[k][i] ? L" real " : L" ESTIMATE ") + wide(fan::text(s.factory[k][i])) + L" raw " + wide(s.notes[k][i]));
            }
            for (int k = 0; k < 3; k++) custom[k] = !demo && load(L"custom" + std::to_wstring(k)) == L"1";
            // On a first run nothing is changed until the user picks something.
            wstring saved = demo ? L"" : load(L"mode");
            if (saved == L"0" || saved == L"1" || saved == L"2") { mode = saved[0] - L'0'; apply(true); }
        }
        updateTray(); paint();
    }
    void act(int h) {
        if (h == HDiag) { copyDiag(); return; }
        if (h == HUpdate) { if (updater && !updBusy()) updater->send(upd.state == update::State::Available, !IsWindowVisible(hwnd)); return; }
        if (h == HAuto) { setAutostart(!autorun); autorun = autostart(); paint(); return; }
        if (h == HTabCpu || h == HTabGpu) { tab = h == HTabGpu; hoverPoint = -1; paint(); return; }
        if (!ready()) return;
        switch (h) {
            case HSilent: case HBalanced: case HTurbo: mode = h == HSilent ? fan::Silent : h == HTurbo ? fan::Turbo : fan::Balanced; full = false; apply(true); break;
            case HCustom: {
                mode = shown(); full = false; custom[mode] = !custom[mode];
                if (!demo) save(L"custom" + std::to_wstring(mode), custom[mode] ? L"1" : L"0");
                if (custom[mode]) storeCurves();
                apply(true); break;
            }
            case HReset: if (editing()) { mode = shown(); mine[mode][tab] = s.factory[mode][tab]; storeCurves(); apply(false); } break;
            case HFull: full = !full; apply(true); break;
        }
        updateTray(); paint();
    }
    void movePoint(int t, int p) { mode = shown(); mine[mode][tab] = fan::move(mine[mode][tab], point, t, p); paint(); }
    void commit() { storeCurves(); apply(false); }

    wstring status(ARGB& c, const Theme& t) const {
        c = t.bad;
        if (s.link == Link::WrongModel) return L"Made for FA507R models, so controls are off on this PC";
        if (s.link == Link::NoDriver) return L"ASUS System Control Interface driver not found";
        if (failed) return L"The laptop refused that setting. ASUS control is back on";
        if (!s.rival.empty()) { c = t.warn; return s.rival + L" is running and may override TUFCommandCenter"; }
        c = t.dim;
        if (s.link == Link::Starting) return L"Connecting to the laptop's fan controller";
        if (full) { c = t.text; return s.gpuAsleep ? L"Full speed. The GPU is asleep, so its fan may stop"
            : std::min(s.r.rpm[0], s.r.rpm[1]) < 5500 ? L"Full speed. Fans can take over a minute to get there" : L"Both fans at full speed"; }
        if (mode < 0) return L"ASUS is in control. Pick a mode to take over";
        return custom[mode] ? L"Running your curve" : L"Running ASUS's curve";
    }

    void copyDiag() {
        wstring d = L"TUFCommandCenter " WVERSION L"\r\nPC: " + model + L"\r\nmode " + std::to_wstring(mode) + L", reported " + std::to_wstring(s.mode)
            + L", rival " + (s.rival.empty() ? L"none" : s.rival) + L"\r\ntemps " + std::to_wstring(s.r.temp[0]) + L"/" + std::to_wstring(s.r.temp[1])
            + L" fans " + std::to_wstring(s.r.rpm[0]) + L"/" + std::to_wstring(s.r.rpm[1]) + L", gpu " + wide(s.gpuNote) + L"\r\n";
        for (auto& l : log) d += l + L"\r\n";
        if (!OpenClipboard(hwnd)) return;
        EmptyClipboard();
        if (HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, (d.size() + 1) * 2)) {
            memcpy(GlobalLock(g), d.c_str(), (d.size() + 1) * 2); GlobalUnlock(g);
            if (!SetClipboardData(CF_UNICODETEXT, g)) GlobalFree(g);
        }
        CloseClipboard(); copied = true; SetTimer(hwnd, T_COPIED, 2500, nullptr); paint();
    }
    void updateTray(bool force = false);
};
static App* A;

// ---------- Drawing ----------
struct Pen2D {
    Graphics& g;
    void path(GraphicsPath& p, RectF r, float rad) {
        float d = std::max(0.1f, std::min({rad * 2, r.Width, r.Height}));
        p.AddArc(r.X, r.Y, d, d, 180, 90); p.AddArc(r.GetRight() - d, r.Y, d, d, 270, 90);
        p.AddArc(r.GetRight() - d, r.GetBottom() - d, d, d, 0, 90); p.AddArc(r.X, r.GetBottom() - d, d, d, 90, 90); p.CloseFigure();
    }
    void box(RectF r, float rad, ARGB c) { GraphicsPath p; path(p, r, rad); SolidBrush b(c); g.FillPath(&b, &p); }
    void frame(RectF r, float rad, float w, ARGB c) { GraphicsPath p; path(p, r, rad); Pen n(c, w); g.DrawPath(&n, &p); }
    void dot(float x, float y, float r, ARGB c) { SolidBrush b(c); g.FillEllipse(&b, x - r, y - r, 2 * r, 2 * r); }
    void line(float x1, float y1, float x2, float y2, float w, ARGB c, bool dash = false) { Pen n(c, w); if (dash) n.SetDashStyle(DashStyleDash); g.DrawLine(&n, x1, y1, x2, y2); }
    void text(const wstring& s, RectF r, float px, bool bold, StringAlignment al, ARGB c) {
        FontFamily semi(L"Segoe UI Semibold"), base(L"Segoe UI");
        const FontFamily* f = bold && semi.IsAvailable() ? &semi : base.IsAvailable() ? &base : FontFamily::GenericSansSerif();
        Font font(f, px, bold && !semi.IsAvailable() ? FontStyleBold : FontStyleRegular, UnitPixel);
        StringFormat sf(StringFormatFlagsNoWrap); sf.SetAlignment(al); sf.SetLineAlignment(StringAlignmentCenter); sf.SetTrimming(StringTrimmingEllipsisCharacter);
        SolidBrush b(c); g.DrawString(s.c_str(), -1, &font, r, &sf, &b);
    }
};
static float px(int t) { return PLOT.X + PLOT.Width * float(t - fan::T_MIN) / float(fan::T_MAX - fan::T_MIN); }
static float py(int p) { return PLOT.GetBottom() - PLOT.Height * float(p) / 100; }
static wstring num(int v, const wchar_t* unit) { return v < 0 ? L"--" : std::to_wstring(v) + unit; }

static void drawWindow(Graphics& g, const App& a) {
    const Theme& t = a.light ? LIGHT : DARK; Pen2D d{g};
    const auto L = StringAlignmentNear, C = StringAlignmentCenter, R = StringAlignmentFar;
    g.Clear(t.bg);
    d.text(L"TUF Gaming A15 fans", {18, 12, 400, 32}, 21, true, L, t.text);
    ARGB sc; wstring st = a.status(sc, t);
    d.text(st, {18, 43, 404, 24}, 13, false, L, sc);

    for (int i = 0; i < 2; i++) {
        RectF q(20.f + 206 * i, 76, 194, 90); ARGB col = i ? t.gpu : t.cpu;
        d.box(q, 10, t.card);
        d.text(i ? L"GPU" : L"CPU", {q.X + 12, q.Y + 8, 60, 20}, 13, true, L, col);
        if (i && a.s.gpuAsleep && a.s.r.temp[1] < 0) d.text(L"Asleep", {q.X + 12, q.Y + 28, 90, 34}, 17, true, L, t.dim);
        else d.text(num(a.s.r.temp[i], L"\u00B0C"), {q.X + 12, q.Y + 28, 90, 34}, 25, true, L, t.text);
        d.text(num(a.s.r.rpm[i], L""), {q.X + 92, q.Y + 28, 92, 34}, 21, true, R, t.text);
        d.text(L"rpm", {q.X + 92, q.Y + 8, 92, 20}, 13, false, R, t.dim);
        RectF bar(q.X + 14, q.Y + 71, q.Width - 28, 6);
        d.box(bar, 3, t.track);
        if (a.s.r.rpm[i] > 0) { bar.Width = std::max(6.f, bar.Width * std::min(1.f, a.s.r.rpm[i] / 6400.f)); d.box(bar, 3, col); }
    }

    const bool on = a.ready(); const int m = a.shown();
    static const wchar_t* names[] = {L"Silent", L"Balanced", L"Turbo"}; static const int modes[] = {fan::Silent, fan::Balanced, fan::Turbo};
    for (int i = 0; i < 3; i++) {
        RectF q = area(HSilent + i); bool sel = on && a.mode == modes[i];
        d.box(q, 8, sel ? t.accent : t.card);
        if (!sel) d.frame(q, 8, 1, on && a.hover == HSilent + i ? t.dim : t.line);
        d.text(names[i], q, 14.5f, true, C, sel ? t.onAccent : on ? t.text : t.dim);
    }
    auto toggle = [&](int h, const wchar_t* label, bool v, bool enabled) {
        RectF q = area(h), s(q.GetRight() - 46, q.Y + 9, 42, 22);
        d.text(label, {q.X - 2, q.Y, 330, q.Height}, 14, false, L, enabled ? t.text : t.dim);
        d.box(s, 11, v ? t.accent : t.track);
        if (enabled && a.hover == h) d.frame(s, 11, 1.5f, t.dim);
        d.dot(v ? s.X + 31 : s.X + 11, s.Y + 11, 8, v ? t.onAccent : t.dim);
    };
    static const wchar_t* own[] = {L"Use my own curve in Balanced", L"Use my own curve in Turbo", L"Use my own curve in Silent"};
    toggle(HCustom, own[m], on && a.custom[m], on);

    // Curve editor
    d.box({20, 270, 400, 262}, 10, t.card);
    ARGB col = a.tab ? t.gpu : t.cpu; bool edit = a.editing();
    for (int i = 0; i < 2; i++) {
        RectF q = area(HTabCpu + i); bool sel = a.tab == i;
        if (sel) d.box(q, 6, t.track);
        d.text(i ? L"GPU fan" : L"CPU fan", q, 13, true, C, sel || a.hover == HTabCpu + i ? t.text : t.dim);
    }
    for (int p = 0; p <= 100; p += 25) { d.line(PLOT.X, py(p), PLOT.GetRight(), py(p), 1, t.line); d.text(std::to_wstring(p) + L"%", {22, py(p) - 9, 40, 18}, 11.5f, false, R, t.dim); }
    for (int k = 30; k <= 100; k += 10) d.text(std::to_wstring(k) + L"\u00B0", {px(k) - 20, PLOT.GetBottom() + 6, 42, 18}, 11.5f, false, C, t.dim);
    if (on) {
        std::vector<PointF> f{{px(60), py(0)}};
        for (int k = 60; k <= 100; k++) f.push_back({px(k), py(fan::floorAt(k))});
        f.push_back({px(100), py(0)});
        SolidBrush fb((t.bad & 0xFFFFFF) | 0x38000000); g.FillPolygon(&fb, f.data(), INT(f.size()));
        fan::Curve c = a.full ? fan::fullSpeed() : a.curve();
        ARGB lc = edit || a.full ? col : t.dim;
        std::vector<PointF> v{{PLOT.X, py(c.p[0])}};
        for (int i = 0; i < fan::N; i++) v.push_back({px(c.t[i]), py(c.p[i])});
        v.push_back({PLOT.GetRight(), py(c.p[fan::N - 1])});
        int now = a.s.r.temp[a.tab];
        if (now >= fan::T_MIN && now <= fan::T_MAX) d.line(px(now), PLOT.Y, px(now), PLOT.GetBottom(), 1.5f, t.dim, true);
        Pen n(lc, 2.5f); n.SetLineJoin(LineJoinRound); g.DrawLines(&n, v.data(), INT(v.size()));
        if (edit) for (int i = 0; i < fan::N; i++) {
            bool act = (a.drag || a.focus == HPlot) ? i == a.point : i == a.hoverPoint;
            d.dot(px(c.t[i]), py(c.p[i]), act ? 8.f : 6.f, col); d.dot(px(c.t[i]), py(c.p[i]), act ? 4.f : 3.f, t.card);
        }
        int sp = a.drag || a.focus == HPlot ? a.point : a.hoverPoint;
        wstring note = a.full ? L"Full speed" : !a.custom[m] ? a.s.real[m][a.tab] ? L"ASUS curve" : L"ASUS curve (estimate)" : sp >= 0 ? std::to_wstring(c.t[sp]) + L"\u00B0C, " + std::to_wstring(c.p[sp]) + L"%" : L"";
        if (!note.empty() && edit) d.text(note, {190, 280, 108, 28}, 13, true, C, t.text);
        else if (!note.empty()) d.text(note, {200, 280, 206, 28}, 13, false, R, t.dim);
        if (edit) d.text(L"Reset curve", area(HReset), 12.5f, false, R, a.hover == HReset ? t.text : t.accent);
    }
    toggle(HFull, L"Full speed", a.full, on);
    toggle(HAuto, L"Start with Windows", a.autorun, true);
    d.text(L"Version " WVERSION, {18, 630, 200, 26}, 12, false, L, t.dim);
    d.text(a.copied ? L"Copied" : L"Copy diagnostics", area(HDiag), 12, false, R, a.hover == HDiag ? t.text : t.accent);

    d.text(a.updText(), {18, 654, 402, 26}, 12, a.upd.state == update::State::Available, L, a.updBusy() ? t.dim : a.hover == HUpdate ? t.text : t.accent);

    if (a.focus != None) { RectF q = area(a.focus); if (a.focus != HPlot) { q.Inflate(3, a.focus <= HTurbo ? 3.f : -2.f); } d.frame(q, 8, 2, t.text); }
}

void App::updateTray(bool force) {
    wstring n = L"CPU " + num(s.r.temp[0], L"\u00B0C") + L", " + num(s.r.rpm[0], L" rpm") + L"\nGPU " + (s.gpuAsleep ? wstring(L"asleep") : s.r.temp[1] < 0 ? wstring(L"fan") : num(s.r.temp[1], L"\u00B0C")) + L", " + num(s.r.rpm[1], L" rpm");
    if (s.link == Link::NoDriver || s.link == Link::WrongModel) n = L"TUFCommandCenter: no control on this PC";
    if (n == tip && !force) return;
    bool lt = lightFlag(L"SystemUsesLightTheme");
    int z = std::max(16, GetSystemMetricsForDpi(SM_CXSMICON, GetDpiForWindow(hwnd)));
    Bitmap bmp(z, z, PixelFormat32bppARGB);
    {
        Graphics g(&bmp); g.SetSmoothingMode(SmoothingModeAntiAlias); g.SetTextRenderingHint(TextRenderingHintAntiAliasGridFit); g.ScaleTransform(z / 16.f, z / 16.f);
        Pen2D d{g}; int t = s.r.temp[0];
        ARGB c = t >= 90 ? (lt ? LIGHT : DARK).bad : lt ? 0xFF181E22 : 0xFFFFFFFF;
        d.text(t < 0 ? L"--" : std::to_wstring(t), {-6, -3, 28, 20}, t > 99 ? 9.f : 12.f, true, StringAlignmentCenter, c);
        d.box({1, 14, 14, 2}, 1, full ? DARK.bad : lt ? LIGHT.accent : DARK.accent);
    }
    HICON ic = nullptr; bmp.GetHICON(&ic);
    NOTIFYICONDATAW d{}; d.cbSize = sizeof d; d.hWnd = hwnd; d.uID = 1; d.uFlags = NIF_ICON | NIF_TIP | NIF_MESSAGE; d.uCallbackMessage = WM_TRAY; d.hIcon = ic;
    wcsncpy(d.szTip, n.c_str(), 127);
    bool ok = Shell_NotifyIconW(NIM_MODIFY, &d) || Shell_NotifyIconW(NIM_ADD, &d);
    if (tray) DestroyIcon(tray);
    tray = ic; tip = ok ? n : L"";
}

// ---------- Window ----------
static float scaleOf(HWND h) { UINT d = GetDpiForWindow(h); return (d ? d : 96) / 96.f; }
static void showMain(HWND h) { ShowWindow(h, SW_SHOW); ShowWindow(h, SW_RESTORE); SetForegroundWindow(h); }
static void title(HWND h) {
    BOOL dark = !A->light; DwmSetWindowAttribute(h, 20, &dark, sizeof dark);
    ARGB c = (A->light ? LIGHT : DARK).bg; COLORREF b = RGB(c >> 16 & 255, c >> 8 & 255, c & 255); DwmSetWindowAttribute(h, 35, &b, sizeof b);
}
constexpr DWORD STYLE = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
static SIZE outer(float k) { RECT r{0, 0, LONG(W * k + .5f), LONG(H * k + .5f)}; AdjustWindowRectExForDpi(&r, STYLE, FALSE, 0, UINT(k * 96)); return {r.right - r.left, r.bottom - r.top}; }
static void place(HWND h) {
    SIZE z = outer(scaleOf(h)); RECT w{}; SystemParametersInfoW(SPI_GETWORKAREA, 0, &w, 0);
    SetWindowPos(h, nullptr, (w.left + w.right - z.cx) / 2, std::max(w.top, (w.top + w.bottom - z.cy) / 2), z.cx, z.cy, SWP_NOZORDER);
}
static bool usable(int h) {
    if (h == HAuto || h == HDiag || h == HUpdate || h == HTabCpu || h == HTabGpu) return true;
    return h == HReset || h == HPlot ? A->editing() : A->ready();
}
static int hitAt(PointF p) { for (int i = 0; i < HITS; i++) if (i != HPlot && area(i).Contains(p)) return usable(i) ? i : None; return None; }
static int pointAt(PointF p) {
    if (!A->editing()) return -1;
    const fan::Curve& c = A->curve(); int best = -1; float bd = 18 * 18;
    for (int i = 0; i < fan::N; i++) { float x = px(c.t[i]) - p.X, y = py(c.p[i]) - p.Y, q = x * x + y * y; if (q < bd) { bd = q; best = i; } }
    return best;
}
static void dragTo(PointF p) {
    int t = int(std::lround((p.X - PLOT.X) / PLOT.Width * (fan::T_MAX - fan::T_MIN))) + fan::T_MIN;
    A->movePoint(t, int(std::lround((PLOT.GetBottom() - p.Y) / PLOT.Height * 100)));
}
static void trayMenu(HWND h) {
    HMENU m = CreatePopupMenu(); UINT dis = A->ready() ? 0 : MF_GRAYED; int k = A->mode;
    AppendMenuW(m, 0, 1, L"Open TUFCommandCenter"); AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, dis | (k == fan::Silent ? MF_CHECKED : 0), 2, L"Silent");
    AppendMenuW(m, dis | (k == fan::Balanced ? MF_CHECKED : 0), 3, L"Balanced");
    AppendMenuW(m, dis | (k == fan::Turbo ? MF_CHECKED : 0), 4, L"Turbo");
    AppendMenuW(m, dis | (A->full ? MF_CHECKED : 0), 5, L"Full speed");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr); AppendMenuW(m, 0, 6, L"Quit and return fans to ASUS");
    SetMenuDefaultItem(m, 1, FALSE);
    POINT p; GetCursorPos(&p); SetForegroundWindow(h);
    int c = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, p.x, p.y, 0, h, nullptr); DestroyMenu(m);
    switch (c) { case 1: showMain(h); break; case 2: A->act(HSilent); break; case 3: A->act(HBalanced); break; case 4: A->act(HTurbo); break; case 5: A->act(HFull); break; case 6: DestroyWindow(h); }
}

static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (!A || !A->hwnd) return DefWindowProcW(h, m, w, l);
    auto at = [&] { float k = scaleOf(h); return PointF(GET_X_LPARAM(l) / k, GET_Y_LPARAM(l) / k); };
    if (m == A->taskbarMsg) { A->updateTray(true); return 0; }
    switch (m) {
        case WM_SNAP: { std::unique_ptr<Snapshot> s((Snapshot*)l); A->onSnap(*s); return 0; }
        case WM_UPD: { std::unique_ptr<update::Report> r((update::Report*)l); A->onUpdate(*r); return 0; }
        case WM_SHOWME: showMain(h); return 0;
        case WM_TRAY: if (l == WM_LBUTTONUP || l == NIN_BALLOONUSERCLICK) showMain(h); else if (l == WM_RBUTTONUP) trayMenu(h); return 0;
        case WM_TIMER:
            KillTimer(h, w);
            if (w == T_COPIED) { A->copied = false; A->paint(); }
            if (w == T_CHECK && ++A->checks < 8) SetTimer(h, T_CHECK, 5000, nullptr);
            if (w == T_CHECK) A->say(std::to_wstring(A->checks * 5) + L" s later: temps " + std::to_wstring(A->s.r.temp[0]) + L"/" + std::to_wstring(A->s.r.temp[1]) + L" fans " + std::to_wstring(A->s.r.rpm[0]) + L"/" + std::to_wstring(A->s.r.rpm[1]));
            if (w == T_REAPPLY && A->mode >= 0) { A->say(L"power changed"); A->apply(true); }
            return 0;
        // The firmware may load its own settings after sleep or when the charger is plugged in or out.
        case WM_POWERBROADCAST: if (w == PBT_APMRESUMEAUTOMATIC || w == PBT_APMPOWERSTATUSCHANGE) SetTimer(h, T_REAPPLY, 3000, nullptr); return TRUE;
        case WM_ERASEBKGND: return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps); RECT r; GetClientRect(h, &r);
            if (r.right > 0 && r.bottom > 0) {
                Bitmap b(r.right, r.bottom, PixelFormat32bppPARGB);
                { Graphics g(&b); float k = scaleOf(h); g.SetSmoothingMode(SmoothingModeAntiAlias); g.SetPixelOffsetMode(PixelOffsetModeHalf); g.SetTextRenderingHint(TextRenderingHintClearTypeGridFit); g.ScaleTransform(k, k); drawWindow(g, *A); }
                Graphics s(dc); s.DrawImage(&b, 0, 0, r.right, r.bottom);
            }
            EndPaint(h, &ps); return 0;
        }
        case WM_MOUSEMOVE: {
            PointF p = at();
            if (A->drag) { dragTo(p); return 0; }
            TRACKMOUSEEVENT t{sizeof t, TME_LEAVE, h, 0}; TrackMouseEvent(&t);
            int i = hitAt(p), q = pointAt(p);
            if (i != A->hover || q != A->hoverPoint) { A->hover = i; A->hoverPoint = q; A->paint(); }
            return 0;
        }
        case WM_MOUSELEAVE: A->hover = None; if (!A->drag) A->hoverPoint = -1; A->paint(); return 0;
        case WM_SETCURSOR: if (LOWORD(l) == HTCLIENT) { SetCursor(LoadCursorW(nullptr, A->drag || A->hover != None || A->hoverPoint >= 0 ? IDC_HAND : IDC_ARROW)); return TRUE; } break;
        case WM_LBUTTONDOWN: { A->focus = None; int q = pointAt(at()); if (q >= 0) { A->point = q; A->drag = true; SetCapture(h); } A->paint(); return 0; }
        case WM_LBUTTONUP: if (A->drag) { A->hoverPoint = A->point; ReleaseCapture(); } else { int i = hitAt(at()); if (i != None) A->act(i); } return 0;
        case WM_CAPTURECHANGED: if (A->drag) { A->drag = false; A->commit(); A->paint(); } return 0;
        case WM_KEYDOWN: {
            if (A->drag) return 0;
            if (w == VK_TAB) {
                int s = GetKeyState(VK_SHIFT) < 0 ? HITS - 1 : 1; int f = A->focus == None ? (s == 1 ? HITS - 1 : 0) : A->focus;
                do f = (f + s) % HITS; while (!usable(f));
                A->focus = f; A->paint();
            } else if (w == VK_ESCAPE) ShowWindow(h, SW_HIDE);
            else if ((w == VK_SPACE || w == VK_RETURN) && A->focus != None && A->focus != HPlot && usable(A->focus)) A->act(A->focus);
            else if (A->focus == HPlot && A->editing()) {
                bool sh = GetKeyState(VK_SHIFT) < 0; const fan::Curve& c = A->curve(); int t = c.t[A->point], p = c.p[A->point];
                if (w == VK_UP || w == VK_DOWN) { A->movePoint(t, p + (w == VK_UP ? 1 : -1)); A->commit(); }
                else if (w == VK_LEFT || w == VK_RIGHT) {
                    int s = w == VK_RIGHT ? 1 : -1;
                    if (sh) { A->movePoint(t + s, p); A->commit(); } else A->point = std::clamp(A->point + s, 0, fan::N - 1);
                }
                A->paint();
            }
            return 0;
        }
        case WM_SETTINGCHANGE: A->light = lightFlag(L"AppsUseLightTheme"); title(h); A->updateTray(true); A->paint(); return 0;
        case WM_DPICHANGED: { RECT* r = (RECT*)l; SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE); A->updateTray(true); return 0; }
        case WM_CLOSE: ShowWindow(h, SW_HIDE); return 0;
        case WM_ENDSESSION: if (w) DestroyWindow(h); return 0;
        case WM_DESTROY: {
            // Hand the fans back: setting a mode clears any custom curve.
            A->worker->finish(A->mode >= 0 && (A->full || A->custom[A->mode]), A->mode);
            NOTIFYICONDATAW d{}; d.cbSize = sizeof d; d.hWnd = h; d.uID = 1; Shell_NotifyIconW(NIM_DELETE, &d);
            PostQuitMessage(0); return 0;
        }
    }
    return DefWindowProcW(h, m, w, l);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR cmd, int) {
    auto has = [&](const wchar_t* f) { return wcsstr(cmd, f) != nullptr; };
    App a; a.demo = has(L"--demo");
    if (!a.demo) {
        // Right after an update the old version needs a moment to hand the fans back and close.
        bool taken = true;
        for (int i = 0; i < (has(L"--updated") ? 75 : 1); i++) {
            if (i) Sleep(200);
            HANDLE one = CreateMutexW(nullptr, FALSE, L"TUFCommandCenterSingleInstance");
            taken = GetLastError() == ERROR_ALREADY_EXISTS;
            if (!taken) break;
            if (one) CloseHandle(one);
        }
        if (taken) { if (HWND o = FindWindowW(L"TUFCommandCenterMain", nullptr)) { AllowSetForegroundWindow(ASFW_ANY); PostMessageW(o, WM_SHOWME, 0, 0); } return 0; }
    }
    if (!a.demo) update::cleanup();
    wchar_t dir[MAX_PATH]; SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, 0, dir);
    g_ini = wstring(dir) + L"\\TUFCommandCenter"; CreateDirectoryW(g_ini.c_str(), nullptr); g_ini += L"\\settings.ini";
    if (!a.demo) takeOverOldName(dir);
    GdiplusStartupInput gi; ULONG_PTR tok; GdiplusStartup(&tok, &gi, nullptr);
    a.light = has(L"--light") || (!has(L"--dark") && lightFlag(L"AppsUseLightTheme"));
    a.autorun = autostart(); if (a.autorun && !a.demo) setAutostart(true); // follows the exe if it was moved
    a.model = product(); a.taskbarMsg = RegisterWindowMessageW(L"TaskbarCreated"); A = &a;
    WNDCLASSW c{}; c.lpfnWndProc = proc; c.hInstance = inst; c.lpszClassName = L"TUFCommandCenterMain"; c.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1)); RegisterClassW(&c);
    HWND h = CreateWindowExW(0, L"TUFCommandCenterMain", L"TUFCommandCenter", STYLE, CW_USEDEFAULT, CW_USEDEFAULT, 440, 640, nullptr, nullptr, inst, nullptr);
    if (!h) return 1;
    a.hwnd = h; title(h); place(h);
    Worker worker(h, a.demo, a.model); a.worker = &worker;
    if (!a.demo) a.updater = new update::Updater([h](const update::Report& r) { auto* p = new update::Report(r); if (!PostMessageW(h, WM_UPD, 0, LPARAM(p))) delete p; });
    if (!has(L"--tray")) {
        showMain(h);
        // Windows may refuse focus right after an update, which would leave the window behind others.
        if (has(L"--updated")) for (HWND z : {HWND_TOPMOST, HWND_NOTOPMOST}) SetWindowPos(h, z, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    MSG m; while (GetMessageW(&m, nullptr, 0, 0) > 0) { TranslateMessage(&m); DispatchMessageW(&m); }
    return 0;
}
