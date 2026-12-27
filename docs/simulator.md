# Simulator

`omega_sim` is a desktop program that runs the Omega Stick firmware logic
around a simulated sensor, so the calibration console, calibration, settings,
mode switching, diagnostics and firmware updates can be exercised with nothing
plugged in.

It runs the real code, not an imitation of it: `CalibrationService` and the
espp `Dispatcher`, `OmegaStore`, the calibration sweep (`OmegaCalibration`),
the `omega_control` loop, `FirmwareHealthCheck`, `ResetLog`, and the
`TMAG5273` driver reading a fake I2C bus. What it replaces is only what needs
hardware: USB (a localhost WebSocket instead), the HID output (reported to the
page instead of moving your cursor), flash partitions (a two-slot fake), and
restarts (the firmware state is rebuilt in the same process).

Nothing here proves the hardware works: the console's WebUSB reconnect after an update was broken on a real stick (fixed in #56) and the simulator's WebSocket transport could not show it. The simulator is for the logic and the
console; see [docs/status.md](status.md) for what has been tried on a device.

## Running it

For building it, connecting the console and fixing common problems, follow
[sim/README.md](../sim/README.md). This section is the reference.

```
omega_sim [--port 8765] [--data DIR] [--fresh] [--mode mouse|xac]
          [--script FILE] [--headless] [--speed N] [--no-ota]
```

| Option | Meaning |
|---|---|
| `--port N` | WebSocket port on 127.0.0.1 (default 8765) |
| `--data DIR` | Directory that holds the simulated flash: calibration, settings, reset log, OTA slot state (default `./omega_sim_data`) |
| `--fresh` | Erase `--data` first, like a brand-new board (no calibration: it boots quiet until the console calibrates it, D26) |
| `--mode` | Input mode to start in when there is no saved setting |
| `--script FILE` | Play a script (format below) from boot |
| `--headless` | No WebSocket; run `--script` on simulated time as fast as possible, print a report, exit 0 if every `expect` passed, 1 otherwise |
| `--speed N` | Interactive mode only: run simulated time N times faster than real time (default 1) |
| `--no-ota` | Behave like a firmware built with `CONFIG_OMEGA_STICK_OTA=n` (the `sdkconfig.no_ota` build): no update engine, so GET_FW_INFO, the OTA messages, REVERT and MARK_VALID reply `function_not_supported`, no health check and no crash-loop revert, and an image that boots pending verification accepts itself at boot. The console then hides its update controls. Applies to every restart. Scenarios named `no_ota_*.json` run with it |

In the calibration console choose **Connect Simulator**. The page connects to
`ws://127.0.0.1:8765` and from then on behaves as with a real stick, plus a
Simulator panel for moving the stick and injecting faults.

## Time

Interactive mode runs on real time (times `--speed`). Headless mode runs on a
simulated clock: every sleep in the firmware logic (the 5 s calibration settle
delays, the 10 ms / 5 ms loop period) advances the clock instantly, and the
stick is evaluated at the simulated time, so a scenario that takes a minute on
a device finishes in well under a second.

## Axes

The stick position is x positive to the right and y positive up (pushed away
from the user), both from -1 to 1. Everywhere the page sees a stick or gamepad
value (`stick`, `sensor`, `hid` in XAC mode, script keyframes, `xac_x`/`xac_y`)
it uses this convention. For mouse output the usual screen convention applies:
`dx` grows to the right and `dy` grows downward, so `up` in `mouse_moved` means
negative `dy`. The firmware itself treats a negative joystick y as "forward"
(up, left click when nudged), so the sensor model puts physical up on the
negative field-y direction; pushing the stick up (+y) then moves the cursor up
and the XAC telemetry reports +y.

## Simulated sensor

The stick position (x, y), each in -1..1, is turned into a magnetic field and
written into the fake TMAG5273 result registers, together with a 3-bit
conversion counter that advances on every new sample, exactly as the real
driver expects to read it. The model has a center offset, a per-axis gain, a
small amount of Gaussian noise (plus one LSB of dither even with noise off, so
a perfectly still stick does not look like a stuck sensor), an optional slow
drift of the center, and these faults:

| Fault | Effect |
|---|---|
| `ok` | Normal |
| `no_response` | Every I2C transaction fails (sensor unplugged) |
| `stuck_counter` | Readings succeed but the conversion counter stops advancing (the result registers freeze with it, as a stalled conversion engine would leave them) |
| `weak_magnet` | The magnet's field (X, Y and Z) drops to 15 % of normal; the resting offset stays. The firmware reads tilt angles, so most of the travel remains |

## WebSocket protocol

One client at a time. A new connection replaces the old one. The server binds
to 127.0.0.1 only.

**Binary messages** carry the device byte stream in both directions, byte for
byte what the CDC (Web Serial) interface carries on a real stick: protocol
frames (including the unsolicited CALIBRATION_PROGRESS frames a sweep and a
SET_POSITION_STREAM lease produce), plus plain console text such as the
calibration prompts. The console feeds received bytes to the same parser it
uses for USB.

**Text messages** are JSON objects with a `type` field.

Page to simulator:

| Message | Meaning |
|---|---|
| `{"type":"hello","client":"console","version":1}` | Sent once after connecting |
| `{"type":"stick","x":0.4,"y":-0.1}` | Move the stick by hand (switches the input source to manual) |
| `{"type":"pattern","name":"circle"}` | Play a built-in pattern (see below) |
| `{"type":"script","script":{...}}` | Play a script (format below) |
| `{"type":"stop"}` | Stop a pattern or script and return to manual with the stick at rest |
| `{"type":"fault","sensor":"no_response"}` | Set the sensor fault (`ok`, `no_response`, `stuck_counter`, `weak_magnet`) |
| `{"type":"drift","rate":0.02}` | Center drift in stick units per minute, 0 for none |
| `{"type":"noise","sigma":0.002}` | Sensor noise, in stick units |
| `{"type":"next_image","behavior":"fail_self_test"}` | How the next firmware image flashed through the console behaves after its restart: `ok`, `fail_self_test` (the sensor fails reads on the new image, so GET_DIAGNOSTICS reports a fault, the console refuses to confirm and the deadline rolls it back), `crash_loop` (crashes on boot, reverted), `slow_sensor_start` (starts polling the sensor 3 s after boot, then runs normally: until then GET_DIAGNOSTICS reports sensor_fault 3, "not observed"), `slow_sensor_fail` (starts polling late and then every read fails), `crash_when_confirmed` (runs normally while pending, so it can be confirmed, then crashes on every boot once confirmed: a confirmed image that crash-loops, handed over to the other slot). |
| `{"type":"reset"}` | Power-cycle the simulated stick |
| `{"type":"wipe"}` | Erase the simulated flash and power-cycle (a new board) |

Simulator to page:

| Message | Meaning |
|---|---|
| `{"type":"hello","sim":"omega_sim","version":1,"fw":"0.1.0+sim","mode":"mouse","slot":"ota_0"}` | Sent once after connecting |
| `{"type":"hid","mode":"mouse","dx":3,"dy":-1,"wheel":0,"buttons":0}` | Mouse output since the last message: `dx`, `dy`, `wheel` are sums, `buttons` is the latest state (bit 0 left, bit 1 right). At most 30 per second |
| `{"type":"hid","mode":"xac","x":0.25,"y":-0.5}` | Gamepad output, latest value. At most 30 per second |
| `{"type":"sensor","x":0.4,"y":-0.1,"bx":12.3,"by":-3.1,"ok":true,"fault":"ok"}` | Stick position and simulated field in mT. At most 10 per second |
| `{"type":"source","kind":"pattern","name":"circle","t_ms":4200,"done":false}` | What is moving the stick (`manual`, `pattern`, `script`) |
| `{"type":"rebooting","reason":"mode switch"}` | Sent just before the simulated stick restarts and the socket closes. Reasons: `restart`, `mode switch`, `update`, `revert`, `rollback`, `crash`, `reset`, `wipe` |
| `{"type":"error","message":"..."}` | A control message was rejected |

Unknown `type` values are ignored on both sides, so either side can add
messages without breaking the other.

The simulator sends `hello` when a page connects (once) and answers a page
`hello` with nothing further. It sends `hid` only when there is something new
(non-zero mouse motion, a button change, or a changed gamepad value), `sensor`
every 100 ms of simulated time, and `source` on a change and every 250 ms while
a pattern or script plays. Prompts and other console text go out as binary
messages, one line per message.

### Limits

Control messages and scripts that break these are rejected: the simulator
replies `{"type":"error","message":...}` (or, for a script given with
`--script`, refuses to start) and otherwise ignores them.

| Item | Limit |
|---|---|
| `stick` x, y | clamped to -1..1 (not rejected) |
| `drift` rate | 0 to 10 stick units per minute |
| `noise` sigma | 0 to 1 stick unit |
| script `at_ms` | 0 to 86,400,000, steps in non-decreasing `at_ms` order |
| script size | at most 5000 steps and 256 KiB of JSON |
| script `stick` keyframes | -1..1 (rejected, not clamped) |
| script `set_deadzone` | `center` 0 to 0.5, `range` 0 to 0.1, except that out-of-range values are accepted when the same step has `expect_reply: "invalid"`: the simulator then sends the value to the firmware on purpose, so a scenario tests the firmware's own check |
| WebSocket message | at most 1 MiB |

Only pages from `null` or `file://` (a page opened from disk), no Origin, `http://localhost[:port]`,
`http://127.0.0.1[:port]` and `https://atdev-inc.github.io` may connect; any other
Origin gets 403.

## Built-in patterns

| Name | Motion |
|---|---|
| `rest` | Stick released at center, noise only |
| `circle` | Slow full circle at full deflection, about 8 s per turn, for the range sweep |
| `calibrate` | Released for the center phases; at the firmware's "START!" prompt, one full circle at full deflection in 8 s, then released, so the range sweep covers every sector and ends by itself about 8.5 s after the prompt |
| `nudge_right`, `nudge_left`, `nudge_up`, `nudge_down` | A short push past the nudge threshold and back, which should produce a click |
| `wander` | Slow random movement around the whole range |

## Scripts

A script is a JSON timeline. The console can upload one, and `--script` plays
one from boot. Times are milliseconds from the start of the script.

```json
{
  "version": 1,
  "name": "the console calibrates a fresh board, which then moves right",
  "steps": [
    { "at_ms": 0,      "pattern": "calibrate" },
    { "at_ms": 500,    "action": "recalibrate" },
    { "at_ms": 40000,  "expect": { "calibrated": true, "center_max": 0.05 } },
    { "at_ms": 41000,  "stick": [0, 0] },
    { "at_ms": 41500,  "stick": [0.6, 0] },
    { "at_ms": 43000,  "expect": { "mouse_moved": "right" } },
    { "at_ms": 44000,  "action": "recalibrate" },
    { "at_ms": 44100,  "action": "recalibrate", "expect_reply": "busy" }
  ]
}
```

Each step has `at_ms` and exactly one of:

| Key | Meaning |
|---|---|
| `stick: [x, y]` | Keyframe. The stick moves linearly between consecutive keyframes |
| `pattern: name` | Play a built-in pattern from this time (optional `duration_ms`) |
| `fault`, `drift`, `noise`, `next_image` | Same values as the WebSocket messages |
| `action` | A console request sent through the real protocol: `recalibrate`, `save`, `restart`, `set_mode` (with `value`: `mouse` or `xac`), `set_nudge_enabled` (with `value`: `true` or `false`, SET_NUDGE_ENABLED; `save` keeps it across a `restart`), `set_deadzone` (with `value`: `{"center": 0.1, "range": 0.05}`, either may be omitted), `flash` (uploads a generated firmware image through OTA_BEGIN/DATA/FINISH; optional `version`, default `9.9.9-sim`), `revert`, `mark_valid`, `fw_info` (GET_FW_INFO), `finish_calibration` (FINISH_CALIBRATION: ends a running range sweep early and evaluates it; replies `error` unless the range sweep is sampling, which starts 19 s after the sweep begins: 14 s of center stages and the 5 s range lead-in), and `plant_unusable_calibration`, which is not a console request: it writes a calibration file below the usable-to-noise ratio (the numbers of a board calibrated with the stick untouched) straight to the simulated flash for the next boot to load (follow it with `restart`), replying `ok` once written. Optional `expect_reply`: `ok`, `busy`, `invalid`, `unsupported` (function_not_supported), `error`; without it the reply must be `ok`. For `flash` the reply checked is the first failure, else OTA_FINISH's |
| `expect` | Assertions, checked at that time (headless mode reports them; interactive mode logs them) |

`expect` keys:

| Key | Passes when |
|---|---|
| `calibrated: true/false` | A calibration exists and the last sweep succeeded (or not) |
| `center_max: v` | The calibrated center offset is within v of the simulated true center, per axis |
| `mouse_moved: "right"/"left"/"up"/"down"/"none"` | Net mouse motion since the previous `expect` |
| `clicked: "left"/"right"/"none"` | A button press happened since the previous `expect` |
| `mode: "mouse"/"xac"` | Current input mode |
| `sensor_fault: true/false` | The firmware reports a sensor fault |
| `sensor_observed: true/false` | The polling loop has seen the sensor answer since boot (false is the "not observed" state, GET_DIAGNOSTICS sensor_fault 3) |
| `neutral: true` | Every report since the previous `expect` was neutral |
| `needs_calibration: true/false` | GET_DIAGNOSTICS, sent over the link at that time, reports calibration_state 1 (no usable calibration, output held neutral) or 0 |
| `fw_slot: "ota_0"/"ota_1"` | The running slot |
| `fw_pending: true/false` | The running image is waiting to be confirmed (the console sends MARK_VALID; the image never confirms itself, and rolls back at the deadline) |
| `fw_version: "..."` | The running image's version string (what GET_FW_INFO reports) |
| `xac_x: v`, `xac_y: v` | The latest gamepad value is within 0.1 of v (stick convention, +y up) |

Stick keyframes interpolate linearly to the next keyframe, so hold a position by
repeating it at a later time. `mouse_moved` needs at least 3 counts of net
motion; below that it reads `none`.

Scenarios kept in [sim/scenarios/](../sim/scenarios/) run headless in CI.
`fresh_board_calibrates.json` checks that a fresh board stays neutral while the
stick moves, calibrates itself once the stick is let go, pushed and let go again (D27), moves the
cursor every way and keeps its calibration across a restart, `finish_calibration_early.json` that a sweep missing one
diagonal ends on FINISH_CALIBRATION and still calibrates (and that the request
is refused outside the range sweep), and `unusable_calibration_boots_quiet.json` that a saved
calibration below the usable-to-noise ratio boots quiet, reports it in
GET_DIAGNOSTICS while the stick moves, and is replaced by self-calibration once
the stick is let go, pushed and let go again. (That a failed sweep keeps the hold
is a host test.) `held_stick_is_not_the_center.json` checks that a stick held at
half push from power-up and then let go moves nothing, also after a restart. `nudge_switch_off.json` checks that nudge clicks are off on a fresh board (nudges only
move the cursor), turns them on and off again, and checks the choice survives a
saved restart. `nudge_keeps_cursor_still.json` checks that the cursor does not move around a
nudge: neither during a quick push and release, nor when the stick is held below the nudge
exit threshold after the click, nor on the way back to rest; and that a fast push which is
not a nudge still moves the cursor. `update_never_confirmed.json` flashes a good image that nobody confirms and
checks that the deadline rolls it back. `update_crash_loop_after_confirm.json`
confirms an image that then crash-loops and checks that the crash-loop handover
sticks with no console attached.

## How it differs from the firmware

- One link. The device has a WebUSB and a Web Serial stream with a service
  each; the simulator has the one WebSocket stream and one service.
- As on the device, a board with no usable calibration runs no sweep at boot:
  it starts with its output held neutral (D26) and calibrates itself once the
  stick has been let go, pushed and let go again (D27), or when the console
  sends `START_CALIBRATION`. A script that wants the board to stay uncalibrated
  has to keep the stick from coming back to a place where it rested. The sweep needs the stick to move too: play the
  `calibrate` pattern (or a script that does) while it runs, as most scenarios
  do at their start.
- Simulated flash is a directory: the process changes into `--data`, which is
  where the espp file system keeps its files off the device.
- An uploaded image is checked for the image magic and an `esp_app_desc_t` at
  byte 32, and kept as its descriptor only; its code is this program.
- `next_image` `crash_loop` makes the new image panic right after the reset log
  records the boot (reason `crash`); the bootloader fake then rolls it back. A
  confirmed image crash-looping is reverted with reason `revert`.
- Restarts triggered by RESTART, REVERT and OTA_FINISH happen 750 ms of real
  time after the reply, as on the device (`CalibrationService` waits in a real
  thread). Headless runs wait for that before simulated time moves on. An
  input-mode switch also waits 750 ms of real time, on the thread that fed the
  request.
- The crash-loop handover marker, which the device keeps in RTC memory, is a
  process-level variable; a simulated power-on (`reset`, `wipe`, a fresh start)
  clears it.
- The bootloader fake marks every pending slot aborted at boot, and a rollback
  needs the other slot to hold a complete image whose state is new, pending or
  valid, as `esp_ota_check_rollback_is_possible()` requires. A fresh board's
  `ota_0` counts as valid. (A board flashed over serial starts with blank
  otadata, and on the Omega Stick the first update's deadline rollback still
  ran at runtime, so the fake treats that case the same way.)
- OTA_BEGIN erases the other slot and drops its state; once an upload's
  descriptor has arrived the slot reads as `partial` until OTA_FINISH, so an
  aborted or expired upload cannot be reverted to. OTA_BEGIN is refused while
  the running image is pending, as on the device.

A manual end-to-end check that drives the real simulator through the real console in headless Chrome is in [tests/e2e/](../tests/e2e/README.md).
