// Self-update from GitHub Releases. Each release holds TUFCommandCenter.exe and version.txt ("1.2.0 <sha256 of the exe>").
// A download is accepted only if its hash matches, then swapped in and restarted.
#pragma once
#include <cstdio>
#include <string>
#include <tuple>
#include "version.h"

namespace update {
using Ver = std::tuple<int, int, int>;
inline bool version(const std::string& s, Ver& out) {
    int a, b, c, n = 0; const char* p = s.c_str() + (s[0] == 'v');
    if (*p < '0' || *p > '9' || sscanf(p, "%5d.%5d.%5d%n", &a, &b, &c, &n) != 3 || p[n] || a < 0 || b < 0 || c < 0) return false;
    out = {a, b, c}; return true;
}
inline std::string plain(const Ver& v) { return std::to_string(std::get<0>(v)) + "." + std::to_string(std::get<1>(v)) + "." + std::to_string(std::get<2>(v)); }
// Only a plain x.y.z and a 64-digit hash get through, so neither can alter a path or an address.
inline bool manifest(const std::string& t, Ver& v, std::string& hash) {
    char a[32] = {}, h[80] = {};
    if (sscanf(t.c_str(), "%31s %79s", a, h) != 2 || !version(a, v)) return false;
    hash = h;
    if (hash.size() != 64) return false;
    for (char& c : hash) { if (c >= 'A' && c <= 'F') c += 32; if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false; }
    return true;
}
inline bool newer(const Ver& v) { Ver me; return version(VERSION, me) && v > me; }
} // namespace update

#ifdef _WIN32
#include <windows.h>
#include <bcrypt.h>
#include <winhttp.h>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>
#ifndef FEED // set while compiling to test against another server
#define FEED "https://github.com/SuryaWibisana/TUFCommandCenter/releases"
#endif

namespace update {
enum class State { Idle, Checking, Current, Available, Installing, Failed, Restart };
struct Report { State state = State::Idle; std::wstring text; bool asked = false; };
struct Error { std::wstring text; };

struct Net { HINTERNET h; ~Net() { if (h) WinHttpCloseHandle(h); } operator HINTERNET() const { return h; } };
inline std::string get(const std::string& url, size_t max) {
    std::wstring u(url.begin(), url.end()); wchar_t host[256], path[1024];
    URL_COMPONENTS c{}; c.dwStructSize = sizeof c; c.lpszHostName = host; c.dwHostNameLength = 256; c.lpszUrlPath = path; c.dwUrlPathLength = 1024;
    if (!WinHttpCrackUrl(u.c_str(), 0, 0, &c)) throw Error{L"Bad update address"};
    auto need = [](bool ok) { if (!ok) throw Error{L"No connection (" + std::to_wstring(GetLastError()) + L")"}; };
    Net s{WinHttpOpen(L"TUFCommandCenter", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, nullptr, nullptr, 0)}; need(s.h);
    WinHttpSetTimeouts(s, 10000, 10000, 15000, 30000);
    Net k{WinHttpConnect(s, host, c.nPort, 0)}; need(k.h);
    Net r{WinHttpOpenRequest(k, L"GET", path, nullptr, nullptr, nullptr, c.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0)}; need(r.h);
    need(WinHttpSendRequest(r, nullptr, 0, nullptr, 0, 0, 0)); need(WinHttpReceiveResponse(r, nullptr));
    DWORD code = 0, n = 4; need(WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &code, &n, nullptr));
    if (code == 404) throw Error{L"No release found"};
    if (code != 200) throw Error{L"Server answered " + std::to_wstring(code)};
    std::string out; std::vector<char> b(65536);
    for (;;) {
        DWORD got = 0; need(WinHttpReadData(r, b.data(), DWORD(b.size()), &got));
        if (!got) return out;
        out.append(b.data(), got);
        if (out.size() > max) throw Error{L"Download too large"};
    }
}
inline std::string sha256(const std::string& d) {
    BCRYPT_ALG_HANDLE a = nullptr; BCRYPT_HASH_HANDLE h = nullptr; UCHAR o[32]; std::string s;
    if (BCryptOpenAlgorithmProvider(&a, L"SHA256", nullptr, 0) < 0) return s;
    if (BCryptCreateHash(a, &h, nullptr, 0, nullptr, 0, 0) >= 0) {
        if (BCryptHashData(h, (PUCHAR)d.data(), ULONG(d.size()), 0) >= 0 && BCryptFinishHash(h, o, 32, 0) >= 0)
            for (UCHAR x : o) { char t[3]; snprintf(t, 3, "%02x", x); s += t; }
        BCryptDestroyHash(h);
    }
    BCryptCloseAlgorithmProvider(a, 0);
    return s;
}
inline void latest(Ver& v, std::string& hash) { if (!manifest(get(FEED "/latest/download/version.txt", 1024), v, hash)) throw Error{L"Update info is damaged"}; }
inline std::wstring self() { wchar_t p[MAX_PATH]; GetModuleFileNameW(nullptr, p, MAX_PATH); return p; }
inline void cleanup() { DeleteFileW((self() + L".new").c_str()); DeleteFileW((self() + L".old").c_str()); }

inline void install(bool tray) {
    Ver v; std::string hash; latest(v, hash);
    if (!newer(v)) throw Error{L"Already up to date"};
    std::string exe = get(FEED "/download/v" + plain(v) + "/TUFCommandCenter.exe", 50u << 20);
    if (exe.compare(0, 2, "MZ") || sha256(exe) != hash) throw Error{L"Download damaged, not installed"};
    std::wstring me = self(), fresh = me + L".new", old = me + L".old"; const Error denied{L"Can't write to this folder. Move TUFCommandCenter elsewhere"};
    HANDLE f = CreateFileW(fresh.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) throw denied;
    DWORD n = 0; bool ok = WriteFile(f, exe.data(), DWORD(exe.size()), &n, nullptr) && n == exe.size(); CloseHandle(f);
    if (!ok) { DeleteFileW(fresh.c_str()); throw denied; }
    DeleteFileW(old.c_str());
    // Windows lets a running exe be renamed but not overwritten.
    if (!MoveFileW(me.c_str(), old.c_str())) { DeleteFileW(fresh.c_str()); throw denied; }
    if (!MoveFileW(fresh.c_str(), me.c_str())) { MoveFileW(old.c_str(), me.c_str()); throw Error{L"Could not replace the app"}; }
    std::wstring cmd = L"\"" + me + L"\" --updated" + (tray ? L" --tray" : L"");
    STARTUPINFOW si{}; si.cb = sizeof si; PROCESS_INFORMATION pi{};
    if (!CreateProcessW(me.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        DeleteFileW(me.c_str()); MoveFileW(old.c_str(), me.c_str()); throw Error{L"New version would not start. Kept this one"};
    }
    AllowSetForegroundWindow(pi.dwProcessId);
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
}

// Checks shortly after start and every 12 hours. Installs only when asked. Lives until the process ends.
class Updater {
    std::mutex m; std::condition_variable cv; int ask = 0; bool tray = false; std::function<void(const Report&)> report;
    void run() {
        auto wait = std::chrono::seconds(5);
        for (;;) {
            int a; bool t;
            { std::unique_lock<std::mutex> l(m); cv.wait_for(l, wait, [&] { return ask != 0; }); a = ask; t = tray; ask = 0; }
            wait = std::chrono::hours(12);
            try {
                if (a == 2) { report({State::Installing, L"", true}); install(t); report({State::Restart, L"", true}); continue; }
                if (a) report({State::Checking, L"", true});
                Ver v; std::string h; latest(v, h); std::string p = plain(v);
                report({newer(v) ? State::Available : State::Current, std::wstring(p.begin(), p.end()), a != 0});
            } catch (const Error& e) { if (a) report({State::Failed, e.text, true}); } // stays quiet when offline
        }
    }
public:
    explicit Updater(std::function<void(const Report&)> r) : report(std::move(r)) { std::thread([this] { run(); }).detach(); }
    void send(bool doInstall, bool toTray) { std::lock_guard<std::mutex> l(m); ask = doInstall ? 2 : 1; tray = toTray; cv.notify_all(); }
};
} // namespace update
#endif
