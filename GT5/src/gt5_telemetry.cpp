// gt5_telemetry.cpp - the player's car, read from the game once per update of its driver: for other programs
// (dashboards, rev lights, bass shakers) over UDP, and for the in-game menu's pedal display and lap time
// difference. GT5 has no such feed of its own (GT6 and later do).
//
// GT5_TELEMETRY       dirt = send in the DiRT Rally format ("extradata 3": 264 bytes, 66 little-endian floats),
//                         which SimHub and most dashboard, shaker and motion programs read
//                     outgauge = send in Live for Speed's OutGauge format (92 bytes): rev lights, simple dashboards
//                     gt7 = answer programs made for Gran Turismo 7 as GT7 does ([gt7], gt5_gt7.h): they send a
//                         heartbeat to UDP port 33739, the car's data goes back to them (port 33740), encrypted as
//                         GT7's is, for 30 seconds after their last heartbeat
//                     unset / 0 = nothing is sent and no socket is opened
// GT5_TELEMETRY_ADDR  where to: "address" or "address:port"; unset = this PC only (127.0.0.1) and the format's
//                     usual port (20777 for dirt, 4444 for outgauge). For gt7 it is where to listen for the
//                     heartbeats: unset = this PC only, 0.0.0.0 = every network (a phone or another PC)
// GT5_TELEMETRY_ANY   1 = with gt7, answer a heartbeat from any address. Unset: only from the player's own networks
//                     (gt7::home_sender: private, link-local, this PC, 100.64/10), one line for the first one turned
//                     down; a forged heartbeat could otherwise point 30 s of packets at any address on the internet
// GT5_HUD_INPUTS      1 = the menu draws the pedals and the steering in a race (gt5_menu_ui.cpp)
// GT5_HUD_DELTA       1 = the menu draws the lap time difference to the best whole lap of this drive
// GT5_HUD_SECTORS     1 = the menu draws this lap's three sector times ([hudlay], gt5_hud_edit_ui.h)
// GT5_HUD_FUEL        1 = the menu draws the fuel left and what a lap takes (when the car uses fuel)
// GT5_HUD_RADAR       1 / near = the menu draws the cars around the player's from above ([radar] below; the menu
//                     reads GT5_HUD_RADAR_RANGE, _POS and _SIZE itself)
// GT5_LAP_POST        1 = every whole lap the player drives is written to laps\laps.txt (in the game's folder) for the
//                     launcher's Laps to Discord window, which sends one only when the player presses Post it.
//                     Nothing is sent from the game ([lapfile] below)
// GT5_TELEMETRY_DEBUG 1 = a line every five seconds with why updates were turned down
// (GT5_DISCORD_APP, gt5_discord.cpp, and GT5_MUSIC_FINISH_DIR with GT5_MUSIC=1, gt5_music.cpp, read the car too.)
//
// With all of them off the game runs as it is: nothing is wrapped.
//
// How it hooks in
//   * GTPilot::CarDriverHuman: CarDriver::update ends with six virtual calls on the driver (1.00 slots 53..58,
//     2.x slots 60..65) that are made only while the driver has a car. The last one is a one-instruction getter
//     (`lbz r3,E+1(r3); blr`). Its descriptor is pointed at a wrapper as gt5_cockpit.cpp does for the in-car
//     camera: ppu_register_function(opd, wrapper), then wr32(opd, opd). The wrapper does what the getter does
//     (one byte read) and then takes its snapshot.
//   * GTFramework::Organizer::Impl slot 22 (and its this-adjusting thunk, slot 31) runs the race update that calls
//     the drivers. Its `this` (the Organizer) holds the race status object at +0xa6c ("R"): entry count, entries,
//     per-entry lap record, race order, race parameters. Both descriptors are wrapped only to learn the Organizer.
//
// What protects the data (nothing is published unless every check of that group passes)
//   1. At load: every class is found by its RTTI name; every field's slot in DirectCarStatus is checked to load the
//      expected displacement (the game's own getter code, followed through one call / TOC stub); a layout is used
//      only if all its core fields check out. The race helper's four instructions are parsed and range-checked.
//   2. Per update: vptrs of the driver, the car and its embedded DirectCarStatus; every pointer plausible and
//      aligned; every float finite and in range; rpm from the engine's angular velocity agrees with the game's own
//      integer rpm; the snapshot is published only after kSettleFrames consecutive good updates.
//   3. When read: older than kStaleSeconds = not driving (returns 0).
//
// Checked against the executables without running them: EU 1.00, Asia 1.00, 2.11, EU 2.17 and Asia 2.01 all pick
// a layout and pass every car field. Race data: 1.00 (EU, Asia), 2.11 and 2.17; Asia 2.01's entry helper has
// another shape, so its race data (laps, times, position) stays off.

#include <atomic>
#include <chrono>
#include <math.h>
#include <mutex>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <thread>
#include <time.h>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#include <direct.h>
#include <ws2tcpip.h>
typedef SOCKET tm_socket;
#define TM_BAD INVALID_SOCKET
#define tm_close closesocket
#define tm_error() ((int)WSAGetLastError())
#else
#include <arpa/inet.h>
#include <errno.h>
#include <sys/stat.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
typedef int tm_socket;
#define TM_BAD (-1)
#define tm_close close
#define tm_error() errno
#endif

#include "ppu_context.h"
#include "gt5_telemetry.h"
#include "gt5_gt7.h"   // [gt7]
#ifndef _WIN32
#include <fcntl.h>     // [gt7] a socket that doesn't wait for heartbeats
#endif

extern "C" unsigned char* vm_base;
extern "C" void ppu_register_function(uint64_t addr, void (*fn)(ppu_context*));
extern "C" PPU_THREAD_LOCAL void (*g_trampoline_fn)(void*);

struct gt5_func_entry {
    uint64_t addr;
    void (*func)(ppu_context*);
    const char* name;
};
extern "C" const gt5_func_entry function_table[];
extern "C" const uint64_t function_table_count;

// The settings registry (ps3recomp runtime/settings/gt5_settings.h).
extern "C" size_t gt5_setting_str(const char* key, char* buf, size_t cap);
extern "C" int gt5_setting_bool(const char* key, int if_unset);
extern "C" void cellPad_drive_feel(int brake_slip, int wheelspin);   // [dstrig] the DualSense's triggers
// [lapfile] what marks a lap in the lap file: gt5_carstats.cpp (a car mod that changes more than prices or sounds),
// gt5_grip.cpp (the race being driven takes GT5_GRIP_*), gt5_autopilot.cpp (2 = the AI drives the player's car).
extern "C" int gt5_cars_mod_changes(void);
extern "C" int gt5_grip_now(void);
extern "C" int gt5_autopilot_state(void);
// gt5_discord.cpp: 1 when the game is shown on the player's Discord profile, which wants the lap and the position.
extern "C" int gt5_discord_wanted(void);
// gt5_music.cpp: 1 when your own music has a folder for the race finish, which wants the lap record's finished flag.
extern "C" int gt5_music_wanted(void);
// gt5_spotter.cpp: 1 while the spotter is on, which wants the radar's data; its start (after the radar was looked for). [spotter]
extern "C" int gt5_spotter_wanted(void);
extern "C" void gt5_spotter_start(void);
#ifdef _WIN32
// gt5_ticks.cpp: keep the Organizer's per-vblank update wrapped (it then calls gt5_telemetry_org_seen). [radar-org]
extern "C" void gt5_ticks_wrap_for_telemetry(void);
// gt5_governor.cpp: 1 when automatic detail is on, which wants to know when the player drives. [gov]
extern "C" int gt5_governor_wanted(void);
extern "C" int gt5_bspeclight_wanted(void);   // [bspec-light] gt5_bspeclight.cpp (Windows)
// gt5_rigstate.cpp: 1 when the test rig's state feed is on (GT5_RIG=1), which wants the car and the radar. [rig]
extern "C" int gt5_rig_wanted(void);
#endif
// [haptics-gate] The port's own state for the experimental haptics bridge. A replay repeats the player's
// throttle, brake and steering, so the telemetry values alone cannot tell a replay from a live drive.
extern "C" int rsx_replay_on(void);              // rsx_frame_rate.c: 1 replay, 0 no, -1 not known
extern "C" int cellPad_race_pause_state(void);   // cellPad.c: 0 race running, 1 paused, -1 not driving/not known
extern "C" unsigned long long cellPad_last_activity_ms(void);   // cellPad.c: last real pad/key board input
extern "C" unsigned long long cellPad_now_ms(void);
extern "C" void gt5_settings_on_change(const char* key,
                                       void (*fn)(const char* key, const char* old_value, const char* new_value, void* user),
                                       void* user);

namespace {

const uint32_t kImageLo = 0x00010000;
const uint32_t kImageHi = 0x02000000;
const int kSettleFrames = 10;          // consecutive good updates before anything is published
const double kStaleSeconds = 0.5;      // no update for this long = not driving
const uint32_t kNoTime = 0x481907FF;   // the game's "no time" (shown as --'--.---)
const float kStep = 4.0f;              // metres between two points of a lap's time trace
const size_t kTraceMax = 20000;        // 80 km

// ---------------------------------------------------------------------------------------------------------------
// Guest memory helpers (as gt5_cockpit.cpp)

uint32_t rd32(uint32_t ea)
{
    uint32_t v;
    memcpy(&v, vm_base + ea, 4);
    return __builtin_bswap32(v);
}
uint16_t rd16(uint32_t ea)
{
    uint16_t v;
    memcpy(&v, vm_base + ea, 2);
    return __builtin_bswap16(v);
}
uint8_t rd8(uint32_t ea) { return vm_base[ea]; }
void wr32(uint32_t ea, uint32_t v)
{
    v = __builtin_bswap32(v);
    memcpy(vm_base + ea, &v, 4);
}
float rdf(uint32_t ea)
{
    const uint32_t u = rd32(ea);
    float f;
    memcpy(&f, &u, 4);
    return f;
}

// A heap/object pointer worth following (the flat VM commits a page on first touch, so a read never faults,
// but a wrong pointer must still never be trusted).
bool plausible(uint32_t ea) { return ea >= 0x10000 && ea < 0xF0000000u && (ea & 3) == 0; }
bool in_image(uint32_t ea) { return ea >= kImageLo && ea < kImageHi && (ea & 3) == 0; }

uint32_t find_word(uint32_t value, uint32_t from)
{
    const uint32_t be = __builtin_bswap32(value);
    for (uint32_t ea = (from + 3) & ~3u; ea < kImageHi; ea += 4) {
        uint32_t w;
        memcpy(&w, vm_base + ea, 4);
        if (w == be) return ea;
    }
    return 0;
}

bool name_char(unsigned char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'; }

// A class's primary vtable by RTTI name ("N9GTVehicle9CarObjectE"): {0, typeinfo, functions...}; 0 if none.
// The name may follow binary data rather than a zero (2.11 packs DirectCarStatus's that way), so only a preceding
// name character disqualifies a match.
uint32_t find_vtable(const char* kName)
{
    const size_t kLen = strlen(kName) + 1;
    const unsigned char* lo = vm_base + kImageLo;
    const unsigned char* hi = vm_base + kImageHi;
    for (const unsigned char* p = lo + 1; p + kLen <= hi; p++) {
        p = (const unsigned char*)memchr(p, 'N', (size_t)(hi - p));
        if (!p || p + kLen > hi) break;
        if (memcmp(p, kName, kLen) != 0 || name_char(p[-1])) continue;
        const uint32_t name_ea = (uint32_t)(p - vm_base);
        for (uint32_t h = find_word(name_ea, kImageLo); h; h = find_word(name_ea, h + 4)) {
            const uint32_t ti = h - 4;
            if (!rd32(ti)) continue;
            for (uint32_t v = find_word(ti, kImageLo); v; v = find_word(ti, v + 4))
                if (rd32(v - 4) == 0) return v - 4;
        }
    }
    return 0;
}

uint32_t slot_opd(uint32_t vt, int slot) { return vt ? rd32(vt + 8 + 4 * slot) : 0; }
uint32_t slot_code(uint32_t vt, int slot)
{
    const uint32_t opd = slot_opd(vt, slot);
    return in_image(opd) ? rd32(opd) : 0;
}

uint32_t branch_target(uint32_t ea, uint32_t w)   // I-form b / bl
{
    int32_t li = (int32_t)(w & 0x03FFFFFC);
    if (li & 0x02000000) li -= 0x04000000;
    return ea + (uint32_t)li;
}

// 1.00/2.01 cross-module stub: std r2,0x28(r1); addis r2,r2,X; addi r2,r2,Y; b target.
uint32_t follow_stub(uint32_t t)
{
    if (!in_image(t)) return 0;
    const uint32_t w = rd32(t + 12);
    if (rd32(t) == 0xF8410028 && (w >> 26) == 18 && (w & 3) == 0) return branch_target(t + 12, w);
    return t;
}

// Does the function at `code` (and, depth > 0, the first function each of its bl's reaches) load from -- or addi --
// displacement `disp`? Stops at a blr/tail branch that no earlier forward conditional branch jumps past.
bool uses_disp(uint32_t code, uint16_t disp, int depth)
{
    if (!in_image(code)) return false;
    uint32_t reach = code;
    uint32_t callees[8];
    int nc = 0;
    for (int i = 0; i < 48; i++) {
        const uint32_t a = code + 4 * i;
        const uint32_t w = rd32(a);
        const uint32_t op = w >> 26, ra = (w >> 16) & 31;
        const bool load = op == 32 || op == 34 || op == 40 || op == 42 || op == 48 || op == 50;
        if (load && ra != 1 && ra != 2 && (w & 0xFFFF) == disp) return true;
        if (op == 14 && ra != 0 && ra != 1 && ra != 2 && (w & 0xFFFF) == disp) return true;
        if (op == 16) {
            int32_t bd = (int32_t)(w & 0xFFFC);
            if (bd & 0x8000) bd -= 0x10000;
            if (a + (uint32_t)bd > reach) reach = a + (uint32_t)bd;
        }
        if (op == 18 && (w & 3) == 1 && nc < 8) callees[nc++] = follow_stub(branch_target(a, w));
        if ((w == 0x4E800020 || (op == 18 && (w & 3) == 0)) && a >= reach) break;
    }
    if (depth > 0)
        for (int i = 0; i < nc; i++)
            if (uses_disp(callees[i], disp, depth - 1)) return true;
    return false;
}

uint32_t first_bl(uint32_t code)
{
    for (int i = 0; in_image(code) && i < 40; i++) {
        const uint32_t w = rd32(code + 4 * i);
        if ((w >> 26) == 18 && (w & 3) == 1) return follow_stub(branch_target(code + 4 * i, w));
        if (w == 0x4E800020) break;
    }
    return 0;
}

void (*lifted(uint32_t code))(ppu_context*)
{
    for (uint64_t i = 0; i < function_table_count; i++)
        if (function_table[i].addr == code) return function_table[i].func;
    return nullptr;
}

void drain_trampolines(ppu_context* ctx)
{
    while (g_trampoline_fn) {
        void (*tf)(void*) = g_trampoline_fn;
        g_trampoline_fn = nullptr;
        tf(ctx);
    }
}

double now_seconds()
{
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}
int64_t now_ms()
{
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

// ---------------------------------------------------------------------------------------------------------------
// Layouts. Slots are DirectCarStatus vtable slots (byte offset / 4 from the vptr); displacements are into
// P = Automobile+8 (physics) unless noted S (= Automobile+0xC, the car's specification) or L (lap record).

struct Field { int slot; uint16_t disp; };

struct Layout {
    const char* name;
    int hook_slot;                           // CarDriverHuman slot wrapped
    Field tacho, speed, gear, brake, throttle, accel, wheel, handbrake, boost, oil, lat_g, velocity;
    Field fuel, fuel_cap, shift, redline, tank;   // redline, tank: displacements into S
    // race (DirectRaceStatus / DirectRaceEntryStatus slots and lap-record displacements)
    Field count;                             // DirectRaceStatus: R+disp = entry count
    Field lap, lap_override, cur, best, last, total, finished, order;
    int lap_rule;                            // 1: 1.00 (word override), 2: 2.x (s16 override, max with s16 +0x20)
    uint16_t order_flag, order_alt;          // 2.x: R+flag != 0 -> the order list at R+alt
};

const Layout kLayouts[] = {
    {"1.00", 58,
     {36, 0x674}, {44, 0x820}, {56, 0x6DC}, {31, 0x60C}, {32, 0x600}, {33, 0x604}, {29, 0x87C}, {61, 0x610},
     {68, 0x684}, {69, 0x694}, {67, 0x82C}, {6, 0x7CC},
     {106, 0x6B4}, {107, 0x6B0}, {60, 0x66A}, {60, 0x2BE}, {106, 0x11DB},
     {4, 0x988},
     {10, 0x14}, {10, 0x20}, {12, 0xA8}, {15, 0xB0}, {16, 0xAC}, {13, 0x238}, {13, 0x2F}, {8, 0x2B0},
     1, 0, 0},
    {"2.11/2.17", 65,
     {37, 0x674}, {45, 0x820}, {57, 0x6E0}, {32, 0x60C}, {33, 0x600}, {34, 0x604}, {30, 0x87C}, {63, 0x610},
     {70, 0x684}, {71, 0x694}, {69, 0x82C}, {6, 0x7CC},
     {110, 0x6B4}, {111, 0x6B0}, {62, 0x66A}, {62, 0x2AA}, {111, 0x11CB},
     {4, 0x984},
     {10, 0x14}, {10, 0x1E}, {12, 0xAC}, {15, 0xB4}, {16, 0xB0}, {13, 0x24C}, {13, 0x2F}, {8, 0x2A8},
     2, 0x3A8, 0x328},
    {"Asia 2.01", 65,
     {37, 0x674}, {45, 0x820}, {57, 0x6DC}, {32, 0x60C}, {33, 0x600}, {34, 0x604}, {30, 0x87C}, {63, 0x610},
     {70, 0x684}, {71, 0x694}, {69, 0x82C}, {6, 0x7CC},
     {109, 0x6B4}, {110, 0x6B0}, {62, 0x66A}, {62, 0x2AA}, {110, 0x11CB},
     {4, 0x984},
     {10, 0x14}, {10, 0x1E}, {12, 0xAC}, {15, 0xB4}, {16, 0xB0}, {13, 0x24C}, {13, 0x2F}, {8, 0x2A8},
     2, 0x3A8, 0x328},
};

// Same in every layout (checked through the getters above or the code that writes them):
const uint32_t kAutoPhys = 0x08;      // Automobile -> physics state P
const uint32_t kAutoSpec = 0x0C;      // Automobile -> car specification S
const uint32_t kCarObjAuto = 0x10;    // CarObject -> Automobile (DirectCarStatus valid only when set)
const uint32_t kCarObjStatus = 0x20;  // CarObject -> embedded DirectCarStatus
const uint32_t kStatusAuto = 0x14;    // DirectCarStatus -> Automobile (what every getter reads)
const uint32_t kDriverVehicle = 0x04; // CarDriver -> Vehicle (== CarObject, single inheritance)
const uint32_t kPOmega = 0x66C;       // engine angular velocity, rad/s (the game derives P+0x66a from it)
const uint32_t kPShiftFlag = 0x653;   // byte: shift indicator forced on
// [dstrig] Four blocks at the start of P, one per wheel (front left, front right, rear left, rear right), each with the
// road's speed under the tyre and, next to it, the speed the tyre turns at, both in m/s: found in a recorded drive on
// 1.00 (locked: 2.6 and 0.0; spinning at the start: 0.8 and 4.1). read_wheels checks them against the car's speed.
const uint32_t kPWheel = 0xD4, kPWheelStride = 0x14C;
const uint32_t kOrgRace = 0xA6C;      // Organizer::Impl -> race status object R
const uint32_t kRaceParam = 0x04;     // R -> race parameters (u16 +0xc laps, u16 +8 nonzero: not a lap race)
const uint32_t kEntryVehicle = 0x0C;  // race entry -> its Vehicle

// ---------------------------------------------------------------------------------------------------------------
// Found at load

const Layout* s_L;
uint32_t s_vp_driver, s_vp_car, s_vp_status, s_vp_org;   // vptr values (vtable + 8)
uint32_t s_hook_opd, s_hook_code;
int32_t s_hook_disp;                // the wrapped getter's byte: lbz r3,disp(r3)
bool s_ok_vel, s_ok_fuel, s_ok_redline;

bool s_race_ok;                     // the race part checked out
uint32_t s_arr, s_stride, s_rec;    // read from DirectRaceEntryStatus's entry helper
uint32_t s_org_opd, s_org_code, s_thk_opd, s_thk_code;
int32_t s_thk_adjust;               // the thunk's addi (-0x6c)
void (*s_org_orig)(ppu_context*);
void (*s_thk_orig)(ppu_context*);
std::atomic<uint32_t> s_org{0};     // the Organizer seen last

bool s_wrapped;
std::atomic<bool> s_trig_want{false};   // [dstrig] PAD_DS_TRIGGERS is on: the wheels' slip is read and handed to cellPad.c
std::atomic<bool> s_wheels_want{false}; // [wheels] the DiRT output is on: the wheels' speeds go in its packet
const float kSlipPulse = 0.11f;         // [dstrig] from here on a trigger pulses (read_wheels)
std::atomic<bool> s_want{false};    // something asks for the data (an output or one of the menu's displays)
std::atomic<uint32_t> s_lr_now{0};  // [finish5] the player's lap record as last found by read_race (0 = none)
std::atomic<bool> s_lapf_want{false};   // [lapfile] GT5_LAP_POST is on (and the race data can be read)
uint64_t s_course_now;              // [lapfile] the race's course code as read_race last found it (0 = none; under s_mx)

// Snapshot (all under s_mx)
std::mutex s_mx;
Gt5CarState s_pub;                  // last published
bool s_have_pub;
std::atomic<int64_t> s_pub_ms{-1};  // now_ms() of the last published update
int s_good_run;                     // consecutive good updates
uint32_t s_driver_locked;           // the driver whose car is reported (split screen: the first seen)
double s_driver_seen;
uint32_t s_seq;
unsigned s_reject[8];               // reasons, for GT5_TELEMETRY_DEBUG
bool s_debug;

// What is worked out from one update to the next (under s_mx)
struct Track {
    uint32_t vehicle = 0;
    // steering: the largest angle seen, and which way is right
    float steer_max = 1.0f;
    float steer_corr = 0.0f;        // the controller's steering times the game's, added up
    // forward acceleration
    double prev_time = 0.0;
    float prev_speed = 0.0f, lon_g = 0.0f;
    // the lap
    int lap = -1;
    uint32_t prev_lap_time = 0;
    double dist = 0.0, total = 0.0;
    bool whole = false;             // this lap was followed from its start
    bool ai = false;                // [lapfile] the autopilot drove at some moment of this lap
    std::vector<uint32_t> cur, ref; // lap time (ms) every kStep metres
    uint32_t ref_ms = 0;
    void new_car(uint32_t v)
    {
        vehicle = v;
        steer_max = 1.0f; steer_corr = 0.0f;
        prev_time = 0.0; prev_speed = 0.0f; lon_g = 0.0f;
        total = 0.0;
        new_drive();
    }
    void new_drive()                // another race, or this one started again
    {
        steer_max = 1.0f;           // the steering line's end: the most the wheel turned in this race (#86)
        lap = -1; prev_lap_time = 0; dist = 0.0; whole = false; ai = false;
        cur.clear(); ref.clear(); ref_ms = 0;
    }
} s_trk;

std::atomic<float> s_hint{0.0f};    // the controller's steering, -1 left .. +1 right
std::atomic<int64_t> s_hint_ms{-1};

bool finite_in(float v, float lo, float hi) { return v == v && v >= lo && v <= hi; }
// [bank] A value only passed on: out of its range it reads 0 (the first time said in the log).
bool s_soft_said[4];
void soft(float* v, float lo, float hi, int which)
{
    if (finite_in(*v, lo, hi)) return;
    if (!s_soft_said[which]) {
        static const char* const kName[] = {"boost", "oil pressure", "sideways acceleration"};
        s_soft_said[which] = true;
        fprintf(stderr, "[telemetry] %s read %g, out of its range: shown as 0 (the reading is kept)\n", kName[which], *v);
    }
    *v = 0.0f;
}

// ---------------------------------------------------------------------------------------------------------------
// The per-update read

enum Reject { R_PTR, R_VPTR, R_RANGE, R_RPM, R_COUNT };

bool read_car(uint32_t driver, Gt5CarState* st, uint32_t* vehicle_out, int* why)
{
    const Layout& L = *s_L;
    const uint32_t car = rd32(driver + kDriverVehicle);
    if (!plausible(car)) { *why = R_PTR; return false; }
    if (rd32(car) != s_vp_car) { *why = R_VPTR; return false; }
    if (!rd32(car + kCarObjAuto)) { *why = R_PTR; return false; }          // no car status (as the game's slot 2)
    const uint32_t cs = car + kCarObjStatus;
    if (rd32(cs) != s_vp_status) { *why = R_VPTR; return false; }
    const uint32_t a = rd32(cs + kStatusAuto);
    if (!plausible(a)) { *why = R_PTR; return false; }
    const uint32_t p = rd32(a + kAutoPhys), s = rd32(a + kAutoSpec);
    if (!plausible(p) || !plausible(s)) { *why = R_PTR; return false; }

    const float omega = rdf(p + kPOmega);
    const int rpm_int = (int16_t)rd16(p + L.shift.disp);   // P+0x66a: (short)(omega * 60 / 2pi)
    st->rpm = omega * (60.0f / 6.2831853f);
    st->rpm_tacho = rdf(p + L.tacho.disp);
    st->gear = rd8(p + L.gear.disp);
    st->speed_ms = rdf(p + L.speed.disp);
    st->throttle = rdf(p + L.throttle.disp);
    st->accel = rdf(p + L.accel.disp);
    st->brake = rdf(p + L.brake.disp);
    st->handbrake = rdf(p + L.handbrake.disp);
    st->steering_wheel = rdf(p + L.wheel.disp);
    st->boost = rdf(p + L.boost.disp);
    st->oil_pressure = rdf(p + L.oil.disp);
    st->lat_g = rdf(p + L.lat_g.disp);

    if (!finite_in(omega, -50.0f, 2700.0f) || !finite_in(st->rpm_tacho, -500.0f, 26000.0f) || st->gear > 12 ||
        !finite_in(st->speed_ms, -100.0f, 200.0f) || !finite_in(st->throttle, -0.05f, 1.05f) ||
        !finite_in(st->accel, -0.05f, 1.05f) || !finite_in(st->brake, -0.05f, 1.05f) ||
        !finite_in(st->handbrake, -0.05f, 1.05f) || !finite_in(st->steering_wheel, -30.0f, 30.0f)) {
        *why = R_RANGE;
        return false;
    }
    // [bank] Values that are only passed on (boost, oil pressure, sideways acceleration) don't drop the reading when
    // they're out of range: they read 0 then. The sideways acceleration once had to stay within 20, and at 330 km/h
    // on Daytona's banking it went past that, so the radar and the pedals went away in the middle of each turn
    // (Desturno, 6 Dec). Each says once in the log when it was out of range, with the value.
    soft(&st->boost, -10.0f, 10.0f, 0);
    soft(&st->oil_pressure, -100.0f, 1000.0f, 1);
    soft(&st->lat_g, -500.0f, 500.0f, 2);
    if (fabsf(st->lat_g) > 20.0f && !s_soft_said[3]) {
        s_soft_said[3] = true;
        fprintf(stderr, "[telemetry] sideways acceleration read %.1f (past 20): kept\n", st->lat_g);
    }
    // The game writes P+0x66a from P+0x66c every engine step: they must agree (proves P is the physics block).
    if (fabsf(st->rpm - (float)rpm_int) > 250.0f) { *why = R_RPM; return false; }
    if (st->rpm < 0.0f) st->rpm = 0.0f;
    if (st->speed_ms < 0.0f) st->speed_ms = -st->speed_ms;   // reversing: the size of it
    st->throttle = fminf(fmaxf(st->throttle, 0.0f), 1.0f);
    st->accel = fminf(fmaxf(st->accel, 0.0f), 1.0f);
    st->brake = fminf(fmaxf(st->brake, 0.0f), 1.0f);
    st->handbrake = fminf(fmaxf(st->handbrake, 0.0f), 1.0f);
    st->valid = GT5T_CAR;

    // the shift light as DirectCarStatus does it: rpm_int > redline || P+0x653
    const uint32_t red = rd16(s + L.redline.disp);
    if (s_ok_redline && red >= 1000 && red <= 25000) {
        st->rpm_redline = (float)red;
        st->shift_light = (rpm_int > (int)red || rd8(p + kPShiftFlag)) ? 1 : 0;
        st->valid |= GT5T_REDLINE;
    }

    if (s_ok_vel) {
        // DirectCarStatus slot 6 hands out {P+0x7cc, P+0x7d4, -P+0x7d0}
        const float vx = rdf(p + L.velocity.disp), vz = rdf(p + L.velocity.disp + 4), vy = rdf(p + L.velocity.disp + 8);
        const float v[3] = {vx, vy, -vz};
        const float mag = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
        if (mag == mag && fabsf(mag - st->speed_ms) <= 3.0f + 0.25f * st->speed_ms) {
            memcpy(st->vel, v, sizeof v);
            st->valid |= GT5T_VELOCITY;
        }
    }

    if (s_ok_fuel) {
        const float cap = rdf(p + L.fuel_cap.disp), cur = rdf(p + L.fuel.disp);
        // cap == 0: fuel isn't simulated in this race
        if (cap > 0.0f && finite_in(cap, 1.0f, 500.0f) && finite_in(cur, 0.0f, cap + 1.0f)) {
            st->fuel = cur;
            st->fuel_capacity = cap;
            st->valid |= GT5T_FUEL;
        }
    }
    *vehicle_out = car;
    return true;
}

// [dstrig] The wheels' slip. The blocks count once the road's speed under the four wheels has agreed with the car's
// speed for a while (the middle of the four: in a spin each has its own), and never again after it plainly didn't.
void read_wheels(uint32_t car, Gt5CarState* st)
{
    static int good, bad;          // updates; bad counts ten to one
    if (bad > 300) return;
    const uint32_t p = rd32(rd32(car + kCarObjStatus + kStatusAuto) + kAutoPhys);
    float road[4], rim[4], mid = 0.0f;
    for (int i = 0; i < 4; i++) {
        road[i] = rdf(p + kPWheel + kPWheelStride * (uint32_t)i);
        rim[i] = rdf(p + kPWheel + kPWheelStride * (uint32_t)i + 4);
        if (!finite_in(road[i], -150.0f, 150.0f) || !finite_in(rim[i], -500.0f, 500.0f)) { bad += 10; return; }
        mid += 0.25f * road[i];
    }
    if (good < 120 || bad) {
        if (st->speed_ms > 5.0f && fabsf(st->lat_g) < 0.3f) {   // straight on
            if (fabsf(fabsf(mid) - st->speed_ms) < 0.5f + 0.05f * st->speed_ms) { good++; if (bad > 0) bad--; }
            else bad += 10;
            if (good == 120)
                fprintf(stderr, "[telemetry] the wheels' speeds are read: at %.1f m/s the road passes the wheels at %.1f %.1f %.1f %.1f\n",
                        st->speed_ms, road[0], road[1], road[2], road[3]);
            if (bad > 300)
                fprintf(stderr, "[telemetry] the wheels' speeds don't agree with the car's (%.1f and %.1f m/s): not used\n", mid, st->speed_ms);
        }
        if (good < 120) return;
    }
    // The slip as the game's tyres have it: the difference over the road's speed, which counts as 15 m/s when it is less.
    // On tarmac half the brakes give 0.07 to 0.09, full ones with ABS stay at 0.13 to 0.14, where the tyre grips most,
    // and full throttle without wheelspin gives 0.03 to 0.05 (1.00, Special Stage Route 7, a small road car).
    for (int i = 0; i < 4; i++) {
        const float v = fabsf(road[i]), w = fabsf(rim[i]), d = fabsf(rim[i] - road[i]) / fmaxf(v, 15.0f);
        if (w < v && rim[i] * road[i] >= 0.0f) st->slip_brake = fmaxf(st->slip_brake, d);
        else st->slip_drive = fmaxf(st->slip_drive, d);
        st->wheel_ms[i] = rim[i];   // [wheels]
    }
    st->valid |= GT5T_WHEELS;
}

void read_race(uint32_t vehicle, Gt5CarState* st)
{
    const Layout& L = *s_L;
    const uint32_t org = s_org.load(std::memory_order_relaxed);
    if (!s_race_ok || !plausible(org) || rd32(org) != s_vp_org) return;
    const uint32_t r = rd32(org + kOrgRace);
    if (!plausible(r)) return;
    const int32_t n = (int32_t)rd32(r + L.count.disp);
    const uint32_t arr = rd32(r + s_arr);
    if (n < 1 || n > 64 || !plausible(arr)) return;
    int idx = -1;
    for (int i = 0; i < n; i++)
        if (rd32(arr + (uint32_t)i * s_stride + kEntryVehicle) == vehicle) {
            if (idx >= 0) return;   // twice: something is wrong
            idx = i;
        }
    if (idx < 0) return;
    const uint32_t lr = arr + (uint32_t)idx * s_stride + s_rec;   // the lap record
    s_lr_now.store(lr, std::memory_order_relaxed);

    int32_t lap, lap_word, lap_over, lap_max = 0;
    if (L.lap_rule == 1) {
        lap_over = (int32_t)rd32(lr + L.lap_override.disp);
        lap_word = (int32_t)rd32(lr + L.lap.disp);
        lap = lap_over ? lap_over : lap_word;
    } else {
        lap_over = (int16_t)rd16(lr + L.lap_override.disp);
        lap_word = (int32_t)rd32(lr + L.lap.disp);
        lap_max = (int16_t)rd16(lr + 0x20);
        lap = lap_over ? lap_over : (lap_word < lap_max ? lap_max : lap_word);
    }
    const uint32_t cur = rd32(lr + L.cur.disp), last = rd32(lr + L.last.disp), best = rd32(lr + L.best.disp);
    const uint8_t fin = rd8(lr + L.finished.disp);
    const uint32_t total = rd32(lr + L.total.disp);
    const uint32_t kDay = 24u * 3600u * 1000u;
    auto t = [&](uint32_t v) -> uint32_t { return (v == kNoTime || v >= kDay) ? 0 : v; };
    if (lap >= 0 && lap <= 999 && cur < kDay) {
        st->lap = lap;
        st->lap_time_ms = cur;
        st->last_lap_ms = t(last);
        st->best_lap_ms = t(best);
        st->finished = fin ? 1 : 0;
        st->total_time_ms = fin ? t(total) : 0;
        st->lap_word = lap_word;
        st->lap_over = lap_over;
        st->lap_max = lap_max;
        st->total_any_ms = t(total);
        st->entry_index = idx;
        st->valid |= GT5T_LAP;
    }

    // race order: a list of entry indices (u16), first = leader
    uint32_t list = r + L.order.disp;
    if (L.order_flag && rd32(r + L.order_flag)) list = r + L.order_alt;
    int pos = 0, bad = 0;
    for (int i = 0; i < n; i++) {
        const int e = rd16(list + 2 * i);
        if (e >= n) bad++;
        if (e == idx && !pos) pos = i + 1;
    }
    if (!bad && pos) {
        st->position = pos;
        st->cars = n;
        st->valid |= GT5T_POSITION;
    }

    const uint32_t prm = rd32(r + kRaceParam);
    if (plausible(prm) && rd16(prm + 8) == 0) {
        const int laps = rd16(prm + 0x0C);
        if (laps >= 1 && laps <= 999) {
            st->laps_total = laps;
            st->valid |= GT5T_LAPS_TOTAL;
        }
    }
    // [lapfile] The course code, a u64 at +0x28 of the race parameter data (gt5_racecars.cpp kCourseCode, same on all
    // five releases), only for the lap file. Every code in a 1.00 save's t_course_data has 41 in its high word and a
    // small number in its low word; anything else is taken as not a course code. [I: not seen in a race]
    s_course_now = 0;
    if (plausible(prm)) {
        const uint32_t hi = rd32(prm + 0x28), lo = rd32(prm + 0x2C);
        if (hi == 41 && lo > 0 && lo < 4096) s_course_now = ((uint64_t)hi << 32) | lo;
    }
}

// ---- [lapfile] GT5_LAP_POST: whole laps for the launcher -----------------------------------------------------------
// A lap followed from the line to the line (as the lap time difference's reference is) is appended to laps\laps.txt,
// relative to the folder the game runs in (play.bat starts it in the GT5 folder):
//   <UTC time>\t<lap ms>\tcourse=<code>\tcars=<cars in the race>\tlaps=<laps of the race>\tmetres=<driven>
//   [\tchanged=1][\tai=1]
// (course, cars, laps only when known). The launcher's Laps to Discord window reads it; the game sends nothing.
// changed=1: a car mod that changes more than prices or sounds was on (an engine swap, power, weight...), or this
// race took the tyre grip settings; ai=1: the autopilot drove at some moment of the lap. The launcher posts neither.
// A replay that shows a lap again writes it again (the car's data doesn't tell a replay apart): the launcher leaves
// out a time it already lists. Written on a short thread of its own, so the game's update never waits for the disk.
struct LapLine { uint32_t ms; int cars, laps, metres; uint64_t course; bool changed, ai; };

void lap_write(LapLine l)
{
    static std::mutex mx;
    std::lock_guard<std::mutex> lk(mx);
#ifdef _WIN32
    _mkdir("laps");
#else
    mkdir("laps", 0755);
#endif
    FILE* f = fopen("laps/laps.txt", "ab");
    static bool said_ok, said_bad;
    if (!f) {
        if (!said_bad) { said_bad = true; fprintf(stderr, "[laps] laps\\laps.txt can't be written: the launcher won't see your laps\n"); }
        return;
    }
    // A long file starts over (the launcher lists the newest 30).
    if (fseek(f, 0, SEEK_END) == 0 && ftell(f) > 256 * 1024) {
        fclose(f);
        remove("laps/laps.old.txt");
        rename("laps/laps.txt", "laps/laps.old.txt");
        f = fopen("laps/laps.txt", "ab");
        if (!f) return;
    }
    const time_t now = time(nullptr);
    struct tm g;
#ifdef _WIN32
    gmtime_s(&g, &now);
#else
    gmtime_r(&now, &g);
#endif
    char line[200];
    int n = snprintf(line, sizeof line, "%04d-%02d-%02dT%02d:%02d:%02dZ\t%u", g.tm_year + 1900, g.tm_mon + 1, g.tm_mday,
                     g.tm_hour, g.tm_min, g.tm_sec, l.ms);
    if (l.course) n += snprintf(line + n, sizeof line - n, "\tcourse=%llu", (unsigned long long)l.course);
    if (l.cars > 0) n += snprintf(line + n, sizeof line - n, "\tcars=%d", l.cars);
    if (l.laps > 0) n += snprintf(line + n, sizeof line - n, "\tlaps=%d", l.laps);
    if (l.metres > 0) n += snprintf(line + n, sizeof line - n, "\tmetres=%d", l.metres);
    if (l.changed) n += snprintf(line + n, sizeof line - n, "\tchanged=1");
    if (l.ai) n += snprintf(line + n, sizeof line - n, "\tai=1");
    snprintf(line + n, sizeof line - n, "\r\n");
    fputs(line, f);
    fclose(f);
    if (!said_ok) { said_ok = true; fprintf(stderr, "[laps] whole laps go to laps\\laps.txt (GT5_LAP_POST)\n"); }
}

// Under s_mx, as the line is crossed: the values are copied and written elsewhere.
void lap_note(uint32_t lap_ms, double metres, const Gt5CarState* st, bool ai)
{
    LapLine l;
    l.ms = lap_ms;
    l.changed = gt5_cars_mod_changes() != 0 || gt5_grip_now() != 0;
    l.ai = ai;
    l.cars = (st->valid & GT5T_POSITION) ? st->cars : 0;
    l.laps = (st->valid & GT5T_LAPS_TOTAL) ? st->laps_total : 0;
    l.metres = metres > 0.0 && metres < 1e6 ? (int)(metres + 0.5) : 0;
    l.course = s_course_now;
    std::thread([l] { lap_write(l); }).detach();
}

// Steering as -1 left .. +1 right, forward acceleration, the distance driven and the lap time difference: what
// the game doesn't keep as a plain number, worked out from one update to the next. Under s_mx.
void derive(uint32_t vehicle, double now, Gt5CarState* st)
{
    Track& t = s_trk;
    if (t.vehicle != vehicle) t.new_car(vehicle);

    // Steering. The game keeps the steering wheel's angle; how far the wheel turns differs from car to car, so
    // the angle is shown over the largest seen. Which sign is right isn't known from the code: it is taken from
    // the controller (gt5_telemetry_steer_hint) as soon as the player has steered a little; until then positive
    // is taken as left.
    const float ang = st->steering_wheel;
    if (fabsf(ang) > t.steer_max) t.steer_max = fabsf(ang);
    const float norm = ang / t.steer_max;
    const float hint = s_hint.load(std::memory_order_relaxed);
    if (fabsf(hint) > 0.4f && fabsf(norm) > 0.1f && now_ms() - s_hint_ms.load(std::memory_order_relaxed) < 200) {
        t.steer_corr += hint * norm;
        if (t.steer_corr > 50.0f) t.steer_corr = 50.0f;
        if (t.steer_corr < -50.0f) t.steer_corr = -50.0f;
    }
    st->steer_sure = fabsf(t.steer_corr) > 3.0f ? 1 : 0;
    st->steer = (st->steer_sure ? (t.steer_corr > 0.0f ? 1.0f : -1.0f) : -1.0f) * norm;

    // Forward acceleration from the speed (the game's own number wasn't found).
    const double dt = now - t.prev_time;
    if (t.prev_time > 0.0 && dt > 0.002 && dt < 0.2) {
        const float a = (st->speed_ms - t.prev_speed) / (float)dt / 9.80665f;
        if (a == a && fabsf(a) < 10.0f) t.lon_g += (a - t.lon_g) * 0.25f;
        t.prev_time = now;
        t.prev_speed = st->speed_ms;
    } else if (!(dt > 0.0 && dt <= 0.002)) {
        t.prev_time = now;
        t.prev_speed = st->speed_ms;
        if (dt >= 0.2 || dt < 0.0) t.lon_g = 0.0f;
    }
    st->lon_g = t.lon_g;

    if (!(st->valid & GT5T_LAP)) {
        st->total_distance_m = (float)t.total;
        return;
    }
    const int lap = st->lap;
    const uint32_t lt = st->lap_time_ms;
    const bool ai_now = gt5_autopilot_state() == 2;   // [lapfile]
    if (t.lap < 0) {
        // first sight of this drive: this lap wasn't seen from its start
        t.lap = lap; t.prev_lap_time = lt; t.dist = 0.0; t.whole = false; t.cur.clear();
    } else if (lap < t.lap || (lap == t.lap && lt + 1000 < t.prev_lap_time)) {
        t.new_drive();              // the race was started again, or it is another one
        t.lap = lap; t.prev_lap_time = lt;
    } else if (lap > t.lap) {
        // Over the line. A lap followed from its start, faster than the reference, becomes the reference.
        uint32_t lap_ms = t.prev_lap_time;      // the finished lap's clock as last seen (an update early at most)
        const uint32_t last = st->last_lap_ms;
        if (last && (last > lap_ms ? last - lap_ms : lap_ms - last) < 250) lap_ms = last;
        // [lapfile] a whole lap (followed from its start) for the launcher
        if (lap == t.lap + 1 && t.whole && lap_ms > 5000 && lap_ms < 30u * 60000u && t.dist > 300.0 &&
            s_lapf_want.load(std::memory_order_relaxed))
            lap_note(lap_ms, t.dist, st, t.ai || ai_now);
        t.ai = false;   // the new lap starts with what the update below sees
        if (lap == t.lap + 1 && t.whole && t.cur.size() >= 25 && lap_ms > 5000 && (t.ref.empty() || lap_ms < t.ref_ms)) {
            t.ref.swap(t.cur);
            t.ref_ms = lap_ms;
        }
        t.cur.clear();
        t.whole = lap == t.lap + 1 && lt < 1000;   // the new lap's clock started at the line just now
        t.dist = (double)st->speed_ms * (double)lt / 1000.0;
        t.total += t.dist;
        t.lap = lap; t.prev_lap_time = lt;
    } else {
        const uint32_t dms = lt - t.prev_lap_time;   // the game's own clock: right at any game speed
        if (dms > 0 && dms <= 250) {
            const double d = (double)st->speed_ms * (double)dms / 1000.0;
            t.dist += d;
            t.total += d;
        }
        t.prev_lap_time = lt;
    }
    if (ai_now) t.ai = true;   // [lapfile]
    if (t.whole) {
        while (t.cur.size() < kTraceMax && (double)t.cur.size() * kStep <= t.dist) t.cur.push_back(lt);
        st->lap_distance_m = (float)t.dist;
        st->valid |= GT5T_DISTANCE;
        if (!t.ref.empty() && !st->finished) {
            const double pos = t.dist / kStep;
            const size_t i = (size_t)pos;
            double ref_t;
            if (i + 1 < t.ref.size()) ref_t = (double)t.ref[i] + ((double)t.ref[i + 1] - (double)t.ref[i]) * (pos - (double)i);
            else ref_t = (double)t.ref_ms;
            float d = (float)(((double)lt - ref_t) / 1000.0);
            if (d > 99.99f) d = 99.99f;
            if (d < -99.99f) d = -99.99f;
            st->delta_s = d;
            st->valid |= GT5T_DELTA;
        }
    }
    st->ref_lap_ms = t.ref_ms;
    st->total_distance_m = (float)t.total;
}

// ---- [radar] the other cars around the player's (GT5_HUD_RADAR) -------------------------------------------------
// Where each car is and which way it points, read from its physics block P (Automobile+8, the block the car data
// above comes from) for every entry of the race's car list (R, as read_race reads it), once per update of the
// player's driver. In P, the same in all five executables:
//   +0x10  position x, y, z in metres; z is up (the physics step takes 9.8 off the third velocity component)
//   +0x1C  3x3 rotation, packed; its rows are the car's own axes in the world: row 0 the long axis (P+0x7C4, the
//          speed along the car, is velocity . row 0), row 2 the car's up axis
//   +0x7CC velocity x, y, z (the layout's velocity field)
// The two displacements are found at load from the game's own code, each shape exactly once:
//   (a) the copy loop: "stfs fA,D(rB)" and within 4 instructions "stfs fC,0x7cc(rB)": D = the position
//   (b) after "addi r3,r3,0x810" (the quaternion) nine "stfs fX,D0..D0+0x20(r29)": D0 = the rotation
// and the rotation must follow the position (D0 = D + 12). tools\radar_static_check2.py does the same on the ELFs.
// What the code doesn't settle is checked while the player drives, each with one line in the log:
//   * the up axis: the player's row 2 must lie along world z (else no radar)
//   * the front: which end of the long axis the player's velocity points along, at speed (if neither, no radar)
//   * left and right: which way the car turns while the controller steers; worked out from the code as
//     right = front x up, swapped if the steering says the opposite
//   * metres: the distance moved against the speed (reported only)

const float kRadarLevel = 6.0f;     // metres over or under the player's road (+5 % of the distance, for crests and
                                    // dips): a car on a bridge over the track or under it is left out

bool s_radar_ok;                    // both shapes found once (gt5_radar_found)
uint32_t s_pos_disp, s_mat_disp;    // into P
std::atomic<bool> s_radar_want{false};
bool s_radar_dead;                  // a check while driving failed: no radar until the next start

// Under s_mx: the last read, relative to the player's car
struct RadarRead {
    int n = 0;
    double time = 0.0;              // 0 = the last update gave no radar
    Gt5RadarCar car[64];
    Gt5RadarWorld world;            // [rig-world] the same update in world terms
} s_rad;
bool s_rad_took, s_rad_said_first, s_rad_said_none;
int s_rad_fail_run;
// the checks (under s_mx)
float s_fwd = 1.0f, s_side = 1.0f;
bool s_fwd_known, s_side_known, s_unit_said;
int s_up_n, s_fwd_n, s_fwd_pos, s_fwd_neg, s_side_n, s_side_agree;
double s_up_sum, s_unit_moved, s_unit_speed, s_unit_t, s_head_t;
float s_unit_p[2], s_head;

struct Pose { float pos[3], fwd[3], up[3]; };

// A race entry's car -> its physics block, 0 unless every step checks out (any class whose embedded car status
// is a DirectCarStatus, as the player's).
uint32_t radar_phys(uint32_t car)
{
    if (!plausible(car) || !in_image(rd32(car)) || !rd32(car + kCarObjAuto)) return 0;
    const uint32_t cs = car + kCarObjStatus;
    if (rd32(cs) != s_vp_status) return 0;
    const uint32_t a = rd32(cs + kStatusAuto);
    if (!plausible(a)) return 0;
    const uint32_t p = rd32(a + kAutoPhys);
    return plausible(p) ? p : 0;
}

bool radar_pose(uint32_t p, Pose* o)
{
    for (int i = 0; i < 3; i++) {
        o->pos[i] = rdf(p + s_pos_disp + 4 * i);
        o->fwd[i] = rdf(p + s_mat_disp + 4 * i);
        o->up[i] = rdf(p + s_mat_disp + 24 + 4 * i);
        if (!finite_in(o->pos[i], -100000.0f, 100000.0f) || !finite_in(o->fwd[i], -1.1f, 1.1f) ||
            !finite_in(o->up[i], -1.1f, 1.1f))
            return false;
    }
    const float ff = o->fwd[0] * o->fwd[0] + o->fwd[1] * o->fwd[1] + o->fwd[2] * o->fwd[2];
    const float uu = o->up[0] * o->up[0] + o->up[1] * o->up[1] + o->up[2] * o->up[2];
    const float fu = o->fwd[0] * o->up[0] + o->fwd[1] * o->up[1] + o->fwd[2] * o->up[2];
    return fabsf(ff - 1.0f) < 0.05f && fabsf(uu - 1.0f) < 0.05f && fabsf(fu) < 0.1f;   // unit and square
}

void find_radar()
{
    const uint32_t vel = s_L->velocity.disp;   // 0x7cc in every layout
    int na = 0, nb = 0;
    uint32_t pos = 0, mat = 0;
    for (uint32_t ea = kImageLo; ea + 4 * 32 < kImageHi; ea += 4) {
        const uint32_t w = rd32(ea);
        if ((w >> 26) == 52) {                                   // stfs
            const uint32_t b = (w >> 16) & 31, d = w & 0xFFFF;
            if (b > 2 && d < 0x100 && (d & 3) == 0)
                for (int k = 1; k <= 4; k++) {
                    const uint32_t x = rd32(ea + 4 * k);
                    if ((x >> 26) == 52 && ((x >> 16) & 31) == b && (x & 0xFFFF) == vel) { na++; pos = d; break; }
                }
        } else if (w == 0x38630810) {                            // addi r3,r3,0x810
            uint32_t seen = 0;                                   // bit i: stfs fX,4*i(r29)
            for (int k = 1; k <= 30; k++) {
                const uint32_t x = rd32(ea + 4 * k), d = x & 0xFFFF;
                if ((x >> 26) == 52 && ((x >> 16) & 31) == 29 && d < 0x80 && (d & 3) == 0) seen |= 1u << (d >> 2);
            }
            for (uint32_t i = 0; i + 9 <= 32; i++)
                if (((seen >> i) & 0x1FFu) == 0x1FFu) { nb++; mat = 4 * i; break; }
        }
    }
    if (na == 1 && nb == 1 && mat == pos + 12 && mat + 0x24 <= vel) {
        s_pos_disp = pos;
        s_mat_disp = mat;
        s_radar_ok = true;
        fprintf(stderr, "[radar] the cars' positions can be read (+0x%X, rotation +0x%X of each car's physics block)\n",
                pos, mat);
    } else {
        fprintf(stderr, "[radar] the cars' positions aren't found in this executable (position shapes %d, rotation"
                        " shapes %d, +0x%X/+0x%X): no radar\n", na, nb, pos, mat);
    }
}

enum { RN_ORG = 1, RN_LIST, RN_PLAYER, RN_NOT_LISTED };
const char* const kRadarNone[] = {"", "the race update hasn't been seen", "the race's car list doesn't read",
                                  "the player's car doesn't read", "the player's car isn't in the race's car list"};

void radar_none(int why)
{
    s_rad.time = 0.0;
    if (s_rad_took || s_rad_said_none) return;
    if (++s_rad_fail_run >= 300) {             // about five seconds of driving and never a car list
        s_rad_said_none = true;
        fprintf(stderr, "[radar] no radar after %d updates of driving: %s\n", s_rad_fail_run, kRadarNone[why]);
    }
}

void radar_dead(const char* what)
{
    s_radar_dead = true;
    s_rad.time = 0.0;
    fprintf(stderr, "[radar] check failed: %s: no radar until the game is started again\n", what);
}

// The checks the code can't settle, on the player's own car (see the top of this part). F: the front as used now.
void radar_checks(uint32_t pp, const Pose& me, const float F[2], double now, float speed)
{
    if (s_up_n < 120) {
        s_up_sum += me.up[2];
        if (++s_up_n == 120) {
            const double avg = s_up_sum / 120.0;
            char t[96];
            snprintf(t, sizeof t, "the car's up axis isn't world z (%.2f on average)", avg);
            if (fabs(avg) < 0.8) { radar_dead(t); return; }
            fprintf(stderr, "[radar] check: the car's up axis is world z (%.2f on average over 120 updates)\n", avg);
        }
    }
    float vx = 0.0f, vy = 0.0f;
    if (s_ok_vel) {
        vx = rdf(pp + s_L->velocity.disp);
        vy = rdf(pp + s_L->velocity.disp + 4);
        if (!finite_in(vx, -200.0f, 200.0f) || !finite_in(vy, -200.0f, 200.0f)) vx = vy = 0.0f;
    }
    const float vh = sqrtf(vx * vx + vy * vy);
    const float fl = sqrtf(me.fwd[0] * me.fwd[0] + me.fwd[1] * me.fwd[1]);
    if (!s_fwd_known && vh > 5.0f && fl > 0.3f) {
        const float c = (vx * me.fwd[0] + vy * me.fwd[1]) / (vh * fl);
        if (c > 0.8f) s_fwd_pos++;
        else if (c < -0.8f) s_fwd_neg++;
        if (++s_fwd_n == 240) {
            s_fwd_known = true;
            if (s_fwd_pos >= 180 || s_fwd_neg >= 180) {
                s_fwd = s_fwd_pos >= 180 ? 1.0f : -1.0f;
                fprintf(stderr, "[radar] check: the car moves along its long axis in %d of 240 updates at speed (front"
                                " = its %s end)\n", s_fwd_pos >= 180 ? s_fwd_pos : s_fwd_neg, s_fwd > 0.0f ? "+" : "-");
            } else {
                char t[128];
                snprintf(t, sizeof t, "the car's long axis doesn't follow its motion (+ %d, - %d of 240 updates)",
                         s_fwd_pos, s_fwd_neg);
                radar_dead(t);
                return;
            }
        }
    }
    // Left and right: a right turn while moving forward turns the front clockwise seen from above (z up), so the
    // heading falls; that holds if right = front x up, which is what the radar uses until told otherwise.
    const float head = atan2f(F[1], F[0]);
    const double dt = now - s_head_t;
    if (!s_side_known && s_fwd_known && s_head_t > 0.0 && dt > 0.0005 && dt < 0.1) {
        float dh = head - s_head;
        if (dh > 3.14159265f) dh -= 6.28318531f;
        if (dh < -3.14159265f) dh += 6.28318531f;
        const float hint = s_hint.load(std::memory_order_relaxed);
        const bool fresh = now_ms() - s_hint_ms.load(std::memory_order_relaxed) < 200;
        if (fresh && fabsf(hint) > 0.35f && vx * F[0] + vy * F[1] > 8.0f && fabsf(dh) / (float)dt > 0.05f) {
            if ((hint > 0.0f) == (dh < 0.0f)) s_side_agree++;
            if (++s_side_n == 150) {
                s_side_known = true;
                if (s_side_agree >= 113) {
                    fprintf(stderr, "[radar] check: left and right agree with the steering (%d of 150 turns)\n", s_side_agree);
                } else if (s_side_agree <= 37) {
                    s_side = -1.0f;
                    fprintf(stderr, "[radar] check: the car turned against the steering in %d of 150 turns: left and"
                                    " right swapped\n", 150 - s_side_agree);
                } else {
                    fprintf(stderr, "[radar] check: left and right couldn't be told from the steering (%d of 150 turns"
                                    " agree): kept as worked out from the code\n", s_side_agree);
                }
            }
        }
    }
    s_head = head;
    s_head_t = now;
    if (!s_unit_said) {
        const double ut = now - s_unit_t;
        if (s_unit_t > 0.0 && ut > 0.0 && ut < 0.1) {
            const float dx = me.pos[0] - s_unit_p[0], dy = me.pos[1] - s_unit_p[1];
            const float d = sqrtf(dx * dx + dy * dy);
            if (d < 20.0f) {
                s_unit_moved += d;
                s_unit_speed += (double)speed * ut;
            }
        }
        s_unit_p[0] = me.pos[0];
        s_unit_p[1] = me.pos[1];
        s_unit_t = now;
        if (s_unit_speed > 500.0) {
            s_unit_said = true;
            fprintf(stderr, "[radar] check: the car moved %.0f m while its speed adds up to %.0f m (%.2f; 1.00 = the"
                            " positions are metres, lower when the game runs slower than real time)\n",
                    s_unit_moved, s_unit_speed, s_unit_moved / s_unit_speed);
        }
    }
}

// Under s_mx, after a good update of the player's car.
void radar_take(uint32_t vehicle, double now, float speed)
{
    s_rad.time = 0.0;
    if (!s_radar_ok || s_radar_dead) return;
    const uint32_t org = s_org.load(std::memory_order_relaxed);
    if (!plausible(org) || rd32(org) != s_vp_org) return radar_none(RN_ORG);
    const uint32_t r = rd32(org + kOrgRace);
    if (!plausible(r)) return radar_none(RN_LIST);
    const int32_t n = (int32_t)rd32(r + s_L->count.disp);
    const uint32_t arr = rd32(r + s_arr);
    if (n < 1 || n > 64 || !plausible(arr)) return radar_none(RN_LIST);
    const uint32_t pp = radar_phys(vehicle);
    Pose me;
    if (!pp || !radar_pose(pp, &me)) return radar_none(RN_PLAYER);
    const float fl = sqrtf(me.fwd[0] * me.fwd[0] + me.fwd[1] * me.fwd[1]);
    if (fl < 0.3f) return;                     // standing on its nose or its tail: no front to draw by
    const float F[2] = {s_fwd * me.fwd[0] / fl, s_fwd * me.fwd[1] / fl};
    const float R[2] = {s_side * F[1], -s_side * F[0]};
    int listed = 0, empty = 0, bad = 0, out = 0;
    Gt5RadarWorld& w = s_rad.world;     // [rig-world]
    w.count = 0;
    for (int i = 0; i < n; i++) {
        const uint32_t car = rd32(arr + (uint32_t)i * s_stride + kEntryVehicle);
        if (car == vehicle) { listed++; continue; }
        if (!car) { empty++; continue; }
        const uint32_t p = radar_phys(car);
        Pose o;
        if (!p || !radar_pose(p, &o)) { bad++; continue; }
        if (w.count < GT5_RADAR_MAX) {
            Gt5RadarWorldCar& wc = w.car[w.count++];
            memcpy(wc.pos, o.pos, sizeof wc.pos);
            wc.entry = i;
        }
        const float gl = sqrtf(o.fwd[0] * o.fwd[0] + o.fwd[1] * o.fwd[1]);
        const float dx = o.pos[0] - me.pos[0], dy = o.pos[1] - me.pos[1], dz = o.pos[2] - me.pos[2];
        // above or below the road the player's car stands on (its up axis: a hill tilts it, a bridge doesn't)
        const float over = dx * me.up[0] + dy * me.up[1] + dz * me.up[2];
        if (gl < 0.3f || fabsf(over) > kRadarLevel + 0.05f * sqrtf(dx * dx + dy * dy)) continue;
        const float gx = s_fwd * o.fwd[0] / gl, gy = s_fwd * o.fwd[1] / gl;
        Gt5RadarCar& c = s_rad.car[out++];
        c.ahead = dx * F[0] + dy * F[1];
        c.right = dx * R[0] + dy * R[1];
        c.dir_ahead = gx * F[0] + gy * F[1];
        c.dir_right = gx * R[0] + gy * R[1];
        c.dist = sqrtf(c.ahead * c.ahead + c.right * c.right);
    }
    if (listed != 1) return radar_none(RN_NOT_LISTED);
    s_rad.n = out;
    s_rad.time = now;
    w.seq = s_seq;
    w.host_time = now;
    memcpy(w.me, me.pos, sizeof w.me);
    w.fwd[0] = F[0]; w.fwd[1] = F[1];
    w.right[0] = R[0]; w.right[1] = R[1];
    s_rad_took = true;
    if (!s_rad_said_first) {
        s_rad_said_first = true;
        fprintf(stderr, "[radar] %d cars found in the race (%d others placed, %d turned down, %d empty entries):"
                        " positions +0x%X, rotation +0x%X of each car's physics block\n",
                n, out, bad, empty, s_pos_disp, s_mat_disp);
    }
    radar_checks(pp, me, F, now, speed);
}
// ---- [/radar] ---------------------------------------------------------------------------------------------------

void snapshot(uint32_t driver)
{
    if (rd32(driver) != s_vp_driver) return;   // another class reaching this getter
    const double now = now_seconds();
    std::lock_guard<std::mutex> lk(s_mx);
    if (s_driver_locked && s_driver_locked != driver && now - s_driver_seen < kStaleSeconds) return;
    Gt5CarState st;
    memset(&st, 0, sizeof st);
    uint32_t vehicle = 0;
    int why = 0;
    if (!read_car(driver, &st, &vehicle, &why)) {
        s_good_run = 0;
        s_reject[why]++;
        return;
    }
    read_race(vehicle, &st);
    const bool trig = s_trig_want.load(std::memory_order_relaxed);
    if (trig || s_wheels_want.load(std::memory_order_relaxed)) {   // [dstrig] [wheels]
        read_wheels(vehicle, &st);
        const bool w = (st.valid & GT5T_WHEELS) != 0;
        if (trig)
            cellPad_drive_feel(w && st.brake > 0.1f && st.slip_brake > kSlipPulse, w && st.throttle > 0.1f && st.slip_drive > kSlipPulse);
    }
    s_driver_locked = driver;
    s_driver_seen = now;
    if (++s_good_run < kSettleFrames) return;
    derive(vehicle, now, &st);
    st.host_time = now;
    st.seq = ++s_seq;
    s_pub = st;
    s_have_pub = true;
    s_pub_ms.store(now_ms(), std::memory_order_relaxed);
    if (s_radar_want.load(std::memory_order_relaxed)) radar_take(vehicle, now, st.speed_ms);   // [radar]
}

// ---------------------------------------------------------------------------------------------------------------
// Wrappers

void driver_hook(ppu_context* ctx)
{
    const uint32_t self = (uint32_t)ctx->gpr[3];
    ctx->gpr[3] = rd8(self + (uint32_t)s_hook_disp);   // the getter itself: lbz r3,disp(r3); blr
    if (s_want.load(std::memory_order_relaxed) && plausible(self)) snapshot(self);
}

void org_hook(ppu_context* ctx)
{
    const uint32_t self = (uint32_t)ctx->gpr[3];
    if (plausible(self) && rd32(self) == s_vp_org) s_org.store(self, std::memory_order_relaxed);
    s_org_orig(ctx);
    drain_trampolines(ctx);
}

void org_thunk_hook(ppu_context* ctx)
{
    const uint32_t self = (uint32_t)ctx->gpr[3] + (uint32_t)s_thk_adjust;
    if (plausible(self) && rd32(self) == s_vp_org) s_org.store(self, std::memory_order_relaxed);
    s_thk_orig(ctx);
    drain_trampolines(ctx);
}

// [radar-org] The same Organizer from its per-vblank update (vtable slot 10, which runs the race tick): on 2.11
// nothing passes slot 22's descriptor during a race, so the race data never came (Desturno, US 2.11, v0.1.193). On
// Windows gt5_ticks.cpp wraps that update and hands each Organizer to gt5_telemetry_org_seen (below); where
// gt5_ticks.cpp isn't built this file wraps it.
void note_org(uint32_t self)
{
    if (s_race_ok && plausible(self) && rd32(self) == s_vp_org) s_org.store(self, std::memory_order_relaxed);
}
#ifndef _WIN32
uint32_t s_upd_opd;
void (*s_upd_orig)(ppu_context*);
void org_update_hook(ppu_context* ctx)
{
    note_org((uint32_t)ctx->gpr[3]);
    s_upd_orig(ctx);
    drain_trampolines(ctx);
}
#endif

// ---------------------------------------------------------------------------------------------------------------
// Finding everything

bool check(uint32_t vt, const Field& f, int depth = 1) { return uses_disp(slot_code(vt, f.slot), f.disp, depth); }

void find_all()
{
    const char* dbg = getenv("GT5_TELEMETRY_DEBUG");
    s_debug = dbg && dbg[0] == '1';
    const uint32_t vt_drv = find_vtable("N7GTPilot14CarDriverHumanE");
    const uint32_t vt_car = find_vtable("N9GTVehicle9CarObjectE");
    const uint32_t vt_cs = find_vtable("N9GTVehicle15DirectCarStatusE");
    if (!vt_drv || !vt_car || !vt_cs) {
        fprintf(stderr, "[telemetry] the car classes aren't found in this executable: no car data\n");
        return;
    }
    // The hook: two adjacent one-instruction getters `lbz r3,E(r3); blr` / `lbz r3,E+1(r3); blr`, the second wrapped.
    int hook = -1;
    for (int s = 30; s < 90 && hook < 0; s++) {
        const uint32_t c0 = slot_code(vt_drv, s - 1), c1 = slot_code(vt_drv, s);
        if (!in_image(c0) || !in_image(c1)) continue;
        const uint32_t a0 = rd32(c0), a1 = rd32(c1);
        if ((a0 >> 16) == 0x8863 && (a1 >> 16) == 0x8863 && rd32(c0 + 4) == 0x4E800020 &&
            rd32(c1 + 4) == 0x4E800020 && (a1 & 0xFFFF) == (a0 & 0xFFFF) + 1)
            hook = s;
    }
    const Layout* found = nullptr;
    for (const Layout& L : kLayouts) {
        if (L.hook_slot != hook) continue;
        if (check(vt_cs, L.tacho) && check(vt_cs, L.speed) && check(vt_cs, L.gear) && check(vt_cs, L.brake) &&
            check(vt_cs, L.throttle) && check(vt_cs, L.accel) && check(vt_cs, L.wheel) && check(vt_cs, L.handbrake) &&
            check(vt_cs, L.boost) && check(vt_cs, L.oil) && check(vt_cs, L.lat_g) && check(vt_cs, L.shift)) {
            found = &L;
            break;
        }
    }
    if (!found) {
        fprintf(stderr, "[telemetry] the car fields don't match a known release: no car data\n");
        return;
    }
    const Layout& L = *found;
    s_ok_vel = check(vt_cs, L.velocity);
    s_ok_fuel = check(vt_cs, L.fuel) && check(vt_cs, L.fuel_cap);
    s_ok_redline = check(vt_cs, L.redline);
    s_vp_driver = vt_drv + 8;
    s_vp_car = vt_car + 8;
    s_vp_status = vt_cs + 8;
    s_hook_opd = slot_opd(vt_drv, hook);
    s_hook_code = rd32(s_hook_opd);
    s_hook_disp = (int16_t)(rd32(s_hook_code) & 0xFFFF);
    ppu_register_function(s_hook_opd, driver_hook);
    s_L = found;

    // The race part
    const uint32_t vt_org = find_vtable("N11GTFramework9Organizer4ImplE");
    const uint32_t vt_rs = find_vtable("N6GTRace16DirectRaceStatusE");
    const uint32_t vt_es = find_vtable("N6GTRace21DirectRaceEntryStatusE");
    const char* race_off = nullptr;
    if (!vt_org || !vt_rs || !vt_es) race_off = "race classes not found";
    if (!race_off) {
        // DirectRaceEntryStatus slot 12's helper: lwz r0,ARR(r3); mulli r4,r4,STRIDE; add r4,r4,r0; addi r4,r4,REC
        const uint32_t h = first_bl(slot_code(vt_es, 12));
        const bool hok = in_image(h);
        const uint32_t w0 = hok ? rd32(h) : 0, w1 = hok ? rd32(h + 4) : 0, w2 = hok ? rd32(h + 8) : 0,
                       w3 = hok ? rd32(h + 12) : 0;
        if ((w0 >> 16) == 0x8003 && (w1 >> 16) == 0x1C84 && w2 == 0x7C840214 && (w3 >> 16) == 0x3884) {
            s_arr = w0 & 0xFFFF;
            s_stride = w1 & 0xFFFF;
            s_rec = w3 & 0xFFFF;
        }
        if (s_arr < 0x100 || s_arr >= 0x1000 || s_stride < 0x400 || s_stride > 0x1000 || s_rec >= 0x100)
            race_off = "entry helper has another shape";
    }
    if (!race_off) {
        const bool ok = check(vt_rs, L.count) && check(vt_es, L.cur) && check(vt_es, L.best) &&
                        check(vt_es, L.last, 2) && check(vt_es, L.total, 2) && check(vt_es, L.finished, 2) &&
                        check(vt_es, L.lap) && check(vt_es, L.lap_override) && check(vt_es, L.order, 2) &&
                        (L.lap_rule != 2 || uses_disp(slot_code(vt_es, L.lap.slot), 0x20, 1)) &&
                        (!L.order_flag || (uses_disp(slot_code(vt_es, 8), L.order_flag, 2) &&
                                           uses_disp(slot_code(vt_es, 8), L.order_alt, 2)));
        if (!ok) race_off = "lap record fields don't match";
    }
    if (!race_off) {
        // Organizer::Impl slot 22 (this = Organizer) and its thunk slot 31 (addi r3,r3,-0x6c; b slot 22); a callee
        // of slot 22 reads the race status object at +0xa6c (>= 4 loads).
        s_org_opd = slot_opd(vt_org, 22);
        s_org_code = in_image(s_org_opd) ? rd32(s_org_opd) : 0;
        s_thk_opd = slot_opd(vt_org, 31);
        s_thk_code = in_image(s_thk_opd) ? rd32(s_thk_opd) : 0;
        const uint32_t t0 = in_image(s_thk_code) ? rd32(s_thk_code) : 0, t1 = t0 ? rd32(s_thk_code + 4) : 0;
        const bool thunk = (t0 >> 16) == 0x3863 && (t1 >> 26) == 18 && (t1 & 3) == 0 &&
                           branch_target(s_thk_code + 4, t1) == s_org_code;
        s_thk_adjust = (int16_t)(t0 & 0xFFFF);
        int most = 0;
        for (int i = 0; in_image(s_org_code) && i < 200; i++) {
            const uint32_t w = rd32(s_org_code + 4 * i);
            if ((w >> 26) == 18 && (w & 3) == 1) {
                const uint32_t t = branch_target(s_org_code + 4 * i, w);
                int c = 0;
                for (int j = 0; in_image(t) && j < 700; j++) {
                    const uint32_t x = rd32(t + 4 * j);
                    if ((x >> 26) == 32 && (x & 0xFFFF) == kOrgRace) c++;
                }
                if (c > most) most = c;
            }
            if (w == 0x4E800020) break;
        }
        s_org_orig = lifted(s_org_code);
        s_thk_orig = thunk ? lifted(s_thk_code) : nullptr;
        if (!thunk || most < 4 || !s_org_orig || !s_thk_orig) race_off = "race update not recognised";
    }
    if (!race_off) {
        s_vp_org = vt_org + 8;
        ppu_register_function(s_org_opd, org_hook);
        ppu_register_function(s_thk_opd, org_thunk_hook);
#ifndef _WIN32
        s_upd_opd = slot_opd(vt_org, 10);                                     // [radar-org]
        s_upd_orig = in_image(s_upd_opd) ? lifted(rd32(s_upd_opd)) : nullptr;
        if (s_upd_orig) ppu_register_function(s_upd_opd, org_update_hook);
#endif
        s_race_ok = true;
    }
    fprintf(stderr, "[telemetry] %s layout: car data can be read (driver getter 0x%08X); laps and position %s%s%s\n",
            L.name, s_hook_code, s_race_ok ? "too" : "not", race_off ? ": " : "", race_off ? race_off : "");
    if (s_race_ok) find_radar();   // [radar] the other cars come from the race's car list
}

// ---------------------------------------------------------------------------------------------------------------
// The UDP output

enum { FMT_OFF = 0, FMT_DIRT = 1, FMT_OUTGAUGE = 2, FMT_GT7 = 3 };

std::atomic<int> s_fmt{FMT_OFF};
std::atomic<unsigned> s_out_gen{0};     // +1 when the format or the address changed
std::mutex s_out_mx;
char s_out_addr[96];                    // GT5_TELEMETRY_ADDR as set
std::atomic<bool> s_sender_started{false};
std::atomic<bool> s_gt7_any{false};     // [gt7] GT5_TELEMETRY_ANY=1: heartbeats from any address are answered

void put32(unsigned char* p, uint32_t v)
{
    p[0] = (unsigned char)v; p[1] = (unsigned char)(v >> 8); p[2] = (unsigned char)(v >> 16); p[3] = (unsigned char)(v >> 24);
}
void putf(unsigned char* p, float f)
{
    uint32_t u;
    memcpy(&u, &f, 4);
    put32(p, u);
}

// [bounce] (Sgt. Bilko, Discord 19 Dec 2026: an HF8 pad gets everything but the suspension.) GT5 keeps no plain
// number for how far a spring is pressed, but it has the body's own speed up and down: what is left of it without
// the slow part (hills, the grade of the road: two 0.1 s high-passes) is the body moving on its springs over bumps and
// kerbs. Its speed in mm/s and, added up and let back to the middle, its travel in mm; one number for all four wheels.
struct BodyBounce {
    double t = 0.0;                 // the state's time, 0 = none yet
    float up = 0.0f, once = 0.0f, fast = 0.0f;   // m/s: as read, after the first high-pass, after both
    float travel = 0.0f;            // m
};
void body_bounce(BodyBounce& b, const Gt5CarState& st, float* travel_mm, float* speed_mms)
{
    const float up = (st.valid & GT5T_VELOCITY) ? st.vel[1] : 0.0f;
    const double gap = st.host_time - b.t;
    if (b.t == 0.0 || gap <= 0.0 || gap > 0.2 || !(st.valid & GT5T_VELOCITY) || fabsf(up - b.up) > 8.0f) {
        b.once = b.fast = b.travel = 0.0f;   // the first one, a pause, or the car was put somewhere else
    } else {
        const float dt = (float)gap, keep = 0.1f / (0.1f + dt);
        const float once = keep * (b.once + up - b.up);
        b.fast = keep * (b.fast + once - b.once);
        b.once = once;
        b.travel = (b.travel + b.fast * dt) * (0.25f / (0.25f + dt));
    }
    b.t = st.host_time;
    b.up = up;
    *speed_mms = fminf(fmaxf(b.fast * 1000.0f, -3000.0f), 3000.0f);
    *travel_mm = fminf(fmaxf(b.travel * 1000.0f, -150.0f), 150.0f);
}

// The DiRT Rally / DiRT Rally 2.0 "extradata 3" packet: 66 floats. What the game doesn't give stays zero (the
// car's place on the track and which way it points, tyres). Suspension travel and speed (17..20, 21..24): the
// estimate above. [wheels] The wheels' speeds (25..28: rear
// left, rear right, front left, front right, m/s) once read_wheels has checked them against the car's speed on a
// straight; zero before. As speeds, like f[7].
int build_dirt(const Gt5CarState& st, double session_s, int top_gear, BodyBounce& bounce, unsigned char* out)
{
    float f[66];
    memset(f, 0, sizeof f);
    f[0] = (float)session_s;
    f[1] = (st.valid & GT5T_LAP) ? (float)st.lap_time_ms / 1000.0f : 0.0f;
    f[2] = st.lap_distance_m;
    f[3] = st.total_distance_m;
    f[7] = st.speed_ms;
    if (st.valid & GT5T_VELOCITY) { f[8] = st.vel[0]; f[9] = st.vel[1]; f[10] = st.vel[2]; }
    f[11] = 1.0f;                           // "right" and "forward": a level car pointing along z, so that a
    f[16] = 1.0f;                           // program that divides by their length has something
    body_bounce(bounce, st, &f[17], &f[21]);   // [bounce]
    f[18] = f[19] = f[20] = f[17];
    f[22] = f[23] = f[24] = f[21];
    if (st.valid & GT5T_WHEELS) {   // [wheels]
        f[25] = fabsf(st.wheel_ms[2]); f[26] = fabsf(st.wheel_ms[3]);
        f[27] = fabsf(st.wheel_ms[0]); f[28] = fabsf(st.wheel_ms[1]);
    }
    f[29] = st.throttle;
    f[30] = st.steer;
    f[31] = st.brake;
    f[33] = st.gear == 0 ? -1.0f : (float)st.gear;   // reverse is -1 there, forward gears 1..
    f[34] = st.lat_g;
    f[35] = st.lon_g;
    f[36] = (st.valid & GT5T_LAP) && st.lap > 0 ? (float)(st.lap - 1) : 0.0f;
    f[37] = st.rpm / 10.0f;
    f[38] = 1.0f;
    f[39] = (st.valid & GT5T_POSITION) ? (float)st.position : 0.0f;
    if (st.valid & GT5T_FUEL) { f[45] = st.fuel; f[46] = st.fuel_capacity; }
    f[59] = f[36];
    f[60] = (st.valid & GT5T_LAPS_TOTAL) ? (float)st.laps_total : 0.0f;
    f[62] = (st.valid & GT5T_LAP) ? (float)st.last_lap_ms / 1000.0f : 0.0f;
    f[63] = (st.valid & GT5T_REDLINE) ? st.rpm_redline / 10.0f : 0.0f;
    // [haptics-gate] f[64] is unused by this port's DiRT builder. Bit 8 is the haptics permission:
    // real race, a player's car is being driven, not paused and not a replay. The other bits say why not.
    // 1 replay, 2 paused, 4 autopilot drives the player's car, 16 race state unknown; 8 = manual drive active.
    // 32 = a pad or key was used in the last 3 s. A course-preview/attract demo also runs the race engine and
    // its car accelerates without any player input; without this bit it looks exactly like an active drive.
    // 64 = the bridge may produce haptics: manual active race (8) AND real recent input (32).
    // Older telemetry builds leave f[64] zero, so the bridge treats them as inactive (fail safe).
    int gate = 0;
    const int replay = rsx_replay_on();
    const int pause = cellPad_race_pause_state();
    const unsigned long long padnow = cellPad_now_ms(), act = cellPad_last_activity_ms();
    const int recent_input = act && padnow >= act && padnow - act <= 3000;
    if (replay == 1) gate |= 1;
    if (pause == 1) gate |= 2;
    if (pause < 0) gate |= 16;
    if (gt5_autopilot_state() == 2) gate |= 4;
    if (pause == 0 && replay != 1 && !(gate & 4)) gate |= 8;
    if (recent_input) gate |= 32;
    if ((gate & 8) && recent_input) gate |= 64;
    f[64] = (float)gate;
    f[65] = (float)top_gear;
    for (int i = 0; i < 66; i++) putf(out + 4 * i, f[i]);
    return 264;
}

// Live for Speed's OutGauge packet, 92 bytes.
int build_outgauge(const Gt5CarState& st, double session_s, unsigned char* out)
{
    enum { OG_KM = 16384, OG_BAR = 32768, DL_SHIFT = 1, DL_HANDBRAKE = 4 };
    memset(out, 0, 92);
    put32(out + 0, (uint32_t)(session_s * 1000.0));
    memcpy(out + 4, "GT5", 4);
    out[8] = (unsigned char)((OG_KM | OG_BAR) & 0xFF);
    out[9] = (unsigned char)((OG_KM | OG_BAR) >> 8);
    out[10] = (unsigned char)(st.gear == 0 ? 0 : st.gear + 1);   // there: 0 reverse, 1 neutral, 2 first
    putf(out + 12, st.speed_ms);
    putf(out + 16, st.rpm);
    putf(out + 20, st.boost);
    putf(out + 28, (st.valid & GT5T_FUEL) && st.fuel_capacity > 0.0f ? st.fuel / st.fuel_capacity : 0.0f);
    putf(out + 32, st.oil_pressure);
    uint32_t lights = 0;
    if (st.shift_light) lights |= DL_SHIFT;
    if (st.handbrake > 0.5f) lights |= DL_HANDBRAKE;
    put32(out + 40, DL_SHIFT | DL_HANDBRAKE);
    put32(out + 44, lights);
    putf(out + 48, st.throttle);
    putf(out + 52, st.brake);
    char d1[17] = "", d2[17] = "";
    if (st.valid & GT5T_LAP) {
        const uint32_t t = st.lap_time_ms;
        snprintf(d1, sizeof d1, "L%d %u:%02u.%03u", st.lap, t / 60000u, (t / 1000u) % 60u, t % 1000u);
    }
    if (st.valid & GT5T_POSITION) snprintf(d2, sizeof d2, "P%d/%d", st.position, st.cars);
    memcpy(out + 60, d1, 16);
    memcpy(out + 76, d2, 16);
    return 92;
}

// [gt7] The car in Gran Turismo 7's terms (gt5_gt7.h): what GT5 doesn't have stays zero there.
gt7::Car gt7_car(const Gt5CarState& st)
{
    gt7::Car c;
    memset(&c, 0, sizeof c);
    if (st.valid & GT5T_VELOCITY) { c.vel[0] = st.vel[0]; c.vel[1] = st.vel[1]; c.vel[2] = st.vel[2]; }
    c.rpm = st.rpm; c.speed_ms = st.speed_ms; c.boost = st.boost; c.oil_pressure = st.oil_pressure;
    c.fuel_pct = (st.valid & GT5T_FUEL) && st.fuel_capacity > 0.0f ? 100.0f * st.fuel / st.fuel_capacity : 100.0f;
    const bool lap = (st.valid & GT5T_LAP) != 0;
    c.lap = lap ? st.lap : 0;
    c.laps_total = (st.valid & GT5T_LAPS_TOTAL) ? st.laps_total : 0;
    c.best_ms = lap && st.best_lap_ms ? (int)st.best_lap_ms : -1;
    c.last_ms = lap && st.last_lap_ms ? (int)st.last_lap_ms : -1;
    c.alert_rpm = (st.valid & GT5T_REDLINE) && st.rpm_redline > 0.0f && st.rpm_redline < 32767.0f ? (int)st.rpm_redline : 0;
    c.gear = st.gear;
    c.throttle = st.throttle; c.accel = st.accel; c.brake = st.brake;
    c.shift_light = st.shift_light != 0;
    c.handbrake = st.handbrake > 0.5f;
    return c;
}

// [gt7] The programs that sent a heartbeat: their address, the packet they asked for, when.
struct Gt7Client { in_addr ip; int beat; double last; bool said; };

// "address" or "address:port" (IPv4). Returns false when it can't be read.
bool parse_addr(const char* text, int default_port, sockaddr_in* out, char* shown, size_t shown_cap)
{
    char host[96];
    snprintf(host, sizeof host, "%s", text && text[0] ? text : "127.0.0.1");
    int port = default_port;
    char* colon = strrchr(host, ':');
    if (colon) {
        *colon = 0;
        port = atoi(colon + 1);
        if (port < 1 || port > 65535) return false;
    }
    if (!host[0]) snprintf(host, sizeof host, "127.0.0.1");
    memset(out, 0, sizeof *out);
    out->sin_family = AF_INET;
    out->sin_port = htons((unsigned short)port);
    if (inet_pton(AF_INET, host, &out->sin_addr) != 1) return false;
    snprintf(shown, shown_cap, "%s:%d", host, port);
    return true;
}

void sender()
{
    tm_socket s = TM_BAD;
    sockaddr_in to;
    memset(&to, 0, sizeof to);
    unsigned gen = ~0u;
    int fmt = FMT_OFF;
    uint32_t last_seq = 0;
    double session_start = 0.0, last_sent = 0.0;
    int top_gear = 0;
    bool said_first = false, said_fail = false;
    char to_shown[112] = "";
    Gt7Client gt7c[4];                  // [gt7]
    int gt7n = 0;
    uint32_t gt7_id = 0, gt7_seed = 0x9E3779B9u;
    for (;;) {
        const unsigned g = s_out_gen.load();
        if (g != gen) {
            gen = g;
            fmt = s_fmt.load();
            if (s != TM_BAD) { tm_close(s); s = TM_BAD; }
            said_first = said_fail = false;
            gt7n = 0;
            if (fmt != FMT_OFF) {
                char addr[96], shown[112] = "";
                {
                    std::lock_guard<std::mutex> lk(s_out_mx);
                    snprintf(addr, sizeof addr, "%s", s_out_addr);
                }
#ifdef _WIN32
                static bool started;
                if (!started) {
                    WSADATA w;
                    started = WSAStartup(MAKEWORD(2, 2), &w) == 0;
                }
#endif
                if (!parse_addr(addr, fmt == FMT_DIRT ? 20777 : fmt == FMT_GT7 ? 33739 : 4444, &to, shown, sizeof shown)) {
                    fprintf(stderr, "[telemetry] GT5_TELEMETRY_ADDR=%s isn't an address like 192.168.1.20 or"
                                    " 192.168.1.20:20777: nothing is sent\n", addr);
                } else if (fmt == FMT_GT7) {   // [gt7] listen for the heartbeats of GT7 programs
                    s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
                    if (s != TM_BAD && bind(s, (const sockaddr*)&to, sizeof to) != 0) {
                        tm_close(s);
                        s = TM_BAD;
                        fprintf(stderr, "[telemetry] can't listen on %s for GT7 programs (is another program"
                                        " using it?): nothing is sent\n", shown);
                    } else if (s == TM_BAD) {
                        fprintf(stderr, "[telemetry] no UDP socket: nothing is sent\n");
                    } else {
#ifdef _WIN32
                        u_long nb = 1;
                        ioctlsocket(s, FIONBIO, &nb);
#else
                        fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK);
#endif
                        fprintf(stderr, "[telemetry] waiting on %s for programs made for GT7: the car's data goes to"
                                        " each one that asks (Gran Turismo 7 format) while you drive\n", shown);
                    }
                } else {
                    s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
                    if (s == TM_BAD) {
                        fprintf(stderr, "[telemetry] no UDP socket: nothing is sent\n");
                    } else {
                        int yes = 1;
                        setsockopt(s, SOL_SOCKET, SO_BROADCAST, (const char*)&yes, sizeof yes);
                        snprintf(to_shown, sizeof to_shown, "%s", shown);
                        fprintf(stderr, "[telemetry] the car's data goes to %s (%s format) while you drive\n", shown,
                                fmt == FMT_DIRT ? "DiRT Rally" : "OutGauge");
                    }
                }
            }
        }
        if (s == TM_BAD) {
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
            continue;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(4));
        if (fmt == FMT_GT7) {   // [gt7] heartbeats: one byte, which packet the program wants
            unsigned char hb[64];
            sockaddr_in from;
            for (int k = 0; k < 16; k++) {
                socklen_t fl = sizeof from;
                const int got = (int)recvfrom(s, (char*)hb, sizeof hb, 0, (sockaddr*)&from, &fl);
                if (got < 1) break;
                if (!s_gt7_any.load(std::memory_order_relaxed) && !gt7::home_sender(ntohl(from.sin_addr.s_addr))) {
                    static bool said_refused;   // once a session: a heartbeat from outside the player's own networks
                    if (!said_refused) {
                        said_refused = true;
                        char ip[32];
                        inet_ntop(AF_INET, &from.sin_addr, ip, sizeof ip);
                        fprintf(stderr, "[telemetry] a GT7 program at %s asked for the car's data and was not answered:"
                                        " only programs on your own networks are (addresses 10.x, 172.16-31.x, 192.168.x,"
                                        " 169.254.x, 127.x, 100.64-127.x); GT5_TELEMETRY_ANY=1 answers any address\n", ip);
                    }
                    continue;
                }
                const double t = now_seconds();
                int i = 0;
                while (i < gt7n && gt7c[i].ip.s_addr != from.sin_addr.s_addr) i++;
                if (i == gt7n) {
                    if (gt7n < 4) gt7n++;
                    else { i = 0; for (int j = 1; j < 4; j++) if (gt7c[j].last < gt7c[i].last) i = j; }
                    gt7c[i].said = false;
                }
                gt7c[i].ip = from.sin_addr;
                gt7c[i].beat = hb[0];
                gt7c[i].last = t;
                static unsigned said_n;   // rev2: at most 32 such lines: heartbeats from ever new addresses (listening
                                          // on 0.0.0.0, or forged) would otherwise grow the log without end
                if (!gt7c[i].said && said_n < 32) {
                    gt7c[i].said = true;
                    said_n++;
                    char ip[32];
                    inet_ntop(AF_INET, &from.sin_addr, ip, sizeof ip);
                    fprintf(stderr, "[telemetry] a GT7 program at %s asked for the car's data (%d-byte packets)\n", ip,
                            gt7::size_for(hb[0]));
                }
            }
        }
        static BodyBounce bounce;   // [bounce] this thread's only
        Gt5CarState st;
        if (!gt5_car_state_read(&st)) {
            if (last_seq && now_seconds() - last_sent > 5.0) { last_seq = 0; top_gear = 0; }   // the next drive starts at 0
            continue;
        }
        if (st.seq == last_seq) continue;
        const double now = now_seconds();
        if (now - last_sent < 0.008) continue;          // 125 a second at most, however often the game updates
        if (!last_seq) session_start = now;
        last_seq = st.seq;
        last_sent = now;
        if (st.gear > top_gear) top_gear = st.gear;
        unsigned char pkt[gt7::SIZE_T];
        bool sent = fmt != FMT_GT7;
        if (fmt == FMT_GT7) {   // [gt7] to each program whose last heartbeat is less than 30 s old, port 33740
            const gt7::Car car = gt7_car(st);
            gt7_id++;
            for (int i = 0; i < gt7n; i++) {
                if (now - gt7c[i].last > 30.0) continue;
                gt7_seed ^= gt7_seed << 13; gt7_seed ^= gt7_seed >> 17; gt7_seed ^= gt7_seed << 5;
                const int n = gt7::build(car, gt7::size_for(gt7c[i].beat), gt7_id, gt7_seed, pkt);
                sockaddr_in dst;
                memset(&dst, 0, sizeof dst);
                dst.sin_family = AF_INET;
                dst.sin_addr = gt7c[i].ip;
                dst.sin_port = htons(33740);
                sendto(s, (const char*)pkt, n, 0, (const sockaddr*)&dst, sizeof dst);
                sent = true;
            }
        } else {
            const int n = fmt == FMT_DIRT ? build_dirt(st, now - session_start, top_gear, bounce, pkt)
                                          : build_outgauge(st, now - session_start, pkt);
            // #94: the send's result was not looked at, so "the first packet went out" was said even when Windows
            // turned the packet down (a firewall, an address on no network here): one line with the error instead.
            const int out = (int)sendto(s, (const char*)pkt, n, 0, (const sockaddr*)&to, sizeof to);
            if (out != n) {
                if (!said_fail) {
                    said_fail = true;
                    fprintf(stderr, "[telemetry] a packet to %s did not go out (error %d): check the address and that"
                                    " nothing blocks it; trying on\n", to_shown, out < 0 ? tm_error() : 0);
                }
                continue;
            }
        }
        if (!said_first && sent) {
            said_first = true;
            fprintf(stderr, "[telemetry] the first packet went out: %.0f rpm, %.0f km/h, gear %d%s\n", st.rpm,
                    st.speed_ms * 3.6f, st.gear, (st.valid & GT5T_LAP) ? ", with lap times" : ", no lap times");
        }
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Settings

void refresh()
{
    char b[96];
    gt5_setting_str("GT5_TELEMETRY", b, sizeof b);
    int fmt = FMT_OFF;
    if (!strcmp(b, "dirt") || !strcmp(b, "1")) fmt = FMT_DIRT;
    else if (!strcmp(b, "outgauge")) fmt = FMT_OUTGAUGE;
    else if (!strcmp(b, "gt7")) fmt = FMT_GT7;   // [gt7]
    else if (b[0] && strcmp(b, "0")) {
        static bool said;
        if (!said) {
            said = true;
            fprintf(stderr, "[telemetry] GT5_TELEMETRY=%s isn't dirt, outgauge or gt7: nothing is sent\n", b);
        }
    }
    gt5_setting_str("GT5_TELEMETRY_ADDR", b, sizeof b);
    s_gt7_any.store(gt5_setting_bool("GT5_TELEMETRY_ANY", 0) != 0);   // [gt7] the sender reads it at each heartbeat
    const bool hud = gt5_setting_bool("GT5_HUD_INPUTS", 0) != 0 || gt5_setting_bool("GT5_HUD_DELTA", 0) != 0 ||
                     gt5_setting_bool("GT5_HUD_SECTORS", 0) != 0 || gt5_setting_bool("GT5_HUD_FUEL", 0) != 0;   // [hudlay]
    // [radar] the radar needs the player's car (and the race's car list, which comes with it)
    const bool radar = gt5_setting_bool("GT5_HUD_RADAR", 0) != 0;
    const bool spot = gt5_spotter_wanted() != 0;   // [spotter] says car left / right from the same data
    const bool drift = gt5_setting_bool("GT5_HUD_DRIFT", 0) != 0;   // [drift] the drift display: the car's heading from it
#ifdef _WIN32
    const bool rig = gt5_rig_wanted() != 0;   // [rig] the test rig steers by the cars around (the menu draws nothing for it)
#else
    const bool rig = false;
#endif
    if (radar && !s_radar_ok) {
        static bool said;
        if (!said) {
            said = true;
            fprintf(stderr, "[radar] GT5_HUD_RADAR is set, but the cars' positions can't be read in this executable:"
                            " no radar\n");
        }
    }
    s_radar_want.store((radar || rig || spot || drift) && s_radar_ok);
    // [/radar]
    // [lapfile] the lap file needs the race data (Asia 2.01 has none: one line says so)
    const bool lapf = gt5_setting_bool("GT5_LAP_POST", 0) != 0;
    if (lapf && !s_race_ok) {
        static bool said;
        if (!said) {
            said = true;
            fprintf(stderr, "[laps] GT5_LAP_POST is set, but lap times can't be read in this executable: no lap file\n");
        }
    }
    s_lapf_want.store(lapf && s_race_ok);
    bool trig = false;
#ifdef _WIN32
    {   // [dstrig] only Windows reads a DualSense itself
        char v[16];
        gt5_setting_str("PAD_DS_TRIGGERS", v, sizeof v);
        trig = v[0] && strcmp(v, "0") != 0 && _stricmp(v, "off") != 0;
    }
#endif
    s_trig_want.store(trig);
    s_wheels_want.store(fmt == FMT_DIRT);   // [wheels]
    const bool want = trig || fmt != FMT_OFF || hud || ((radar || spot || drift) && s_radar_ok) || gt5_discord_wanted() != 0 ||   // [radar] [spotter] [drift]
                      gt5_music_wanted() != 0
                      || (lapf && s_race_ok)          // [lapfile]
#ifdef _WIN32
                      || gt5_governor_wanted() != 0   // [gov]
                      || gt5_bspeclight_wanted() != 0   // [bspec-light]
                      || rig                          // [rig]
#endif
                      ;
    if (want && !gt5_telemetry_found()) {
        static bool said;
        if (!said) {
            said = true;
            fprintf(stderr, "[telemetry] the car's data can't be read in this executable: no data for other"
                            " programs, no pedal display, no lap time difference, no race-finish music\n");
        }
        s_want.store(false);
        return;
    }
    if (want && !s_wrapped) {
        // From here on the descriptors stay pointed at the wrappers (as gt5_cockpit.cpp does): with everything
        // off again they only do what the game's own code did.
        wr32(s_hook_opd, s_hook_opd);
        if (s_race_ok) {
            wr32(s_org_opd, s_org_opd);
            wr32(s_thk_opd, s_thk_opd);
#ifdef _WIN32
            gt5_ticks_wrap_for_telemetry();                // [radar-org] its Organizer update hands us the Organizer
#else
            if (s_upd_orig) wr32(s_upd_opd, s_upd_opd);
#endif
        }
        s_wrapped = true;
        fprintf(stderr, "[telemetry] reading the car's data from now on\n");
    }
    s_want.store(want);
    bool changed;
    {
        std::lock_guard<std::mutex> lk(s_out_mx);
        changed = fmt != s_fmt.load() || strcmp(b, s_out_addr) != 0;
        snprintf(s_out_addr, sizeof s_out_addr, "%s", b);
        s_fmt.store(fmt);
    }
    if (changed) s_out_gen.fetch_add(1);
    if (fmt != FMT_OFF && !s_sender_started.exchange(true)) std::thread(sender).detach();
}

void setting_changed(const char*, const char*, const char*, void*) { refresh(); }

}  // namespace

// [radar-org] gt5_ticks.cpp's wrap of the Organizer's per-vblank update: the Organizer it runs on.
extern "C" void gt5_telemetry_org_seen(uint32_t self) { note_org(self); }

extern "C" void gt5_telemetry_start(void)
{
    find_all();
    refresh();
    gt5_settings_on_change("GT5_TELEMETRY", setting_changed, nullptr);
    gt5_settings_on_change("GT5_TELEMETRY_ADDR", setting_changed, nullptr);
    gt5_settings_on_change("GT5_TELEMETRY_ANY", setting_changed, nullptr);   // [gt7]
    gt5_settings_on_change("GT5_HUD_INPUTS", setting_changed, nullptr);
    gt5_settings_on_change("GT5_HUD_DELTA", setting_changed, nullptr);
    gt5_settings_on_change("GT5_HUD_SECTORS", setting_changed, nullptr);   // [hudlay]
    gt5_settings_on_change("GT5_HUD_FUEL", setting_changed, nullptr);
    gt5_settings_on_change("GT5_LAP_POST", setting_changed, nullptr);   // [lapfile]
    gt5_settings_on_change("GT5_HUD_RADAR", setting_changed, nullptr);   // [radar]
    gt5_settings_on_change("GT5_HUD_DRIFT", setting_changed, nullptr);   // [drift] (menu/gt5_drift_ui.cpp)
    gt5_settings_on_change("GT5_AUTO_DETAIL", setting_changed, nullptr); // [gov] (refresh asks only on Windows)
    gt5_settings_on_change("GT5_BSPEC_LIGHT", setting_changed, nullptr); // [bspec-light] (the same)
    gt5_settings_on_change("GT5_HEAVY_TRACKS", setting_changed, nullptr); // [heavy] (the same: from F1 in a race)
    gt5_spotter_start();                                                  // [spotter] (its changes call refresh)
}

// [spotter] gt5_spotter.cpp switched: whether the radar's data is read follows.
extern "C" void gt5_telemetry_refresh_wants(void) { refresh(); }

extern "C" int gt5_telemetry_found(void) { return s_L ? 1 : 0; }

// ---- [radar] ----------------------------------------------------------------------------------------------------
extern "C" int gt5_radar_found(void) { return s_radar_ok ? 1 : 0; }

extern "C" int gt5_radar_read(Gt5Radar* out, float range_m)
{
    if (!s_radar_want.load(std::memory_order_relaxed)) return 0;
    std::lock_guard<std::mutex> lk(s_mx);
    if (s_radar_dead || s_rad.time <= 0.0 || now_seconds() - s_rad.time > kStaleSeconds) return 0;
    out->count = 0;
    out->others = s_rad.n;
    out->host_time = s_rad.time;
    for (int i = 0; i < s_rad.n; i++) {        // nearest first: into a short sorted list
        const Gt5RadarCar& c = s_rad.car[i];
        if (!(c.dist <= range_m)) continue;
        int j = out->count;
        if (j == GT5_RADAR_MAX) {
            if (c.dist >= out->car[j - 1].dist) continue;
            j--;                               // the farthest one makes room
        } else {
            out->count++;
        }
        while (j > 0 && out->car[j - 1].dist > c.dist) { out->car[j] = out->car[j - 1]; j--; }
        out->car[j] = c;
    }
    return 1;
}

// [rig-world] The last radar update in world terms (see gt5_telemetry.h).
extern "C" int gt5_radar_world(Gt5RadarWorld* out)
{
    if (!s_radar_want.load(std::memory_order_relaxed)) return 0;
    std::lock_guard<std::mutex> lk(s_mx);
    if (s_radar_dead || s_rad.time <= 0.0) return 0;
    *out = s_rad.world;
    return 1;
}
// ---- [/radar] ---------------------------------------------------------------------------------------------------

// [finish5] The player's lap record as last found (gt5_music.cpp watches it on a race's final lap): up to n of its
// words as the game keeps them (big-endian values, read now), never past its race entry; *clock_word = the index of
// the lap clock's word. 0 = none yet.
extern "C" int gt5_lap_record_words(uint32_t* out, int n, int* clock_word)
{
    const uint32_t lr = s_lr_now.load(std::memory_order_relaxed);
    if (!lr || !s_L || n <= 0 || !plausible(lr)) return 0;
    if (s_stride > s_rec && (int)((s_stride - s_rec) / 4) < n) n = (int)((s_stride - s_rec) / 4);
    if (!plausible(lr + 4u * (uint32_t)n)) return 0;
    for (int i = 0; i < n; i++) out[i] = rd32(lr + 4u * (uint32_t)i);
    if (clock_word) *clock_word = s_L->cur.disp / 4;
    return n;
}

extern "C" int gt5_car_state_fresh(void)
{
    if (!s_want.load(std::memory_order_relaxed)) return 0;
    const int64_t at = s_pub_ms.load(std::memory_order_relaxed);
    return at >= 0 && now_ms() - at < (int64_t)(kStaleSeconds * 1000.0) ? 1 : 0;
}

extern "C" void gt5_telemetry_steer_hint(float right)
{
    s_hint.store(right, std::memory_order_relaxed);
    s_hint_ms.store(now_ms(), std::memory_order_relaxed);
}

extern "C" int gt5_car_state_read(Gt5CarState* out)
{
    std::lock_guard<std::mutex> lk(s_mx);
    if (s_debug) {
        static double said;
        const double now = now_seconds();
        if (now - said > 5.0) {
            said = now;
            fprintf(stderr, "[telemetry] turned down: pointer %u, class %u, range %u, rpm %u; good updates in a row %d\n",
                    s_reject[R_PTR], s_reject[R_VPTR], s_reject[R_RANGE], s_reject[R_RPM], s_good_run);
        }
    }
    if (!s_want.load(std::memory_order_relaxed) || !s_have_pub || now_seconds() - s_pub.host_time > kStaleSeconds) return 0;
    *out = s_pub;
    return 1;
}
