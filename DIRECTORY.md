# Directory map

Where everything in this repository lives and what it is for. The
[README](README.md#repository-layout) has a short version; this file lists
every directory and the files that matter in each.

Generated build output (`build/`, `build-host/`, `managed_components/`,
`sdkconfig`) is not tracked and is not listed here.

## Top level

| Path | What it is |
|---|---|
| [README.md](README.md) | Project overview, building, flashing, the calibration console, updates |
| [DIRECTORY.md](DIRECTORY.md) | This map |
| [AGENTS.md](AGENTS.md) | Conventions and commands for AI coding agents working in the repo |
| [CONTRIBUTING.md](CONTRIBUTING.md) | How to contribute, toolchain setup, tests, pull requests |
| [CHANGELOG.md](CHANGELOG.md) | User-facing changes per release (Keep a Changelog style) |
| [ROADMAP.md](ROADMAP.md) | Planned milestones in dependency order, and the decisions that shape them |
| [TODO.md](TODO.md) | The maintainers' working task list behind the roadmap |
| [SECURITY.md](SECURITY.md) | How to report a vulnerability, and what is in scope |
| [SUPPORT.md](SUPPORT.md) | Where to ask for help |
| [CODE_OF_CONDUCT.md](CODE_OF_CONDUCT.md) | Community code of conduct |
| [LICENSE](LICENSE) | MIT license |
| [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) | Licenses of bundled and depended-on code |
| [CMakeLists.txt](CMakeLists.txt) | ESP-IDF project file: the `COMPONENTS` list and the version string built from `version.txt` |
| [version.txt](version.txt) | Firmware `MAJOR.MINOR.PATCH`; release tags must match it |
| [partitions.csv](partitions.csv) | Flash layout: nvs, otadata, phy_init, two 1920 KB OTA app slots, 2 MB littlefs, 64 KB coredump |
| [sdkconfig.defaults](sdkconfig.defaults) | Project-wide ESP-IDF configuration (target ESP32-S3, rollback enabled, and so on) |
| [sdkconfig.no_ota](sdkconfig.no_ota) | Defaults fragment that turns off firmware updates over USB (`OMEGA_STICK_OTA`), used by the second CI build |
| [dependencies.lock](dependencies.lock) | Exact versions of the registry components (espp pinned at 1.3.8) |
| [suppressions.txt](suppressions.txt) | cppcheck suppressions used by the static analysis job |
| [.clang-format](.clang-format) | C++ formatting rules (format with clang-format 14) |
| [.clangd](.clangd) | Editor language-server settings |
| [.pre-commit-config.yaml](.pre-commit-config.yaml) | Pre-commit hooks (clang-format on commit) |
| [.gitattributes](.gitattributes) | Line-ending normalization (LF in the repository) |
| [.git-blame-ignore-revs](.git-blame-ignore-revs) | Bulk formatting commits for `git blame` to skip |
| [.gitignore](.gitignore) | Ignored build output and local files |
| [.gitleaks.toml](.gitleaks.toml) | gitleaks configuration: the default rules plus an allowlist for published test vectors |

## Firmware

### `main/`

The application entry point. It brings up the sensor, loads calibration,
starts USB, and runs the polling loop that drives the control core.

| Path | What it is |
|---|---|
| [main/main.cpp](main/main.cpp) | Sensor bring-up, calibration, USB setup, console wiring, and thin adapters around `omega_control` |
| [main/CMakeLists.txt](main/CMakeLists.txt) | Component registration, and the littlefs image built from `files/` |
| [main/Kconfig.projbuild](main/Kconfig.projbuild) | `OMEGA_STICK_BOOT_FLASH_WINDOW_S`, the optional boot delay before USB starts |
| [main/idf_component.yml](main/idf_component.yml) | Registry dependencies (espp components, TinyUSB) |

### `components/`

Local ESP-IDF components. A new one must also be added to `COMPONENTS` in the
top-level `CMakeLists.txt`.

| Path | What it is |
|---|---|
| [components/tmag5273/](components/tmag5273/) | Driver for the TMAG5273 Hall-effect sensor |
| [components/hid-rp-mouse/](components/hid-rp-mouse/) | HID mouse report descriptor and input report |
| [components/xac/](components/xac/) | Xbox Adaptive Controller gamepad report |
| [components/omega_control/](components/omega_control/) | Pure, host-tested control-loop logic: nudge clicks, drift correction, sensor faults, the output hold during updates, and the recalibration gate |
| [components/omega_calibration/](components/omega_calibration/) | Calibration maths, persisted settings, the USB console protocol, the firmware health check, the reset log, and the browser console. See its [README](components/omega_calibration/README.md) |

Inside `components/omega_calibration/`:

| Path | What it is |
|---|---|
| `include/omega_calibration.hpp` | Center and range calibration maths, and the deadzone limits |
| `include/omega_store.hpp` | `OmegaStore`: calibration and settings files on littlefs |
| `include/calibration_service.hpp` | `CalibrationService`: the framed request/reply protocol the console talks to, including firmware updates |
| `include/firmware_health_check.hpp` | Confirms a newly installed image, or rolls it back |
| `include/reset_log.hpp` | Persistent log of recent resets, used for crash-loop detection |
| `web/calibration_console.html` | The calibration console: one standalone page, opened from disk or from the Pages site |
| `web/omega_protocol.js` | The console's pure protocol and update logic. A verbatim copy lives inside the HTML |

### `files/`

Source directory for the littlefs image flashed with the app. It is empty
apart from `.gitkeep`; calibration and settings files are written at runtime.

## Simulator

`omega_sim` runs the real calibration, console, update and control-loop code on
the desktop around a simulated sensor, so the console can be used with no
stick attached. The contract is [docs/simulator.md](docs/simulator.md); how to
build and run it is in [sim/README.md](sim/README.md).

| Path | What it is |
|---|---|
| [sim/src/](sim/src/) | The simulator: firmware state, simulated stick and TMAG5273, clock, script runner, and the localhost WebSocket server the console connects to |
| [sim/stubs/](sim/stubs/) | Desktop stand-ins for the ESP OTA headers, backed by a two-slot fake flash |
| [sim/scenarios/](sim/scenarios/) | Scripted runs (calibration, deadzone limits, updates and rollback, faults, mode switch) that CI runs headless |
| [sim/tests/](sim/tests/) | Unit tests for the simulator's JSON, script, firmware and WebSocket code |
| [cmake/omega_host.cmake](cmake/omega_host.cmake) | Shared desktop build of espp and the local components, used by `tests/host/` and `sim/` |

## Web and releases

| Path | What it is |
|---|---|
| [site/](site/) | GitHub Pages site published with each full release: `index.html` (landing page), `flash.html` (first flash and recovery with ESP Web Tools), `site.css`, `console-sw.js` (offline service worker for the console) |
| [scripts/release_feed.mjs](scripts/release_feed.mjs) | Builds `latest.json`, `manifest.json` and `SHA256SUMS` for the Pages site |
| [scripts/release_signoff.mjs](scripts/release_signoff.mjs) | Checks and records a release's files for sign-off: preflight, embedded version, draft notes and the check at publish |
| [scripts/assemble_site.mjs](scripts/assemble_site.mjs) | Builds the Pages site for a release tag from the tag's source tree and the files attached to the release, after checking them |
| [scripts/verify_site.mjs](scripts/verify_site.mjs) | After a Pages deploy, checks that the live site serves every file of the assembled site byte for byte |
| [scripts/fuzz_seeds.mjs](scripts/fuzz_seeds.mjs) | Regenerates the golden-derived fuzz seeds in `tests/fuzz/corpus/` from the golden frames (`--check` to verify) |

The Pages site itself is assembled in CI. It also carries a copy of the
console and the firmware files; see
[docs/firmware-updates.md](docs/firmware-updates.md#releases-and-the-pages-site).

## Tests

| Path | What it is |
|---|---|
| [tests/host/](tests/host/) | Desktop C++ unit tests that build the real espp code (no hardware). Stubs exist only for the OTA headers, in `stubs/`. See its [README](tests/host/README.md) |
| [tests/web/](tests/web/) | Node tests for the console's protocol, update and release-feed logic, the simulator transport (against a mock sim in `mock_sim.mjs`), and the check that the HTML's inline copy matches `omega_protocol.js`. See its [README](tests/web/README.md) |
| [tests/protocol/golden_frames.json](tests/protocol/golden_frames.json) | Frames generated by the C++ service and checked by both the host and the web tests |
| [tests/fuzz/](tests/fuzz/) | libFuzzer harness for the frame parser, with a seed corpus in `corpus/` and a replay driver (`replay_main.cpp`) that ctest runs on every compiler. See its [README](tests/fuzz/README.md) |
| [tests/e2e/](tests/e2e/) | End-to-end check: the console in headless Chrome against a running `omega_sim`, run by `e2e_tests.yml` and by hand. See its [README](tests/e2e/README.md) |

## Documentation

| Path | What it is |
|---|---|
| [docs/PRD.md](docs/PRD.md) | Product requirements document |
| [docs/requirements.md](docs/requirements.md) | Numbered requirements |
| [docs/decisions.md](docs/decisions.md) | Decision log (D1 onward) with the reasoning behind each choice |
| [docs/firmware-updates.md](docs/firmware-updates.md) | Update paths, the console update flow, rollback, versioning, releases and the Pages site |
| [docs/simulator.md](docs/simulator.md) | The simulator's specification: WebSocket messages, controls, script format and limits |
| [docs/status.md](docs/status.md) | What is implemented, what is tested, and what is still open |
| [docs/compliance.md](docs/compliance.md) | Regulatory and compliance notes |
| [docs/research/](docs/research/) | Point-in-time research notes. Not kept up to date |

## Hardware and brand

| Path | What it is |
|---|---|
| [models/](models/) | STL files for the printed parts: joystick, magnet and sensor holders, QT Py holder, sockets, topper; their Fusion 360 source `omega_stick.f3d`; licensed CERN-OHL-P-2.0 ([LICENSE](models/LICENSE)) |
| [assets/logo/](assets/logo/) | Logo, wordmark and scene artwork, with the scripts that generate them. See its [README](assets/logo/README.md) |

## GitHub configuration

| Path | What it is |
|---|---|
| [.github/workflows/build.yml](.github/workflows/build.yml) | Firmware build on pull requests |
| [.github/workflows/package_main.yml](.github/workflows/package_main.yml) | Builds `main` for CI artifacts: firmware, the merged full-flash image and packaged programmers |
| [.github/workflows/release_prepare.yml](.github/workflows/release_prepare.yml) | "Prepare release" (run by hand on `main`): builds and creates a draft release with every file, a test checklist and a sign-off marker |
| [.github/workflows/release_publish.yml](.github/workflows/release_publish.yml) | "Publish release" (run by hand after testing the draft): checks the draft against the sign-off, publishes it and deploys the Pages site |
| [.github/workflows/pages_next.yml](.github/workflows/pages_next.yml) | "Update development console": on a push to `main` that changes the console, redeploys the newest full release with a fresh `/next/` |
| [.github/workflows/pages_redeploy.yml](.github/workflows/pages_redeploy.yml) | "Redeploy Pages site" (run by hand): puts an earlier full release back on Pages; on pull requests that touch the deploy tooling it rebuilds the oldest and newest full release without deploying |
| [.github/actions/deploy-site/](.github/actions/deploy-site/action.yml) | Composite action every Pages deploy goes through: checks the release's sign-off, assembles the site with `assemble_site.mjs`, deploys it and checks it live |
| [.github/workflows/size_delta.yml](.github/workflows/size_delta.yml) | Firmware size report on pull requests |
| [.github/workflows/static_analysis.yml](.github/workflows/static_analysis.yml) | cppcheck |
| [.github/workflows/security.yml](.github/workflows/security.yml) | gitleaks secret scan and zizmor workflow audit |
| [.github/workflows/host_tests.yml](.github/workflows/host_tests.yml) | Host tests with gcc, clang (sanitizers) and MSVC, on pull requests |
| [.github/workflows/web_tests.yml](.github/workflows/web_tests.yml) | Node tests for the console |
| [.github/workflows/fuzz.yml](.github/workflows/fuzz.yml) | Frame parser fuzzing, per pull request and nightly |
| [.github/workflows/e2e_tests.yml](.github/workflows/e2e_tests.yml) | The console against the simulator in headless Chrome, on pull requests |
| [.github/ISSUE_TEMPLATE/](.github/ISSUE_TEMPLATE/) | Bug report, feature request and accessibility feedback forms |
| [.github/pull_request_template.md](.github/pull_request_template.md) | Pull request checklist |
| [.github/CODEOWNERS](.github/CODEOWNERS) | Default reviewers |
| [.github/dependabot.yml](.github/dependabot.yml) | Dependency update schedule for GitHub Actions |
