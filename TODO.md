# TODO

Working task list for the maintainers. The milestone view is
[ROADMAP.md](ROADMAP.md); user-facing bugs and feature requests belong in
GitHub issues. Tick items here in the pull request that does them, and move
anything that stops being true.

Last reviewed: 2026-10-26.

## Now: v0.1.x

v0.1.0, the first release, was published on 2026-10-25 with updates over USB
on, and v0.1.1 (a console reconnect fix) on 2026-10-26. What is left from the
first-release list is the hardware pass.

- [x] Close #12 (`marshall-updates`) and #15 (`fix/xac-descriptor`). Both are
      superseded by what reached `main` through #64; Marshall was asked to close
      them on 2026-10-26.
- [x] Promote `owen-updates` to `main`. Done 2026-10-25 (#64). The branch is
      deleted and pull requests now target `main`.
- [ ] First hardware pass. Nothing since the sibling-firmware survey has run on
      a board. Never hot-plug the Qwiic connector while powered.
  - [ ] Mouse mode: slow movements, held positions, rapid direction changes,
        sensor cable disconnected with USB unplugged, then USB plugged in (expect no
        cursor or gamepad input at all: the stick does not start, so the console
        cannot connect either; then USB unplugged, sensor reconnected, USB
        plugged in: it works normally).
  - [ ] Console over WebUSB and over Web Serial: state, diagnostics,
        recalibration, deadzone overrides, mode switch and reconnect. (WebUSB
        connect and the protocol are verified in XAC mode, and a recalibration,
        the manual center offset and an update in mouse mode, 2026-10-25; Web
        Serial, the overrides and the mode switch from the page are not.) A sweep
        that covers only a small arc must be refused and reported; a full slow
        circle must still be accepted.
  - [ ] Sensor driver after DEF-1 to DEF-3: the boot log names the detected
        variant (x1 or x2; record which part the stick has), and `SENSOR_CONFIG_2`
        reads back with bits 1:0 both set.
  - [ ] A board with an existing calibration boots with it intact after the
        schema key and the reset-log slot field (PR #49, #50), and the console
        shows the same values and reset history as before.
  - [ ] OTA-off build (`sdkconfig.no_ota`): the console shows the first-flash
        note in place of the update controls. Separately, the first-flash page
        reinstalls the release over an existing install.
  - [ ] Gamepad mode plugged straight into a Windows PC, no XAC: it appears in
        the Game Controllers panel (`joy.cpl`), X/Y track the stick, and it
        rests at center. It enumerates (checked 2026-10-25: "HID-compliant game
        controller", the vendor interface and the CDC port), but reports
        reaching an application are unconfirmed: the CDC port showed a
        continuous stream of "HID send failed: No more processes" from the XAC
        loop, which may mean the interrupt IN reports were refused. Open
        observation, not a conclusion.
  - [ ] First-flash page: the BOOT and RESET steps are unverified on the board.
        The boot-window route (esptool, no BOOT button) is verified.
  - [ ] Loop timing after the stack protector was enabled.
- [x] Tag `v0.1.0` on a clean tree and confirm the Pages site and the release
      feed. Done 2026-10-25: the site, the hosted console and `latest.json` are
      live, and the release image installed on the stick over USB.
- [ ] Confirm the first-flash page installs the tagged build on a board.
- [ ] Delete the merged and superseded local branches, and drop the leftover
      `stash@{0}` ("WIP on feat/update-ux") in the main checkout.

## Firmware defects

- [x] A failed calibration at first boot halted the firmware before USB
      started (raised on #44). Decided in D26: a stick without a usable
      calibration boots quiet, output held neutral, and is calibrated from the
      console. Evidence from the board: a blind first-boot calibration (stick
      untouched) gave a usable range smaller than its noise radius, so in
      mouse mode the cursor jittered continuously and no deadzone override hid
      it (the center override caps at 0.5). The same symptom follows any later
      movement: with a noise-sized range an axis reads pinned near 1.0, and a
      held nudge never releases, so the right button stays down. A real
      calibration with the stick swept to its edges fixes it (done on the
      board 2026-10-25 from the console, with spoken cues). A slow drift at
      rest just outside the auto deadzone is what the manual center offset is
      for (Y +0.3 raw fixed it on that board).
- [ ] `OmegaStore` saves in place (truncate, write), with no temporary file
      and rename, so a power loss mid-save can lose the file. Make the save
      atomic (noticed in #49).
- [ ] XAC: confirm the port-to-axis mapping on a real Xbox Adaptive Controller,
      then stop writing X/Y to all four axes. Closes #2.
- [ ] XAC: the `TODO` in `components/xac/include/xac.hpp` asks for a left or
      right stick option. Lands with the mapping fix or in M2.
- [ ] Status LED for sensor fault and update states (STA-1, STA-2). Still open
      under D21.
- [ ] D22 rule 2: whether the reset log should judge a pending image's first
      boots, now that the console does the confirming.

## Firmware updates over USB (v0.1.0)

The default build has updates on (D25, amended 2026-10-25); check
the project-root `sdkconfig` reads `CONFIG_OMEGA_STICK_OTA=y`. The off variant is built
into a separate directory with its own sdkconfig, so the default build's
`CONFIG_OMEGA_STICK_OTA` setting is not carried over (defaults never override
a value an existing sdkconfig already has):
`idf.py -B build-no-ota -DSDKCONFIG=build-no-ota/sdkconfig -DSDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.no_ota" build`.
Check `build-no-ota/sdkconfig` has `CONFIG_OMEGA_STICK_OTA` not set. See
[docs/firmware-updates.md](docs/firmware-updates.md).

- [x] Update flow, happy path: upload, the console's checks, MARK_VALID, and
      the image stays confirmed across a power cycle. Done 2026-10-25 on the
      Omega Stick (XAC mode, WebUSB, 0.1.0+c846376 to 0.1.0+b44eca1): upload
      about 12 s, automatic reconnect about 16 s after the restart, confirmed
      about 20 s after it. The console in this tree (since #56) reconnects; the console before it
      never reconnected after an update (its reconnect passed its own record
      instead of the USB device), so the first attempt rolled back at the
      deadline. Revert with re-confirm also done.
- [x] Bootloader rollback: unplug and replug before MARK_VALID. The board
      should come back on the previous image. Done 2026-10-25: unplugged 32 s
      into an unconfirmed boot (via REVERT with no console), came back on the
      previous image.
- [x] Deadline rollback: keep the board powered and withhold MARK_VALID (close
      the console before it confirms). The board should reboot into the
      previous image at about 120 s. An unplug does not test this; it takes the
      bootloader path above. Done 2026-10-25: the reset log shows a software
      reset back to the previous slot, and the unconfirmed slot reads
      `invalid` afterwards. This was a board flashed over serial with blank
      otadata, so that case rolls back at runtime too.
- [ ] Update from a v0.1.0 board: install the first OTA-on release from the
      first-flash page, then update over USB from there. Partly done: a stick on
      a pre-release build updated to the v0.1.0 release over USB on 2026-10-25
      (it needed one picker click, since its USB serial number changed), and
      the release reflashed over itself from the hosted console on 2026-10-26.
- [x] Connect stays usable while the console waits for the stick after an
      update (#69). Done 2026-10-26 from the hosted console: during the wait
      both Connect buttons stayed enabled, and the stick came back and
      confirmed by itself in about 3 s.
- [x] Turn `OMEGA_STICK_OTA` on by default. Done 2026-10-25.
- [x] Check the "Check for latest firmware" button against the live feed. Done
      2026-10-26 from the hosted console: it offered 0.1.1 to a stick on 0.1.0,
      downloaded and verified the image, and the stick confirmed 0.1.1 with its
      calibration and settings kept.

## Release flow and Pages site

Reworked on 2026-12-05 after an audit of the release flow (issues #141 to
#145): a release is now built as a draft, tested on a stick, then published
by "Publish release", and the Pages site is built from the release and checked
live after every deploy. See
[docs/firmware-updates.md](docs/firmware-updates.md#releases-and-the-pages-site).

- [x] Build the Pages site from a release tag, with a manual "Redeploy Pages
      site" and a runbook for pulling a bad release (#141, PR #146). The
      rebuilt v0.1.1 site matched the live one byte for byte, and a real
      redeploy of v0.1.1 on 2026-12-05 passed its live-site check.
- [x] Check the live site against the built one after every deploy (#142,
      PR #148).
- [x] Draft releases with a hardware sign-off before publishing (#143,
      PR #149).
- [ ] First real run of "Prepare release" and "Publish release": v0.2.0, held
      until the XAC work (#133) lands. Closes #137.
- [ ] Previous release on the first-flash page (#145, PR #155). Held for the
      acceptance test: install the previous version from its page, calibrate
      with the console it links, move the cursor.
- [ ] Development console at `/next/` (#144): PR #156 (the site) and PR #157
      (console banner) merged on 2026-12-27. `/next/` is live, and the push that
      merged #157 redeployed it by itself. Left: PR #158 (development builds
      open `/next/`), and posting the `/next/` link in #137 for sticks already
      flashed. Hardware checks:
  - [ ] #157: with a stick connected over Web Serial on Windows, follow the
        banner link and reconnect on the new page.
  - [ ] #158: a development build and a release build, each in mouse and XAC
        mode; Chrome's plug-in prompt offers `/next/` and `/console/`
        respectively.

## Features (M2, v0.2.0)

- [ ] Response curves, and displacement versus isometric modes (D9).
- [ ] Mouse speed by direction (#147, PR #152): Marshall tried it on a stick on
      2026-12-13 and wants to look at it in person before it merges. The lag and
      skipping seen there only happen with nudge clicks on (2026-12-27), which
      is what PR #163 changes. Still to check: slow pushes at 25 to 50 percent
      move smoothly, and nudge clicks and scrolls are unchanged at any speed.
- [ ] Cursor jump and held clicks with nudge clicks on (PR #163): Marshall tried
      it on 2026-12-20 and finds the lower exit threshold (0.4) too sensitive;
      the default to ship is still to be settled.
- [ ] Per-axis gain and inversion.
- [ ] Tremor filter, default off (D8).
- [ ] Profiles.
- [ ] Migration code for the settings schema (PER-3) when the first schema bump
      happens. The `schema=1` key is already written; a bump is a MAJOR bump.
- [ ] On-device calibration gesture (CAL-2).
- [ ] Console-driven capture calibration: the page shows the live reading and
      the user presses "set center" and "set <edge>" while holding the stick
      there, at their own pace, instead of the timed 2 s sweep with invisible
      prompts. Fields stay editable afterwards and the usable-range rule from
      D26 still applies. Needs one new protocol message for a live reading.
      Proposed by Marshall on 2026-10-25 after a stick with a noise-sized
      range pinned X at 0.99 and held the right button.
- [ ] Wire the unused TMAG5273 registers that the driver already models:
      `INT_CONFIG_1` (data-ready interrupt, SEN-4), `MAG_OFFSET_CONFIG_1/2`,
      `MAG_GAIN_CONFIG`.

## USB and dependencies (M3, v0.3.0)

- [ ] Composite HID descriptor, gamepad and mouse on one interface (D2, D3).
      Removes the reboot on mode switch.
- [ ] 1 ms poll interval (OUT-5), after the loop-timing measurement above.
- [ ] Own USB PID; the current pair is borrowed. Read
      [compliance.md](docs/compliance.md) first.

## Hardware and documentation (M1 and M4)

- [ ] Measure and publish actuation force and throw. Highest-value open item;
      not blocked by firmware. Closes #3.
- [ ] Write the force-measurement protocol (HW-2, HW-2a).
- [ ] Publish editable CAD, PCB, wiring and a BOM. Closes #4.
- [ ] Print-tolerance guidance against the force budget (HW-9).
- [ ] Reconcile `docs/status.md` with the code after each milestone. It lags.

## Tests and tooling

- [ ] Hardware-in-the-loop tests: none exist. Decide whether a bench rig is
      worth it before M3's enumeration changes.
- [ ] Host tests do not cover the concurrent `save_to_flash` writers or the
      recalibration race against the control loop; both need a scheduler.

## Decisions needed (maintainers, not pull requests)

- [ ] Compete with Willow or collaborate.
- [ ] Is a browser-based configuration page reachable for every user (D11)? If
      not, the stick-gesture mode toggle comes back.
- [ ] Print tolerance versus force budget (HW-9).
- [ ] Where internal planning lives. There is no private admin repository for
      this project yet, so this file holds only engineering tasks.
