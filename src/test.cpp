#include "fan.h"
#include "update.h"
#include <cstdlib>
#include <random>
using namespace fan;
#define CHECK(x) do { if (!(x)) { printf("FAILED line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
static void valid(const Curve& c) {
    for (int i = 0; i < N; i++) {
        CHECK(c.t[i] >= T_MIN && c.t[i] <= T_MAX); CHECK(c.p[i] >= floorAt(c.t[i]) && c.p[i] <= 100);
        if (i) { CHECK(c.t[i] >= c.t[i - 1] + GAP); CHECK(c.p[i] >= c.p[i - 1]); }
    }
    CHECK(c.p[N - 1] >= floorAt(T_MAX));
}
int main() {
    // Exact bytes, as the ASUS driver expects them.
    Bytes sent; Firmware spy([&](const Bytes& in, uint8_t (&o)[16]) { sent = in; o[0] = 1; return true; });
    CHECK(spy.setMode(Silent));
    CHECK((sent == Bytes{'D','E','V','S', 8,0,0,0, 0x75,0,0x12,0, 2,0,0,0}));
    Curve c{{30, 40, 50, 60, 70, 80, 90, 100}, {0, 5, 10, 20, 35, 55, 75, 100}};
    CHECK(spy.setCurve(1, c));
    CHECK((sent == Bytes{'D','E','V','S', 20,0,0,0, 0x25,0,0x11,0, 30,40,50,60,70,80,90,100, 0,5,10,20,35,55,75,100}));
    Curve f; std::string note;
    CHECK((curveRequest(0, Turbo) == Bytes{'D','S','T','S', 8,0,0,0, 0x24,0,0x11,0, 2,0,0,0}));

    // Any input, however silly, leaves as a safe curve.
    std::mt19937 rng(1);
    for (int k = 0; k < 200000; k++) {
        Curve q; for (int i = 0; i < N; i++) { q.t[i] = int(rng() % 200) - 40; q.p[i] = int(rng() % 200) - 50; }
        q = tidy(q); valid(q); CHECK(tidy(q) == q);
        q = move(q, rng() % N, int(rng() % 160) - 20, int(rng() % 160) - 20); valid(q);
        Curve z; CHECK(parse(text(q), z) && z == q);
    }
    valid(tidy(Curve{}));
    for (int m = 0; m < 3; m++) for (int g = 0; g < 2; g++) valid(fallback(m, g));
    valid(fullSpeed());
    for (int t = 31; t <= 100; t++) CHECK(floorAt(t) >= floorAt(t - 1));
    for (const char* bad : {"", "30:0", "30:0,40:5,50:10,60:20,70:35,80:55,90:75,100:101", "x", "30:0,40:5,50:10,60:20,70:35,80:55,90:75,100:100,"}) CHECK(!parse(bad, f));

    // Round trip against the stand-in laptop.
    FakeLaptop lap; Firmware fw(std::ref(lap));
    CHECK(fw.setMode(Turbo) && fw.mode() == Turbo && fw.setCurve(0, c) && lap.custom[0] && lap.curve[0] == tidy(c));
    CHECK(fw.setMode(Turbo) && !lap.custom[0]);
    RawIo raw = [&](const Bytes& in, uint8_t* o, int) { uint8_t b[16] = {}; lap(in, b); memcpy(o, b, 16); return 16; };
    CHECK(factoryCurve(raw, 0, Silent, f, note) && f == fallback(Silent, false));
    Reading r = fw.sensors(); CHECK(r.temp[0] == 58 && r.rpm[0] == 2200);
    lap.refuseCurves = true; CHECK(!fw.setCurve(0, c));

    // Missing devices and a dead driver read as "unknown", never as zero.
    Firmware none([](const Bytes&, uint8_t (&o)[16]) { memset(o, 0, 16); o[0] = 0xFE; o[1] = o[2] = o[3] = 0xFF; return true; });
    r = none.sensors(); CHECK(r.temp[0] == -1 && r.rpm[1] == -1 && none.mode() == -1 && !none.setMode(0));
    CHECK(!factoryCurve([](const Bytes&, uint8_t* o, int n) { memset(o, 0, n); o[0] = 0xFE; o[1] = o[2] = o[3] = 0xFF; return n; }, 0, 0, f, note));
    CHECK(!factoryCurve([](const Bytes&, uint8_t*, int) { return -122; }, 0, 0, f, note) && note == "[16>-122] [32>-122] [128>-122] ");
    // Other reply shapes: a status word first, a 0-255 scale, only a large buffer accepted.
    CHECK(factoryCurve([&](const Bytes&, uint8_t* o, int n) { if (n < 32) return -122; o[0] = 1; for (int i = 0; i < 8; i++) { o[4 + i] = uint8_t(c.t[i]); o[12 + i] = uint8_t(c.p[i] * 255 / 100); } return 20; }, 0, 0, f, note));
    for (int i = 0; i < N; i++) CHECK(f.t[i] == c.t[i] && abs(f.p[i] - tidy(c).p[i]) <= 1);
    Firmware dead([](const Bytes&, uint8_t (&)[16]) { return false; });
    CHECK(dead.sensors().rpm[0] == -1 && !dead.setMode(1) && !dead.setCurve(0, c));
    // Curves read from a real FA507RM must come through exactly.
    const char* hex[] = {"3d43484c4f5355580e12191e1e252f39", "3c3f4245484a4d50090c12121d252e37", "1e373b3e414346480f191e1e2539464f", "1e393c3f4245484a0a12121d25373a4a", "41464b50525356560e12191e1e252525"};
    for (const char* x : hex) {
        uint8_t b[32] = {}; for (int i = 0; i < 16; i++) { unsigned q; sscanf(x + 2 * i, "%2x", &q); b[i] = uint8_t(q); }
        bool twin = b[6] == b[7]; CHECK(decode(b, 32, f));
        for (int i = 0; i < N; i++) CHECK(f.t[i] == b[i] + (twin && i == 7) && f.p[i] == b[i + 8]);
    }
    // ASUS's own Silent curve must pass through unchanged, so the floor never fights the factory settings.
    Curve asus{{30, 49, 59, 66, 71, 80, 90, 100}, {0, 0, 3, 12, 20, 28, 34, 41}};
    CHECK(tidy(asus) == asus);
    // Updates: version order, and nothing odd gets through.
    update::Ver v, me; std::string h, hx(64, 'A');
    CHECK(update::version(VERSION, me) && !update::newer(me) && update::newer({99, 0, 0}) && !update::newer({0, 9, 9}));
    CHECK(update::manifest("v1.10.0 " + hx + "\r\n", v, h) && update::plain(v) == "1.10.0" && h == std::string(64, 'a') && v > update::Ver(1, 9, 9));
    for (const std::string& bad : std::vector<std::string>{"", "1.2.3 abc", "../x " + hx, "1.2 " + hx, "1.2.3.4 " + hx, "1.2.-3 " + hx, "1.2.3 " + std::string(64, 'g')}) CHECK(!update::manifest(bad, v, h));
    puts("all tests passed");
}
