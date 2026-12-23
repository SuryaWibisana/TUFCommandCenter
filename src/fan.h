// Fan curve rules and the ASUS firmware (ATKACPI) message format. No Windows calls, so it can be tested anywhere.
#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

namespace fan {

enum Mode { Balanced = 0, Turbo = 1, Silent = 2 };
constexpr int N = 8, T_MIN = 30, T_MAX = 100, GAP = 1;

struct Curve {
    std::array<int, N> t{}, p{};
    bool operator==(const Curve& o) const { return t == o.t && p == o.p; }
};

// Lowest speed this app will send at a temperature. It sits just under ASUS's own Silent curve.
inline int floorAt(int t) {
    if (t <= 60) return 0;
    if (t <= 70) return t - 60;
    if (t <= 80) return 10 + (t - 70) * 3 / 2;
    if (t <= 90) return 25 + (t - 80) * 8 / 10;
    return std::min(37, 33 + (t - 90) * 4 / 10);
}

// Temperatures strictly rise, speeds never fall, and the floor holds at every point and beyond the last.
inline Curve tidy(Curve c) {
    for (int i = 0; i < N; i++) {
        int lo = i ? c.t[i - 1] + GAP : T_MIN;
        c.t[i] = std::max(c.t[i], lo);
    }
    for (int i = N - 1; i >= 0; i--) c.t[i] = std::min(c.t[i], i == N - 1 ? T_MAX : c.t[i + 1] - GAP);
    for (int i = 0; i < N; i++) {
        c.p[i] = std::clamp(c.p[i], floorAt(c.t[i]), 100);
        if (i) c.p[i] = std::max(c.p[i], c.p[i - 1]);
    }
    c.p[N - 1] = std::max(c.p[N - 1], floorAt(T_MAX)); // the last speed is held at anything hotter
    return c;
}

// Moves one point. Its neighbours limit the temperature; speeds push neighbours along.
inline Curve move(Curve c, int i, int t, int p) {
    int lo = i ? c.t[i - 1] + GAP : T_MIN, hi = i == N - 1 ? T_MAX : c.t[i + 1] - GAP;
    c.t[i] = std::clamp(t, lo, std::max(lo, hi));
    c.p[i] = std::clamp(p, floorAt(i == N - 1 ? T_MAX : c.t[i]), 100);
    for (int j = 0; j < i; j++) c.p[j] = std::min(c.p[j], c.p[i]);
    return tidy(c);
}

inline int speedAt(const Curve& c, int t) {
    if (t <= c.t[0]) return c.p[0];
    for (int i = 1; i < N; i++)
        if (t <= c.t[i]) return c.p[i - 1] + (c.p[i] - c.p[i - 1]) * (t - c.t[i - 1]) / std::max(1, c.t[i] - c.t[i - 1]);
    return c.p[N - 1];
}

inline Curve fullSpeed() { return {{30, 40, 50, 60, 70, 80, 90, 100}, {100, 100, 100, 100, 100, 100, 100, 100}}; }

// Used only if the laptop does not report its own curve.
inline Curve fallback(int mode, bool gpu) {
    int g = gpu ? 4 : 0;
    Curve c;
    if (mode == Turbo) c = {{30, 62, 68, 72, 76, 80, 84, 98}, {18 + g, 27 + g, 35 + g, 42 + g, 53 + g, 68 + g, 82 + g, 91 + g}};
    else if (mode == Silent) c = {{30, 50, 60, 66, 72, 80, 90, 100}, {0, 0, 4, 12, 20, 28, 35, 42}};
    else c = {{50, 60, 64, 68, 72, 77, 82, 98}, {8 + g, 17 + g, 22 + g, 27 + g, 34 + g, 41 + g, 49 + g, 70 + g}};
    return tidy(c);
}

inline std::string text(const Curve& c) {
    std::string s; char b[16];
    for (int i = 0; i < N; i++) { snprintf(b, sizeof b, "%s%d:%d", i ? "," : "", c.t[i], c.p[i]); s += b; }
    return s;
}
inline bool parse(const std::string& s, Curve& out) {
    Curve c; int pos = 0;
    for (int i = 0; i < N; i++) {
        int n = 0;
        if (sscanf(s.c_str() + pos, i ? ",%d:%d%n" : "%d:%d%n", &c.t[i], &c.p[i], &n) != 2 || !n) return false;
        if (c.t[i] < 0 || c.t[i] > 120 || c.p[i] < 0 || c.p[i] > 100) return false;
        pos += n;
    }
    if (pos != (int)s.size()) return false;
    out = c;
    return true;
}

// ---------- Firmware interface ----------

constexpr uint32_t IOCTL = 0x0022240C, DSTS = 0x53545344, DEVS = 0x53564544; // read, write
constexpr uint32_t DEV_MODE = 0x00120075, DEV_FAN[2] = {0x00110013, 0x00110014}, DEV_CURVE[2] = {0x00110024, 0x00110025},
                   DEV_TEMP[2] = {0x00120094, 0x00120097};

using Bytes = std::vector<uint8_t>;
using Io = std::function<bool(const Bytes& in, uint8_t (&out)[16])>;
using RawIo = std::function<int(const Bytes& in, uint8_t* out, int size)>; // returns bytes received, or -(error code)

inline void put(Bytes& b, uint32_t v) { for (int i = 0; i < 4; i++) b.push_back(uint8_t(v >> (8 * i))); }
inline uint32_t get(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | uint32_t(p[3]) << 24; }

inline Bytes message(uint32_t method, uint32_t device, const Bytes& payload) {
    Bytes b; put(b, method); put(b, uint32_t(4 + payload.size())); put(b, device);
    b.insert(b.end(), payload.begin(), payload.end());
    return b;
}

struct Reading { int temp[2] = {-1, -1}, rpm[2] = {-1, -1}; };

// Reads a curve out of a reply. Some firmware puts a 4-byte status first, and some counts speed to 255.
inline bool decode(const uint8_t* o, int got, Curve& out) {
    for (int at : {0, 4}) {
        if (got < at + 16) continue;
        for (int top : {100, 255}) {
            Curve c; bool ok = true;
            for (int i = 0; i < N; i++) {
                c.t[i] = o[at + i]; int v = o[at + i + 8]; ok = ok && v <= top; c.p[i] = (v * 100 + top / 2) / top;
                ok = ok && c.t[i] >= 10 && c.t[i] <= 115 && (!i || (c.t[i] >= c.t[i - 1] && c.p[i] >= c.p[i - 1]));
            }
            if (ok && c.p[N - 1] >= 20 && c.t[N - 1] > c.t[0]) { out = tidy(c); return true; }
        }
    }
    return false;
}
inline Bytes curveRequest(int which, int mode) {
    Bytes b; put(b, mode == Turbo ? 2 : mode == Silent ? 1 : 0); // Turbo and Silent are swapped for this one call
    return message(DSTS, DEV_CURVE[which], b);
}
// Read-only. Tries growing reply sizes, and notes the raw answer so a failure can be understood.
inline bool factoryCurve(const RawIo& io, int which, int mode, Curve& out, std::string& note) {
    note.clear();
    for (int size : {16, 32, 128}) {
        uint8_t o[128] = {}; int got = io(curveRequest(which, mode), o, size); char b[24];
        snprintf(b, sizeof b, "[%d>%d]", size, got); note += b;
        for (int i = 0; i < std::min(got, 24); i++) { snprintf(b, sizeof b, "%02x", o[i]); note += b; }
        note += ' ';
        if (decode(o, got, out)) return true;
    }
    return false;
}

class Firmware {
    Io io;
    bool call(uint32_t m, uint32_t dev, const Bytes& pay, uint8_t (&out)[16]) { memset(out, 0, 16); return io(message(m, dev, pay), out); }
    // Bit 16 marks a value as present.
    int read(uint32_t dev) {
        uint8_t o[16]; Bytes z(4, 0);
        if (!call(DSTS, dev, z, o)) return -1;
        uint32_t v = get(o);
        return (v & 0xFFFF0000u) == 0x10000u ? int(v & 0xFFFF) : -1;
    }
    bool write(uint32_t dev, const Bytes& pay) { uint8_t o[16]; return call(DEVS, dev, pay, o) && get(o) == 1; }
public:
    explicit Firmware(Io f) : io(std::move(f)) {}
    Reading sensors() {
        Reading r;
        for (int i = 0; i < 2; i++) {
            int t = read(DEV_TEMP[i]), f = read(DEV_FAN[i]);
            r.temp[i] = t > 0 && t < 125 ? t : -1;
            r.rpm[i] = f >= 0 && f <= 120 ? f * 100 : -1;
        }
        return r;
    }
    int mode() { int m = read(DEV_MODE); return m >= 0 && m <= 2 ? m : -1; }
    // Setting a mode also makes the firmware drop any custom curve.
    bool setMode(int m) { Bytes b; put(b, uint32_t(m)); return write(DEV_MODE, b); }
    bool setCurve(int which, const Curve& raw) {
        Curve c = tidy(raw); Bytes b;
        for (int v : c.t) b.push_back(uint8_t(v));
        for (int v : c.p) b.push_back(uint8_t(v));
        return write(DEV_CURVE[which], b);
    }
};

// Stand-in for the laptop, answering the same byte messages. Used by --demo and the tests.
struct FakeLaptop {
    int mode = 0; bool custom[2] = {}; Curve curve[2]; double temp[2] = {58, 52}, rpm[2] = {2200, 2100}; int step = 0; bool refuseCurves = false;
    std::vector<Bytes> writes;
    Curve active(int i) const { return custom[i] ? curve[i] : fallback(mode, i == 1); }
    void advance() {
        step++;
        double load = 62 + 14 * ((step / 12) % 2);
        for (int i = 0; i < 2; i++) { temp[i] += (load - 6 * i - temp[i]) * 0.12; rpm[i] += (speedAt(active(i), int(temp[i])) * 60.0 - rpm[i]) * 0.35; }
    }
    bool operator()(const Bytes& in, uint8_t (&out)[16]) {
        uint32_t m = get(&in[0]), len = get(&in[4]), dev = get(&in[8]);
        if (in.size() != 8 + len) return false;
        uint32_t r = 0xFFFFFFFE;
        if (m == DEVS) {
            writes.push_back(in); r = 0;
            if (dev == DEV_MODE && len == 8) { mode = int(get(&in[12])); custom[0] = custom[1] = false; r = 1; }
            for (int i = 0; i < 2; i++) if (dev == DEV_CURVE[i] && len == 20 && !refuseCurves) {
                for (int k = 0; k < N; k++) { curve[i].t[k] = in[12 + k]; curve[i].p[k] = in[20 + k]; }
                custom[i] = true; r = 1;
            }
        } else if (m == DSTS) {
            if (dev == DEV_MODE) r = 0x10000 | mode;
            for (int i = 0; i < 2; i++) {
                if (dev == DEV_TEMP[i]) r = 0x10000 | int(temp[i]);
                if (dev == DEV_FAN[i]) r = 0x10000 | int(rpm[i] / 100);
                if (dev == DEV_CURVE[i]) {
                    int k = int(get(&in[12])); Curve c = fallback(k == 1 ? Silent : k == 2 ? Turbo : Balanced, i == 1);
                    for (int j = 0; j < N; j++) { out[j] = uint8_t(c.t[j]); out[j + 8] = uint8_t(c.p[j]); }
                    return true;
                }
            }
        }
        for (int i = 0; i < 4; i++) out[i] = uint8_t(r >> (8 * i));
        return true;
    }
};
} // namespace fan
