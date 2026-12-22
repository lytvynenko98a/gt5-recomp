#!/usr/bin/env python3
"""GT5 Recomp -> Bluetooth DualSense telemetry haptics bridge (experimental).

Reads the DiRT Rally-format telemetry already produced by GT5 Recomp and streams
stereo haptic audio to a DualSense over Bluetooth HID report 0x32.

This is deliberately a separate process from the game.  It never writes to the
game's installation directory.  For the test copy only:
    GT5_TELEMETRY=dirt
    GT5_TELEMETRY_ADDR=127.0.0.1:20777
    PAD_RUMBLE_STRENGTH=0
    PAD_RUMBLE_BOTH=

The Bluetooth report/counter/CRC layout follows the public work of
egormanga/SAxense (MPL-2.0) and awalol/dualsense-bt-haptics; the packet layout
used here is the one documented in HorizonHaptics' dualsense/bt_haptics.py.
No code from those projects is bundled here.

The port-side companion patch in GT5/src/gt5_telemetry.cpp adds a fail-safe
driving gate in the unused DiRT field f[64] (bits: replay, pause, autopilot,
race active, recent real input, ready).  Telemetry without that field reads as
inactive, so this bridge stays silent rather than guessing from the car values.
"""

from __future__ import annotations

import argparse
import ctypes
import math
import signal
import socket
import struct
import sys
import time
from dataclasses import dataclass

try:
    import hid
except ImportError:  # --selftest does not need a controller or hidapi
    hid = None


SAMPLE_RATE = 3000
FRAMES = 32
TICK_S = FRAMES / SAMPLE_RATE
REPORT_SIZE = 142
UDP_PORT = 20777
PACKET_SIZE = 264
DUALSENSE_IDS = (0x0CE6, 0x0DF2)
QUIET_REPORTS = 4


# ---------------------------------------------------------------------------
# Bluetooth haptics transport (report 0x32)

_CRC_TABLE = []
for _i in range(256):
    _c = _i
    for _ in range(8):
        _c = (_c >> 1) ^ (0xEDB88320 if _c & 1 else 0)
    _CRC_TABLE.append(_c)
_CRC_INIT = (~0xEADA2D49) & 0xFFFFFFFF


def haptics_crc32(body: bytes) -> int:
    crc = _CRC_INIT
    for b in body:
        crc = _CRC_TABLE[(crc ^ b) & 0xFF] ^ (crc >> 8)
    return (~crc) & 0xFFFFFFFF


def build_haptics_report(counter: int, pcm64: bytes) -> bytes:
    """One 142-byte BT haptics report with 32 interleaved stereo s8 frames."""
    if len(pcm64) != FRAMES * 2:
        raise ValueError("pcm64 must be 64 bytes")
    body = bytearray(REPORT_SIZE - 4)
    body[0] = 0x32
    # control packet 0x11: sized, ???/enable bytes used by the known SAxense layout
    body[2:11] = bytes((0x91, 0x07, 0xFE, 0x00, 0x00, 0x00, 0x00, 0xFF, counter & 0xFF))
    # PCM packet 0x12: 0x40 bytes follow
    body[11] = 0x92
    body[12] = 0x40
    body[13:77] = pcm64
    return bytes(body) + haptics_crc32(body).to_bytes(4, "little")


def pcm_from_stereo(left, right) -> bytes:
    """float stereo arrays in [-1, 1] -> interleaved signed 8-bit PCM."""
    out = bytearray(FRAMES * 2)
    for i in range(FRAMES):
        out[2 * i] = max(-128, min(127, int(round(left[i] * 127.0)))) & 0xFF
        out[2 * i + 1] = max(-128, min(127, int(round(right[i] * 127.0)))) & 0xFF
    return bytes(out)


class DualSenseOutput:
    """Opens the DualSense HID interface on demand and writes 0x32 reports."""

    def __init__(self, dry_run=False, verbose=True):
        self.dry_run = dry_run
        self.verbose = verbose
        self.dev = None
        self.path = None
        self.next_scan = 0.0
        self.said_waiting = False
        self.errors = 0

    def _say(self, s):
        if self.verbose:
            print(s, flush=True)

    def ensure(self, now):
        if self.dry_run or self.dev is not None:
            return self.dev is not None or self.dry_run
        if hid is None:
            return False
        if now < self.next_scan:
            return False
        self.next_scan = now + 1.0
        try:
            devices = hid.enumerate()
        except Exception as e:  # hidapi can transiently fail while a pad reconnects
            self._say(f"[hid] enumerate failed: {e!r}")
            return False
        candidates = [d for d in devices if d.get("vendor_id") == 0x054C and d.get("product_id") in DUALSENSE_IDS]
        if not candidates:
            if not self.said_waiting:
                self._say("[hid] waiting for a DualSense (Bluetooth or USB) to be connected and awake...")
                self.said_waiting = True
            return False
        for d in candidates:
            dev = hid.device()
            try:
                dev.open_path(d["path"])
                self.dev = dev
                self.path = d["path"]
                self.said_waiting = False
                self.errors = 0
                self._say(f"[hid] opened DualSense pid=0x{d['product_id']:04x} path={d['path']!r}")
                return True
            except Exception as e:
                try:
                    dev.close()
                except Exception:
                    pass
                self._say(f"[hid] could not open {d.get('path')!r}: {e!r}")
        return False

    def write(self, report: bytes) -> bool:
        if self.dry_run:
            return True
        if self.dev is None:
            return False
        try:
            n = self.dev.write(list(report))
            if n is not None and n < 0:
                raise OSError("hid write returned -1")
            return True
        except Exception as e:
            self.errors += 1
            if self.errors <= 3 or self.errors % 100 == 0:
                self._say(f"[hid] write failed: {e!r}")
            self.close(send_silence=False)
            self.next_scan = 0.0
            return False

    def close(self, send_silence=False):
        if self.dev is not None and send_silence and not self.dry_run:
            try:
                zero = build_haptics_report(0, bytes(FRAMES * 2))
                for k in range(QUIET_REPORTS):
                    self.dev.write(list(build_haptics_report(k, bytes(FRAMES * 2))))
            except Exception:
                pass
        if self.dev is not None:
            try:
                self.dev.close()
            except Exception:
                pass
        self.dev = None
        self.path = None


# ---------------------------------------------------------------------------
# Telemetry from GT5 (DiRT Rally "extradata 3", 66 little-endian floats)

@dataclass
class Telemetry:
    session_s: float
    speed: float          # m/s
    throttle: float       # 0..1
    brake: float          # 0..1
    steer: float          # -1..1
    lat_g: float
    lon_g: float
    bounce_mm_s: float    # common high-passed body vertical speed estimate
    bounce_mm: float      # common body travel estimate
    rpm: float
    gear: int
    wheels: tuple         # FL, FR, RL, RR wheel speeds (m/s, abs), zeros if not valid
    wheel_data: bool
    drive_flags: int      # GT5 test48 telemetry extension f[64]; bit 8 = active manual race drive
    raw: tuple


def parse_telemetry(data: bytes) -> Telemetry | None:
    if len(data) != PACKET_SIZE:
        return None
    f = struct.unpack("<66f", data)
    # reject non-finite packets; individually zero fields from the game are fine
    if not all(math.isfinite(x) for x in f):
        return None
    speed = max(0.0, min(150.0, float(f[7])))
    wheels = (abs(float(f[25])), abs(float(f[26])), abs(float(f[27])), abs(float(f[28])))
    wheel_data = speed > 3.0 and all(w > 0.05 for w in wheels)
    gear = 0
    try:
        gear = int(round(f[33]))
    except Exception:
        pass
    return Telemetry(
        session_s=float(f[0]), speed=speed,
        throttle=max(0.0, min(1.0, float(f[29]))),
        brake=max(0.0, min(1.0, float(f[31]))),
        steer=max(-1.5, min(1.5, float(f[30]))),
        lat_g=max(-10.0, min(10.0, float(f[34]))),
        lon_g=max(-10.0, min(10.0, float(f[35]))),
        bounce_mm_s=max(-3000.0, min(3000.0, float(f[21]))),
        bounce_mm=max(-150.0, min(150.0, float(f[17]))),
        rpm=max(0.0, min(30000.0, float(f[37]) * 10.0)),
        gear=gear, wheels=wheels, wheel_data=wheel_data,
        drive_flags=int(round(float(f[64]))),
        raw=f,
    )


def drive_state_text(flags: int) -> str:
    """Human-readable explanation of the port's f[64] haptics gate."""
    if flags == 0:
        return "no driving-gate field in telemetry (old build?)"
    why = []
    if flags & 1:
        why.append("replay")
    if flags & 2:
        why.append("race paused")
    if flags & 4:
        why.append("autopilot driving the player's car")
    if flags & 16:
        why.append("not in a driven race / state unknown")
    if why:
        return ", ".join(why) if why else f"inactive (flags 0x{flags:x})"
    if flags & 64 and flags & 8 and flags & 32:
        return "manual driving in an active race with recent player input"
    if flags & 8:
        return "race active but waiting for recent player input (preview/demo or nobody using controls)"
    return f"inactive (flags 0x{flags:x})"


def drive_active(flags: int) -> bool:
    """True only with live manual race + recent real input + ready bit, and no blocking bit."""
    return (bool(flags & 64) and bool(flags & 32) and bool(flags & 8)
            and not bool(flags & (1 | 2 | 4 | 16)))


def wheel_slip(telem: Telemetry):
    """Return (lock_left, lock_right, spin_left, spin_right), in slip ratio units.

    GT5's DiRT export (build_dirt in gt5_telemetry.cpp) puts FL, FR, RL, RR in
    f[25..28].  Slip is the wheel rim speed against the car's road speed:
    below speed = braking lock; above speed = wheelspin.  A small dead band
    avoids tyre-size/rounding noise.  Before read_wheels is validated the
    wheel fields are zero and no slip is reported.
    """
    if not telem.wheel_data:
        return 0.0, 0.0, 0.0, 0.0
    denom = max(telem.speed, 15.0)
    values = []
    for w in telem.wheels:
        s = (w - telem.speed) / denom
        values.append(s)
    lock_l = max(0.0, max(-values[0], -values[2]) - 0.055)
    lock_r = max(0.0, max(-values[1], -values[3]) - 0.055)
    spin_l = max(0.0, max(values[0], values[2]) - 0.055)
    spin_r = max(0.0, max(values[1], values[3]) - 0.055)
    return lock_l, lock_r, spin_l, spin_r


def _clamp(v, lo=0.0, hi=1.0):
    return lo if v < lo else hi if v > hi else v


def _follow(cur, target, dt, attack, release):
    tau = attack if target > cur else release
    return cur + (target - cur) * (1.0 - math.exp(-dt / max(tau, 0.001)))


class HapticsEngine:
    """A small deterministic stereo haptic synth for the legacy GT5 signals.

    The first version deliberately uses only signals that exist in GT5:
      * common kerb/roughness bursts from the port's high-passed body bounce;
      * left/right lock-up pulses from the per-wheel speeds while braking;
      * left/right wheelspin buzz from the per-wheel speeds under power.

    There is no engine drone and no continuous "road" floor.  Envelopes decay
    to zero quickly when telemetry is stale.  Later effects (gear/impact etc.)
    can be layered without touching the transport.
    """

    def __init__(self, master=0.8, road_gain=0.62, brake_gain=0.58, spin_gain=0.55,
                 road_threshold_mm_s=55.0, road_full_mm_s=650.0):
        self.master = master
        self.road_gain = road_gain
        self.brake_gain = brake_gain
        self.spin_gain = spin_gain
        self.road_threshold = road_threshold_mm_s
        self.road_full = road_full_mm_s
        # envelopes
        self.e_road = 0.0
        self.e_abs_l = self.e_abs_r = 0.0
        self.e_spin_l = self.e_spin_r = 0.0
        # oscillator phases
        self.ph_road = 0.0
        self.ph_abs_l = self.ph_abs_r = 0.0
        self.ph_spin_l = self.ph_spin_r = 0.0
        self.t = 0.0
        self.last_stats = {"lock_l": 0.0, "lock_r": 0.0, "spin_l": 0.0, "spin_r": 0.0,
                           "rough": 0.0, "road_env": 0.0}
        self.reset()

    def reset(self):
        self.e_road = self.e_abs_l = self.e_abs_r = self.e_spin_l = self.e_spin_r = 0.0

    def update(self, telemetry: Telemetry | None, dt: float):
        dt = max(0.001, min(0.05, dt))
        if telemetry is None:
            self.reset()
            return
        rough_raw = abs(telemetry.bounce_mm_s)
        rough = _clamp((rough_raw - self.road_threshold) / max(1.0, self.road_full - self.road_threshold))
        # only bumps with a real transient produce road/kerb texture
        road = (rough ** 1.4) * self.road_gain

        lock_l, lock_r, spin_l, spin_r = wheel_slip(telemetry)
        # The slip values in these logs are roughly 0.03..0.15 on tarmac.
        # Normal driving has near-zero below 0.055 dead band.
        abs_l = (self.brake_gain * telemetry.brake * _clamp(lock_l / 0.13)) ** 0.85 if lock_l > 0 else 0.0
        abs_r = (self.brake_gain * telemetry.brake * _clamp(lock_r / 0.13)) ** 0.85 if lock_r > 0 else 0.0
        spin_l = (self.spin_gain * min(1.0, telemetry.throttle + 0.15) * _clamp(spin_l / 0.16)) if spin_l > 0 else 0.0
        spin_r = (self.spin_gain * min(1.0, telemetry.throttle + 0.15) * _clamp(spin_r / 0.16)) if spin_r > 0 else 0.0
        self.e_road = _follow(self.e_road, road, dt, attack=0.012, release=0.085)
        self.e_abs_l = _follow(self.e_abs_l, abs_l, dt, attack=0.018, release=0.055)
        self.e_abs_r = _follow(self.e_abs_r, abs_r, dt, attack=0.018, release=0.055)
        self.e_spin_l = _follow(self.e_spin_l, spin_l, dt, attack=0.025, release=0.09)
        self.e_spin_r = _follow(self.e_spin_r, spin_r, dt, attack=0.025, release=0.09)
        self.last_stats = {"lock_l": lock_l, "lock_r": lock_r, "spin_l": spin_l, "spin_r": spin_r,
                           "rough": rough_raw, "road_env": self.e_road}

    def render(self):
        """Return (left32, right32) floats for the next 10.67 ms."""
        left = [0.0] * FRAMES
        right = [0.0] * FRAMES
        dpr = 2.0 * math.pi / SAMPLE_RATE
        d_road = dpr * 62.0
        d_abs = dpr * 64.0
        d_spin = dpr * 105.0
        m = self.master
        for i in range(FRAMES):
            # a soft, slightly ragged road/kerb texture (common to both sides)
            r = self.e_road * (math.sin(self.ph_road) + 0.28 * math.sin(2.0 * self.ph_road + 0.7))
            # brake lock: 14 Hz pulsing 64 Hz carrier, one channel per side
            pulse = 0.5 - 0.5 * math.cos(2.0 * math.pi * 14.0 * self.t)
            al = self.e_abs_l * pulse * math.sin(self.ph_abs_l)
            ar = self.e_abs_r * pulse * math.sin(self.ph_abs_r)
            # wheelspin: brighter buzz around 105 Hz
            sl = self.e_spin_l * (math.sin(self.ph_spin_l) + 0.2 * math.sin(2.0 * self.ph_spin_l))
            sr = self.e_spin_r * (math.sin(self.ph_spin_r) + 0.2 * math.sin(2.0 * self.ph_spin_r))
            left[i] = max(-1.0, min(1.0, m * (r + al + sl)))
            right[i] = max(-1.0, min(1.0, m * (r + ar + sr)))
            self.ph_road += d_road
            self.ph_abs_l += d_abs
            self.ph_abs_r += d_abs
            self.ph_spin_l += d_spin
            self.ph_spin_r += d_spin
            self.t += 1.0 / SAMPLE_RATE
        return left, right

    def active(self):
        return max(self.e_road, self.e_abs_l, self.e_abs_r, self.e_spin_l, self.e_spin_r) > 0.0007


# ---------------------------------------------------------------------------
# Main loop

def _enable_timer_resolution():
    try:
        ctypes.windll.winmm.timeBeginPeriod(1)
        return True
    except Exception:
        return False


def _disable_timer_resolution():
    try:
        ctypes.windll.winmm.timeEndPeriod(1)
    except Exception:
        pass


def main(argv=None, _stop_after=None):
    ap = argparse.ArgumentParser(description="GT5 telemetry -> Bluetooth DualSense haptic audio bridge")
    ap.add_argument("--port", type=int, default=UDP_PORT)
    ap.add_argument("--master", type=float, default=0.8)
    ap.add_argument("--road-gain", type=float, default=0.62)
    ap.add_argument("--brake-gain", type=float, default=0.58)
    ap.add_argument("--spin-gain", type=float, default=0.55)
    ap.add_argument("--road-threshold", type=float, default=55.0, help="body bounce speed in mm/s below which kerb/roughness is silent")
    ap.add_argument("--road-full", type=float, default=650.0, help="body bounce speed in mm/s giving full road/kerb amplitude")
    ap.add_argument("--dry-run", action="store_true", help="receive and render telemetry without writing to a controller")
    ap.add_argument("--stats", action="store_true", help="print telemetry and output levels every 2 s")
    args = ap.parse_args(argv)

    if hid is None and not args.dry_run:
        print("hidapi is missing. Put the vendored hidapi on PYTHONPATH or run --dry-run.", flush=True)
        return 2
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    try:
        sock.bind(("127.0.0.1", args.port))
    except OSError as e:
        print(f"Cannot bind UDP 127.0.0.1:{args.port}: {e}", flush=True)
        return 2
    sock.setblocking(False)

    engine = HapticsEngine(args.master, args.road_gain, args.brake_gain, args.spin_gain,
                           args.road_threshold, args.road_full)
    device = DualSenseOutput(dry_run=args.dry_run)
    last_packet = None
    last_packet_time = 0.0
    start = time.perf_counter()
    last_stat_print = start
    packets = 0
    gate_was_active = False
    gate_off_said = None
    first_packet_said = False
    counter = 0
    quiet = QUIET_REPORTS
    stop = False
    _enable_timer_resolution()

    def on_sigint(a, b):
        nonlocal stop
        stop = True
    try:
        signal.signal(signal.SIGINT, on_sigint)
        if hasattr(signal, "SIGBREAK"):
            signal.signal(signal.SIGBREAK, on_sigint)
    except Exception:
        pass

    print(f"[bridge] listening on UDP 127.0.0.1:{args.port}; master={args.master}", flush=True)
    print("[bridge] telemetry stops -> silence; Ctrl+C quits and zeroes the actuators", flush=True)
    next_tick = start + TICK_S
    last_tick = start
    device.ensure(start)
    try:
        while not stop and (_stop_after is None or time.perf_counter() - start < _stop_after):
            now = time.perf_counter()
            # drain telemetry (all queued packets; use the latest)
            while True:
                try:
                    data, _addr = sock.recvfrom(2048)
                except BlockingIOError:
                    break
                except OSError:
                    break
                t = parse_telemetry(data)
                if t is not None:
                    last_packet = t
                    last_packet_time = now
                    packets += 1
                    if not first_packet_said:
                        first_packet_said = True
                        print(f"[bridge] telemetry OK: {t.speed * 3.6:.0f} km/h, gear {t.gear}; old rumble is off in the test copy", flush=True)
            if not device.ensure(now):
                # still receive telemetry; no controller writes
                pass
            if now >= next_tick:
                dt = now - last_tick
                last_tick = now
                fresh = last_packet is not None and (now - last_packet_time) <= 0.28
                telemetry_fresh = fresh
                gate_on = bool(telemetry_fresh and drive_active(last_packet.drive_flags))
                if telemetry_fresh and not gate_on:
                    reason = drive_state_text(last_packet.drive_flags)
                    if reason != gate_off_said:
                        print(f"[gate] haptics held off: {reason}", flush=True)
                        gate_off_said = reason
                elif gate_on:
                    gate_off_said = None
                    if not gate_was_active:
                        print("[gate] manual driving active -> haptics on", flush=True)
                elif gate_was_active and not telemetry_fresh:
                    print("[gate] telemetry stopped/stale -> haptics off (zero)", flush=True)
                gate_was_active = gate_on
                # The port flag is authoritative: replay repeats throttle/brake/steer and looks like driving.
                engine.update(last_packet if gate_on else None, dt)
                left, right = engine.render()
                pcm = pcm_from_stereo(left, right)
                peak = max(abs(min(left)), abs(max(left)), abs(min(right)), abs(max(right)))
                if peak < 0.0007:
                    if quiet < QUIET_REPORTS:
                        report = build_haptics_report(counter, pcm)
                        counter = (counter + 1) & 0xFF
                        if device.dev is not None or device.dry_run:
                            device.write(report)
                        quiet += 1
                else:
                    quiet = 0
                    report = build_haptics_report(counter, pcm)
                    counter = (counter + 1) & 0xFF
                    if device.dev is not None or device.dry_run:
                        device.write(report)
                if args.stats and now - last_stat_print >= 2.0:
                    last_stat_print = now
                    if last_packet is not None and fresh:
                        st = engine.last_stats
                        p = last_packet
                        print(f"[stats] pkts={packets} {p.speed*3.6:5.0f}km/h gear={p.gear:2d} thr={p.throttle:.2f} brk={p.brake:.2f} "
                              f"bounce={p.bounce_mm_s:7.1f} lock=({st['lock_l']:.3f},{st['lock_r']:.3f}) "
                              f"spin=({st['spin_l']:.3f},{st['spin_r']:.3f}) env road={engine.e_road:.2f} "
                              f"abs=({engine.e_abs_l:.2f},{engine.e_abs_r:.2f}) spin=({engine.e_spin_l:.2f},{engine.e_spin_r:.2f}) "
                              f"gate=0x{p.drive_flags:x}({drive_state_text(p.drive_flags)}) peak={peak:.2f}", flush=True)
                    else:
                        print(f"[stats] pkts={packets} no fresh telemetry", flush=True)
                next_tick += TICK_S
                if next_tick < now - 0.10:
                    next_tick = now + TICK_S
            nap = 0.0015
            if now < next_tick:
                time.sleep(min(nap, max(0.0, next_tick - now)))
    except KeyboardInterrupt:
        pass
    finally:
        try:
            device.close(send_silence=True)
        except Exception:
            pass
        try:
            sock.close()
        except Exception:
            pass
        _disable_timer_resolution()
        print("[bridge] stopped; actuators set to zero", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
