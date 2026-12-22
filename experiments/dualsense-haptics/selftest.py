#!/usr/bin/env python3
"""Offline checks for bridge.py; no controller, game, or UDP listener required."""

from __future__ import annotations

import math
import random
import socket
import struct
import threading
import time
import unittest
import zlib

import bridge


def make_packet(speed=30.0, throttle=0.0, brake=0.0, steer=0.0, bounce=0.0,
                wheels=(30.0, 30.0, 30.0, 30.0), gear=4, lat=0.0, lon=0.0, flags=104):
    f = [0.0] * 66
    f[7] = speed
    f[17] = 0.0
    f[21] = bounce
    f[25], f[26], f[27], f[28] = wheels
    f[29] = throttle
    f[30] = steer
    f[31] = brake
    f[33] = float(gear)
    f[34] = lat
    f[35] = lon
    f[37] = 3000.0 / 10.0
    f[64] = float(flags)
    return struct.pack("<66f", *f)


class ReportTests(unittest.TestCase):
    def test_report_layout_and_crc(self):
        pcm = bytes((i * 7 - 120) & 0xFF for i in range(64))
        r = bridge.build_haptics_report(0x7B, pcm)
        self.assertEqual(len(r), 142)
        self.assertEqual(r[0], 0x32)
        self.assertEqual(r[2:11], bytes((0x91, 0x07, 0xFE, 0, 0, 0, 0, 0xFF, 0x7B)))
        self.assertEqual(r[11:13], b"\x92\x40")
        self.assertEqual(r[13:77], pcm)
        body = r[:-4]
        self.assertEqual(int.from_bytes(r[-4:], "little"), zlib.crc32(b"\xA2" + body) & 0xFFFFFFFF)
        self.assertEqual(bridge.haptics_crc32(body), zlib.crc32(b"\xA2" + body) & 0xFFFFFFFF)

    def test_pcm_is_interleaved_signed_8bit(self):
        left = [1.0] * 32
        right = [-1.0] * 32
        pcm = bridge.pcm_from_stereo(left, right)
        self.assertEqual(len(pcm), 64)
        self.assertEqual(list(pcm[0::2]), [127] * 32)
        self.assertEqual(list(pcm[1::2]), [129] * 32)  # -127 stored as unsigned byte

    def test_telemetry_parse_and_straight(self):
        t = bridge.parse_telemetry(make_packet())
        self.assertIsNotNone(t)
        self.assertTrue(t.wheel_data)
        self.assertEqual(t.gear, 4)
        self.assertEqual(t.drive_flags, 104)
        self.assertIsNone(bridge.parse_telemetry(b"\0" * 263))
        self.assertIsNone(bridge.parse_telemetry(b"\xff" * 264))
        eng = bridge.HapticsEngine()
        for _ in range(60):
            eng.update(t, 1 / 93.75)
            left, right = eng.render()
            self.assertLess(max(map(abs, left + right)), 0.001)
        self.assertFalse(eng.active())

    def test_kerb_is_common_and_above_threshold(self):
        quiet = bridge.HapticsEngine()
        quiet.update(bridge.parse_telemetry(make_packet()), 1 / 93.75)
        self.assertEqual(quiet.e_road, 0.0)
        eng = bridge.HapticsEngine()
        t = bridge.parse_telemetry(make_packet(bounce=500.0))
        for _ in range(8):
            eng.update(t, 1 / 93.75)
            left, right = eng.render()
        self.assertTrue(eng.active())
        self.assertGreater(max(map(abs, left)), 0.1)
        self.assertEqual(left, right)

    def test_left_lock_is_left_only(self):
        eng = bridge.HapticsEngine()
        t = bridge.parse_telemetry(make_packet(speed=20, brake=0.8,
                                               wheels=(10, 20, 10, 20)))
        lock_l, lock_r, spin_l, spin_r = bridge.wheel_slip(t)
        self.assertGreater(lock_l, 0.3)
        self.assertEqual(lock_r, 0.0)
        for _ in range(20):
            eng.update(t, 1 / 93.75)
        self.assertGreater(eng.e_abs_l, 0.1)
        self.assertEqual(eng.e_abs_r, 0.0)

    def test_right_spin_is_right_only(self):
        eng = bridge.HapticsEngine()
        t = bridge.parse_telemetry(make_packet(speed=10, throttle=1.0,
                                               wheels=(10, 22, 10, 22)))
        lock_l, lock_r, spin_l, spin_r = bridge.wheel_slip(t)
        self.assertGreater(spin_r, 0.3)
        self.assertEqual(spin_l, 0.0)
        for _ in range(20):
            eng.update(t, 1 / 93.75)
        self.assertGreater(eng.e_spin_r, 0.1)
        self.assertEqual(eng.e_spin_l, 0.0)

    def test_stale_resets(self):
        eng = bridge.HapticsEngine()
        t = bridge.parse_telemetry(make_packet(bounce=500.0))
        for _ in range(5):
            eng.update(t, 1 / 93.75)
        self.assertTrue(eng.active())
        eng.update(None, 1 / 93.75)
        self.assertFalse(eng.active())
        left, right = eng.render()
        self.assertEqual(max(map(abs, left + right)), 0.0)

    def test_wheel_slip_needs_validator(self):
        t = bridge.parse_telemetry(make_packet(speed=2.0, wheels=(0, 0, 0, 0)))
        self.assertFalse(t.wheel_data)
        self.assertEqual(bridge.wheel_slip(t), (0.0, 0.0, 0.0, 0.0))

    def test_drive_gate_flags(self):
        cases = ((104, True), (8, False), (40, False), (72, False), (104 | 1, False),
                 (104 | 2, False), (104 | 4, False), (104 | 16, False), (0, False))
        for flags, active in cases:
            t = bridge.parse_telemetry(make_packet(flags=flags))
            self.assertEqual(bridge.drive_active(t.drive_flags), active, flags)
        self.assertIn("replay", bridge.drive_state_text(1))
        self.assertIn("paused", bridge.drive_state_text(2))
        self.assertIn("autopilot", bridge.drive_state_text(4))
        self.assertIn("no driving-gate", bridge.drive_state_text(0))
        self.assertIn("waiting for recent player input", bridge.drive_state_text(8))
        self.assertIn("manual driving", bridge.drive_state_text(104))

    def test_haptic_effects_only_when_gate_active(self):
        eng = bridge.HapticsEngine()
        active = bridge.parse_telemetry(make_packet(bounce=500, flags=104))
        preview = bridge.parse_telemetry(make_packet(bounce=500, flags=8))
        replay = bridge.parse_telemetry(make_packet(bounce=500, flags=104 | 1))
        pause = bridge.parse_telemetry(make_packet(bounce=500, flags=104 | 2))
        for _ in range(8):
            eng.update(active, 1 / 93.75)
            eng.render()
        self.assertTrue(eng.active())
        for blocked in (preview, replay, pause):
            for _ in range(2):
                eng.update(blocked if bridge.drive_active(blocked.drive_flags) else None, 1 / 93.75)
                left, right = eng.render()
            self.assertFalse(eng.active())
            self.assertEqual(max(map(abs, left + right)), 0.0)

    def test_udp_loop_dry_run(self):
        port = 20991
        result = {}

        def run():
            result["rc"] = bridge.main(["--port", str(port), "--dry-run", "--stats"], _stop_after=1.0)

        th = threading.Thread(target=run, daemon=True)
        th.start()
        time.sleep(0.15)
        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        sock.sendto(make_packet(speed=40, bounce=500), ("127.0.0.1", port))
        sock.close()
        th.join(3.0)
        self.assertFalse(th.is_alive())
        self.assertEqual(result.get("rc"), 0)


if __name__ == "__main__":
    unittest.main(verbosity=2)
