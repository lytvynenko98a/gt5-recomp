#!/usr/bin/env python3
"""Short direct DualSense haptics transport test (no game, no telemetry).

Writes report 0x32: first silent frames, then a low-amplitude sine on the
chosen channel(s), then silent frames.  Useful to check that this PC, this
controller firmware and Bluetooth accept the haptic audio report.
"""

from __future__ import annotations

import argparse
import math
import time

import bridge
import hid


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--hz", type=float, default=85.0)
    ap.add_argument("--amp", type=float, default=0.12)
    ap.add_argument("--seconds", type=float, default=0.8)
    ap.add_argument("--side", choices=("left", "right", "both"), default="both")
    ap.add_argument("--silent-only", action="store_true")
    args = ap.parse_args()

    devs = [d for d in hid.enumerate() if d.get("vendor_id") == 0x054C and d.get("product_id") in bridge.DUALSENSE_IDS]
    if not devs:
        print("[test] no DualSense in hid.enumerate(); wake it with the PS button and retry")
        return 2
    for d in devs:
        print(f"[test] found pid=0x{d['product_id']:04x} usage_page={d.get('usage_page')} usage={d.get('usage')} path={d.get('path')!r}")
    dev = hid.device()
    opened = False
    try:
        for d in devs:
            try:
                dev.open_path(d["path"])
                opened = True
                break
            except Exception as e:
                print(f"[test] open failed: {e!r}")
        if not opened:
            return 1
        bridge._enable_timer_resolution()
        counter = 0
        def send(left, right, tag):
            nonlocal counter
            pcm = bridge.pcm_from_stereo(left, right)
            rep = bridge.build_haptics_report(counter, pcm)
            counter = (counter + 1) & 0xFF
            n = dev.write(list(rep))
            print(f"[test] {tag}: write -> {n} (report {len(rep)} bytes)", flush=True)
            return n
        zeros = [0.0] * bridge.FRAMES
        for k in range(4):
            if (send(zeros, zeros, f"silence {k+1}/4") or 0) < 0:
                return 1
            time.sleep(bridge.TICK_S)
        if not args.silent_only:
            nrep = int(round(args.seconds / bridge.TICK_S))
            phase = 0.0
            dph = 2 * math.pi * args.hz / bridge.SAMPLE_RATE
            for k in range(nrep):
                left = [0.0] * bridge.FRAMES
                right = [0.0] * bridge.FRAMES
                for i in range(bridge.FRAMES):
                    v = args.amp * math.sin(phase)
                    phase += dph
                    if args.side in ("left", "both"):
                        left[i] = v
                    if args.side in ("right", "both"):
                        right[i] = v
                if (send(left, right, f"tone {k+1}/{nrep}") or 0) < 0:
                    return 1
                time.sleep(bridge.TICK_S)
        for k in range(bridge.QUIET_REPORTS):
            if (send(zeros, zeros, f"final silence {k+1}/{bridge.QUIET_REPORTS}") or 0) < 0:
                return 1
            time.sleep(bridge.TICK_S)
        print("[test] OK: reports accepted; final reports were silence")
        return 0
    except KeyboardInterrupt:
        try:
            for k in range(bridge.QUIET_REPORTS):
                dev.write(list(bridge.build_haptics_report(k, bytes(bridge.FRAMES * 2))))
        except Exception:
            pass
        return 0
    finally:
        try:
            dev.close()
        except Exception:
            pass
        bridge._disable_timer_resolution()


if __name__ == "__main__":
    raise SystemExit(main())
