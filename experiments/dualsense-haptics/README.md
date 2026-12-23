# GT5 Recomp → Bluetooth DualSense telemetry haptics (experimental)

Status: **early prototype / WIP** for the issue "Too strong vibration" (#159). It is not part of
the launcher installer or the regular release build.

The port's legacy rumble is one 8-bit large-motor level. It is continuously non-zero in GT5, and
on a DualSense the smallest useful step is already strong: changing the percentage only decides
which effects survive. This experiment leaves the old motor bytes off and instead synthesizes
stereo haptic audio from the port's telemetry, sent to a DualSense over Bluetooth HID report
`0x32`.

This branch is based on upstream `main` at **v1.0.1** (rebased from the original test-build-48
prototype on 23 Dec 2026). It contains a small companion change in `GT5/src/gt5_telemetry.cpp`
that adds a driving-state mask to the otherwise unused DiRT field `f[64]`.

## What it does

- **Kerb / rough road**: common to both sides, from the port's high-passed body bounce speed
  (mm/s). Silent below a threshold (55 mm/s by default), so a smooth straight should not buzz.
- **ABS / lock-up**: per side, from that side's wheel speed vs the car's speed while braking;
  a 14 Hz pulsing 64 Hz haptic carrier. Left wheels → left actuator, right wheels → right.
- **Wheelspin**: per side, wheel faster than the car under throttle → brighter 105 Hz buzz.
- No engine drone, no constant road floor and no legacy motor reports.
- **Driving gate**: haptics are allowed only in a live race the player is driving, not paused,
  not a replay and not an autopilot drive, **and** a pad/key was used in the last 3 seconds.
  A course-preview / attract demo also runs the race engine and accelerates the car; the recent
  input requirement rejects that too. On older telemetry without `f[64]` the bridge stays off.

Wheel data comes from the port's `read_wheels`: it becomes valid after the first straight at
speed (about two seconds), so the first moments may only have kerb effects.

## Requirements

- Windows 10/11, Python 3.11 (the portable Python from the install works).
- `hidapi==0.16.0` from `requirements.txt` (the Bluetooth report is sent with hidapi).
- A DualSense connected and awake over **Bluetooth**. USB is not implemented yet.
- A build carrying the companion `GT5/src/gt5_telemetry.cpp` change (this branch has it).

Install the dependency:

```powershell
python -m pip install -r experiments\dualsense-haptics\requirements.txt
```

`run-bridge.bat` finds `python` on PATH; alternatively put the full Python path in
`python-path.txt` (ignored by git) or set `GT5_HAPTICS_PYTHON`. The portable Python from the
install can be used by pointing either at it.

## Settings for the test copy

These four lines are needed in `GT5\settings.bat` (the bridge does not write this file):

```
set "GT5_TELEMETRY=dirt"
set "GT5_TELEMETRY_ADDR=127.0.0.1:20777"
set "PAD_RUMBLE_STRENGTH=0"
set "PAD_RUMBLE_BOTH="
set "PAD_DS_RUMBLE=0"
```

`PAD_RUMBLE_STRENGTH=0` silences the port's old motor rumble so the two systems cannot fight.
`PAD_DS_RUMBLE=0` also stops the port's direct DualSense rumble writer, leaving the haptic
actuators to the bridge entirely. Keep these set while testing; restore your previous values
to go back to the legacy rumble.

## Run

1. Wake the DualSense (PS button). The console prints `[hid] waiting for a DualSense...` until
   hidapi sees it.
2. Double-click `run-bridge.bat`. Keep its console open.
3. Launch `GT5Launcher.exe` and start a race. The bridge should print
   `[bridge] telemetry OK: ...` when packets start.
4. Drive: straight, gentle throttle, hard braking (ABS), wheelspin, kerbs.
5. Stop with Ctrl+C / closing the console. Closing the game also makes the bridge zero the
   actuators after 0.28 s without telemetry.

Output is saved to `last-run.log`. Useful `[stats]` values are speed, throttle, brake, bounce,
lock/spin per side, envelopes, the `gate` mask and the peak output. The `[gate]` lines explain
why haptics are held off. If `--port` is changed, update `GT5_TELEMETRY_ADDR` to match.

To check the transport without telemetry, `device_test.py` sends a short low-amplitude tone to
the left, right or both channels and then silence. To check the bridge logic offline, run
`selftest.py` (11 tests: report layout/CRC, per-side synth, driving-gate bits, UDP loop).

## Driving gate field (`f[64]`)

DiRT Rally "extradata 3" is 66 little-endian floats. This port already leaves `f[64]` unused;
the companion patch puts a bit mask there:

| bit | meaning |
|---:|---|
| 1 | replay on screen |
| 2 | race paused |
| 4 | autopilot drives the player's car |
| 8 | manual race active (not replay/pause/autopilot) |
| 16 | not in a driven race / state unknown |
| 32 | a pad or key was used in the last 3 s |
| 64 | bridge may produce haptics: bits 8 **and** 32, with no blocking bit |

The gate uses the port's own race state (`cellPad_race_pause_state`, `rsx_replay_on`,
`gt5_autopilot_state`) and `cellPad_last_activity_ms`. Replays repeat the player's inputs, and a
pre-race/course-preview demo runs the same race engine, so looking only at throttle/brake/steer
or motor bytes cannot distinguish them. If you coast without touching any control for over 3 s,
haptics pause until your next input. Old telemetry without the mask is treated as inactive
(fail safe).

## Limits / not done

- This is an **external companion process**, not an installer add-on. The port has no generic
  runtime plugin loader; its add-ons are content mods, game-code mods compiled into a build,
  or renderer add-ons (DLSS/FSR) built with it. A final upstream solution would ideally move
  the synth and the Bluetooth writer into the port's C++ input code and expose a setting.
- Bluetooth only. The DualSense's USB audio haptics path is a different transport and is not
  implemented.
- Left/right is real for per-wheel slip (wheel speeds left vs right). Kerb/roughness is common
  to both sides: GT5 telemetry has only one common vertical bounce estimate, not per-wheel
  surface data like Forza.
- No engine tone, gear-shift kick or collision jolt in this first version. Thresholds/gains are
  a first guess; tune from `[stats]` values.
- Tested on North America BCUS98114, Ryzen 7 5700X3D / RTX 4060, DualSense over Bluetooth.
  The legacy-independent haptics felt good in the first live test. The driving gate was
  tightened after a course-preview demo was found to pass the replay/pause checks; that last
  tightening still needs more live testing.

## Credits / references

- [SAxense](https://github.com/egormanga/SAxense) — reverse-engineered DualSense Bluetooth
  haptics report; [dualsense-bt-haptics](https://github.com/awalol/dualsense-bt-haptics) — the
  Windows feasibility work; [HorizonHaptics](https://github.com/haritha99ch/HorizonHaptics) —
  a Forza telemetry-to-DualSense implementation. No third-party code is bundled; only the
  documented wire layout and the general idea of telemetry-driven haptic synthesis are used.
- [DualSense Haptic Translator](https://github.com/hoyachoe/DualSense-Haptic-Translator) and
  [FH1 Re-Imagined telemetry notes](https://github.com/FH1-ReImagined/ForzaHorizon1-ReImagined/blob/main/docs/telemetry.md)
  were surveyed for how racing games map per-wheel slip, ABS, surface and impacts to haptics.

No game content is included. The script and patch are contributed under the repository's MIT
licence.
