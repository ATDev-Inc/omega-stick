#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <optional>
#include <string>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "file_system.hpp"
#include "joystick.hpp"
#include "logger.hpp"

namespace espp {

/// Runs center + range calibration for a 2-axis analog stick (e.g. a
/// TMAG5273-based joystick) and produces the parameters needed to build an
/// espp::Joystick.
class OmegaCalibration {
public:
  /// Writes a file atomically: `write` fills a temporary sibling (path + ".tmp"),
  /// which is flushed, checked and renamed over `path`. A reset or power loss
  /// mid-save leaves the previous complete file in place instead of a
  /// truncated or empty one (opening `path` itself with trunc would empty it
  /// at once; LittleFS syncs the truncation immediately). Same approach as
  /// ResetLog::save(): LittleFS replaces an existing destination atomically,
  /// and if the filesystem refuses, the old file is removed and the rename
  /// retried. On failure the temporary file is removed and ec is set.
  static bool write_file_atomically(const std::filesystem::path &path, std::error_code &ec,
                                    const std::function<void(std::ostream &)> &write) {
    ec.clear();
    std::filesystem::path temp = path;
    temp += ".tmp";
    bool written = false;
    {
      std::ofstream out(temp, std::ios::out | std::ios::trunc);
      if (!out.is_open()) {
        ec = make_error_code(Error::file_open_failed);
        return false;
      }
      write(out);
      out.flush();
      if (out) {
        out.close();
        written = !out.fail();
      }
    }
    if (!written) {
      // Removed after the stream is closed; some filesystems refuse to delete
      // an open file.
      ec = make_error_code(Error::file_write_failed);
      std::error_code remove_ec;
      std::filesystem::remove(temp, remove_ec);
      return false;
    }

    std::error_code rename_ec;
    std::filesystem::rename(temp, path, rename_ec);
    std::error_code exists_ec;
    if (rename_ec && std::filesystem::exists(temp, exists_ec)) {
      // Only when the complete temp file is still there: if it is gone, the
      // destination may be another writer's good copy and must not be removed.
      std::error_code remove_ec;
      std::filesystem::remove(path, remove_ec);
      std::filesystem::rename(temp, path, rename_ec);
    }
    if (rename_ec) {
      ec = rename_ec;
      std::error_code remove_ec;
      std::filesystem::remove(temp, remove_ec);
      return false;
    }
    return true;
  }

  // --------------------------------------------------------------------------
  // Tunables
  // --------------------------------------------------------------------------

  static constexpr int CENTER_SAMPLES = 200;

  static constexpr int RANGE_SECTORS = 32;

  // Center calibration: 99% of observed center movement must fall inside the
  // deadzone.
  static constexpr float CENTER_PERCENTILE = 0.99f;

  // Add 10% margin to measured center noise.
  static constexpr float CENTER_MARGIN = 1.50f;

  // Don't allow a calibration accident to create a huge deadzone.
  static constexpr float MAX_CENTER_DEADZONE = 0.5f;

  // Use the 10th percentile of reachable sector radii as the "reliable" edge,
  // so one bad direction can't wreck the whole calibration and one unusually
  // good direction can't make us assume every direction reaches that far.
  static constexpr float RANGE_PERCENTILE = 0.10f;

  static constexpr float MAX_RANGE_DEADZONE = 0.10f;

  // Bounds on the nudge time (the window over which the enter threshold's
  // delta is measured). 10 ms is the console's smallest step and one control
  // loop poll: with 0 a single noisy sample could fire a nudge click. 1000 ms
  // is the most the control loop will use; a larger value would silently
  // disable nudging. Enforced by SET_NUDGE_SETTINGS and by
  // DeviceSettings::load().
  static constexpr std::chrono::milliseconds MIN_NUDGE_TIME{10};
  static constexpr std::chrono::milliseconds MAX_NUDGE_TIME{1000};

  // Require coverage of at least half the angular sectors before trusting
  // the range calibration.
  static constexpr int MIN_COVERED_SECTORS = RANGE_SECTORS / 2;

  // A calibration is usable only if its usable radius is at least this many
  // times its center noise radius (check_usable()). The auto center deadzone
  // is noise_radius * CENTER_MARGIN / usable_radius, capped at
  // MAX_CENTER_DEADZONE, so below CENTER_MARGIN / MAX_CENTER_DEADZONE (3.0)
  // the cap stops the deadzone short of the noise and the resting stick moves
  // the cursor. A sweep of a stick nobody moved passes MIN_COVERED_SECTORS
  // (noise points every way) but lands below 1: the board that prompted this
  // saved usable 0.049 to 0.060 against noise 0.074 to 0.086. A real sweep is
  // far above 3 (the host-test fixture is about 49, a simulator sweep about
  // 220).
  static constexpr float MIN_USABLE_TO_NOISE_RATIO = CENTER_MARGIN / MAX_CENTER_DEADZONE;
  /// Slack applied by load() (relative to the ratio): the saved file keeps six
  /// significant digits, which can move a threshold result by about 1e-5, so
  /// 1e-3 is generous without admitting a genuinely unusable calibration.
  static constexpr float LOAD_RATIO_TOLERANCE = 1e-3f;

  static constexpr auto SETTLE_DELAY = std::chrono::seconds(5);
  static constexpr auto SAMPLE_DELAY = std::chrono::milliseconds(10);

  // The range sweep (range_calibration()) is open-ended: it samples every
  // SAMPLE_DELAY until the stick has covered the circle and come back, the
  // caller asks it to finish (Config::finish_requested), or RANGE_TIMEOUT.
  // Time is counted in requested sleeps, not read from a clock.
  //
  // A sample counts towards its sector's coverage only when its radius is
  // above the noise floor, MIN_USABLE_TO_NOISE_RATIO * the center noise
  // radius (the same 3x floor check_usable() applies), so a resting stick
  // covers nothing. A sector is covered once RANGE_SECTOR_MIN_SAMPLES such
  // samples have landed in it.
  static constexpr int RANGE_SECTOR_MIN_SAMPLES = 3;
  // The sweep never finishes by itself before this many valid samples (2 s
  // of sampling), however fast the circle was.
  static constexpr int RANGE_MIN_SAMPLES = 200;
  // Once every sector is covered, the sweep ends when the stick has stayed
  // within the noise floor of the center (released) for this long.
  static constexpr auto RANGE_RETURN_HOLD = std::chrono::milliseconds(500);
  // Upper bound on the sweep. A sweep that times out is still evaluated
  // (MIN_COVERED_SECTORS, check_usable()) rather than failed outright.
  static constexpr auto RANGE_TIMEOUT = std::chrono::seconds(90);

  // With a progress callback (Config::progress), progress is reported at
  // every stage change and then at least this often (counted in sleeps).
  // Settle pauses are then slept in slices of this length, so countdowns tick.
  static constexpr auto PROGRESS_PERIOD = std::chrono::milliseconds(50);

  static_assert(RANGE_SECTORS <= 32, "Progress::covered_mask is a 32-bit mask");

  // --------------------------------------------------------------------------
  // Types
  // --------------------------------------------------------------------------

  /// Rejects isolated single-sample outliers (an I2C glitch, a moment of EMI)
  /// from a noisy stream without touching genuine sustained values. Used
  /// during calibration sampling, and available for the runtime read stream
  /// too. A real stick motion changes smoothly across several consecutive
  /// samples; a glitch is a single spike, so the median of the last three
  /// readings passes real motion through unchanged while dropping the spike.
  class MedianFilter3 {
  public:
    float update(float value) {
      history_[index_] = value;
      index_ = (index_ + 1) % 3;
      if (count_ < 3) {
        ++count_;
        return value; // not enough history yet; pass through unfiltered
      }
      const float a = history_[0];
      const float b = history_[1];
      const float c = history_[2];
      // Median of three, without needing a full sort.
      return std::max(std::min(a, b), std::min(std::max(a, b), c));
    }

    void reset() {
      count_ = 0;
      index_ = 0;
    }

  private:
    float history_[3]{0.0f, 0.0f, 0.0f};
    int index_{0};
    int count_{0};
  };

  /// Reads the raw (uncalibrated) magnetic x/y for the joystick. Returns
  /// false if the read failed (e.g. I2C error) so the sample can be skipped.
  using ReadFunction = std::function<bool(float *x, float *y)>;

  /// Called with human-readable progress/instruction messages
  /// (e.g. "Release the joystick completely."). Defaults to using the
  /// logger at INFO level.
  using MessageFunction = std::function<void(const std::string &)>;

  /// Blocks the calling task for the given duration. Defaults to
  /// std::this_thread::sleep_for; tests inject a no-op so calibration runs
  /// instantly.
  using SleepFunction = std::function<void(std::chrono::milliseconds)>;

  /// Where a calibration run is. The values are the console protocol's
  /// CALIBRATION_PROGRESS stage byte (calibration_service.hpp), so never
  /// renumber them. LIVE is not a sweep stage: it marks a live-position
  /// report sent outside a sweep.
  enum class Stage : uint8_t {
    LIVE = 0,
    CENTER_SETTLE = 1,  ///< "Release the joystick": SETTLE_DELAY
    CENTER_MEASURE = 2, ///< CENTER_SAMPLES samples of the resting position
    NOISE_SETTLE = 3,   ///< SETTLE_DELAY before the noise measurement
    NOISE_MEASURE = 4,  ///< CENTER_SAMPLES samples of the center noise
    RANGE_PREPARE = 5,  ///< "Move the joystick ... circle": SETTLE_DELAY
    RANGE_SWEEP = 6,    ///< open-ended sampling (see RANGE_TIMEOUT)
    FINISHING = 7,      ///< sampling stopped; the sweep is being evaluated
  };

  /// One progress report, the fields of a CALIBRATION_PROGRESS frame. Values
  /// are raw sensor units. Fields a stage has not produced yet are 0, and the
  /// *_valid flags say which ones mean something.
  struct Progress {
    Stage stage{Stage::LIVE};
    bool raw_valid{false};         ///< the latest read succeeded: raw_x/raw_y are meaningful
    bool center_valid{false};      ///< center_x/center_y/noise_radius are meaningful
    bool coverage_complete{false}; ///< every sector is covered
    bool finish_available{false};  ///< a finish request would be honoured now
    uint32_t stage_elapsed_ms{0};  ///< time in this stage (sum of requested sleeps)
    uint32_t stage_total_ms{0};    ///< the stage's planned length; 0 = open-ended
    float raw_x{0.0f}, raw_y{0.0f};
    float center_x{0.0f}, center_y{0.0f}, noise_radius{0.0f};
    /// Axis extremes relative to the center; 0 until the range sweep has samples.
    float min_x{0.0f}, max_x{0.0f}, min_y{0.0f}, max_y{0.0f};
    uint32_t covered_mask{0}; ///< bit i set: sector i is covered (RANGE_SECTOR_MIN_SAMPLES)
    std::array<float, RANGE_SECTORS> sector_max_radius{}; ///< 0 = no sample yet
    /// Stage 0 only: output_x/output_y are meaningful (see MappedOutput).
    bool output_valid{false};
    /// The live calibration's mapped stick position, normalized [-1, +1]:
    /// the same values the control loop acts on. Not raw sensor units.
    float output_x{0.0f}, output_y{0.0f};
  };

  /// A mapped (calibrated, deadzoned) stick position, normalized [-1, +1],
  /// as espp::Joystick::x()/y() return it.
  struct MappedOutput {
    float x{0.0f}, y{0.0f};
  };

  /// Receives progress reports (see Config::progress).
  using ProgressFunction = std::function<void(const Progress &)>;

  /// Polled once per sample during the range sweep; returning true ends the
  /// sweep early and evaluates what it has. A true return is consumed.
  using FinishPollFunction = std::function<bool()>;

  struct Config {
    ReadFunction read;                 ///< Required.
    MessageFunction message = nullptr; ///< Optional; defaults to logger_.
    SleepFunction sleep = nullptr;     ///< Optional; defaults to std::this_thread::sleep_for.
    /// Optional: called at every stage change and at least every
    /// PROGRESS_PERIOD while a stage runs. With it set, settle pauses are
    /// slept in PROGRESS_PERIOD slices and the sensor is read once per slice
    /// so raw_x/raw_y stay live (those reads do not enter the calibration).
    /// Runs on the calibrating task, so it must not block for long.
    ProgressFunction progress = nullptr;
    /// Optional: lets the caller end the range sweep early (a "Done" button).
    FinishPollFunction finish_requested = nullptr;
    espp::Logger::Verbosity verbosity{espp::Logger::Verbosity::INFO};
  };

  struct CenterResult {
    float center_x{0.0f};
    float center_y{0.0f};
    float noise_radius{0.0f}; ///< 99th-percentile radius of center noise.
    float deadzone{0.0f};     ///< Normalized [0, MAX_CENTER_DEADZONE].

    // Manual per-axis trim added on top of the measured center. Intended
    // for compensating mechanical alignment issues an automatic
    // calibration sweep can't characterize by itself -- an off-center
    // magnet, a sensor that isn't perfectly perpendicular to the stick's
    // true axes, and so on -- without needing to touch the hardware.
    // Independent of, and unaffected by, recalibration or drift
    // correction; set via set_manual_offset() / adjust_manual_offset().
    // In the same raw sensor units as the calibration itself. Defaults to
    // zero (no adjustment).
    float manual_offset_x{0.0f};
    float manual_offset_y{0.0f};

    /// The center actually used when building or updating a Joystick: the
    /// measured center plus whatever manual trim has been set.
    float effective_center_x() const { return center_x + manual_offset_x; }
    float effective_center_y() const { return center_y + manual_offset_y; }
  };

  struct RangeResult {
    float min_x{0.0f}, max_x{0.0f};
    float min_y{0.0f}, max_y{0.0f};
    float usable_radius{0.0f};         ///< Conservative (weakest-axis) radius.
    float reliable_max_radius{0.0f};   ///< 10th-percentile sector radius.
    float normalized_max_radius{0.0f}; ///< reliable_max_radius / usable_radius.
    float deadzone{0.0f};              ///< Normalized [0, MAX_RANGE_DEADZONE].
    std::vector<float> sector_max_radius;
    /// True when this reach came from self-calibration (D27) and goes on
    /// learning from use. A console sweep's reach is false: it stays as the
    /// user left it (AutoCalibrator::learn() leaves it alone).
    bool self_calibrated{false};
  };

  /// A stage-0 (LIVE) report of a raw reading taken outside a sweep, for a
  /// live position display. `center`, when given, is the live calibration:
  /// its effective center (measured center plus manual offset) and noise
  /// radius are reported with center_valid set. `output`, when given with a
  /// valid read, is the live calibration's mapped position, reported with
  /// output_valid set; pass it only once the stick has a usable calibration.
  static Progress live_progress(bool raw_valid, float raw_x, float raw_y,
                                const CenterResult *center = nullptr,
                                const MappedOutput *output = nullptr) {
    Progress p;
    p.stage = Stage::LIVE;
    p.raw_valid = raw_valid;
    if (raw_valid) {
      p.raw_x = raw_x;
      p.raw_y = raw_y;
      if (output) {
        p.output_valid = true;
        p.output_x = output->x;
        p.output_y = output->y;
      }
    }
    if (center) {
      p.center_valid = true;
      p.center_x = center->effective_center_x();
      p.center_y = center->effective_center_y();
      p.noise_radius = center->noise_radius;
    }
    return p;
  }

  /// Which USB HID device the stick currently drives. Persisted and
  /// live-adjustable via DeviceSettings, so the firmware doesn't need a
  /// reflash to switch between the two.
  enum class InputMode : uint8_t { MOUSE = 0, XAC = 1 };

  /// Live-tunable device settings that sit alongside (but are distinct
  /// from) the CenterResult/RangeResult produced by an interactive
  /// calibration sweep. Unlike center/range, these are meant to be edited
  /// directly -- e.g. from a console/browser UI -- rather than measured,
  /// so they're saved to their own file (see default_path()) and can be
  /// changed live without re-running center_calibration()/range_calibration().
  struct DeviceSettings {
    // ------------------------------------------------------------------
    // Manual deadzone overrides
    // ------------------------------------------------------------------
    // CenterResult::deadzone and RangeResult::deadzone are derived from the
    // calibration sweep. These let a live UI override either one directly
    // (e.g. "the auto center deadzone still feels twitchy, bump it up") --
    // std::nullopt means "use the calibration-derived value as-is".
    std::optional<float> manual_center_deadzone;
    std::optional<float> manual_range_deadzone;

    /// The center deadzone actually used at runtime: manual_center_deadzone
    /// if set, otherwise the calibration-derived center.deadzone.
    float effective_center_deadzone(const CenterResult &center) const {
      return manual_center_deadzone.value_or(center.deadzone);
    }

    /// The range deadzone actually used at runtime: manual_range_deadzone
    /// if set, otherwise the calibration-derived range.deadzone.
    float effective_range_deadzone(const RangeResult &range) const {
      return manual_range_deadzone.value_or(range.deadzone);
    }

    // ------------------------------------------------------------------
    // Nudge-click tuning
    // ------------------------------------------------------------------
    // "Nudging" is pushing the stick, off-center, past a distance
    // threshold in one of the four cardinal directions to drive a click or
    // scroll instead of cursor movement (see the nudge-click feature in
    // main.cpp) -- there is no physical switch, this is purely how far/how
    // long the stick has been pushed.

    /// How much the stick's magnitude must RISE within nudge_hold_time before
    /// a nudge is recognized ("nudge enter threshold" / distance threshold).
    /// This is a DELTA (current magnitude minus the magnitude the fast rise
    /// started from), not an absolute position. It is checked on every poll
    /// (see mouse_step in omega_control.hpp).
    float nudge_distance_threshold{0.5f};

    /// Absolute normalized magnitude the stick must fall back to (or below)
    /// before a held nudge is released ("nudge exit threshold"). Unlike
    /// nudge_distance_threshold this IS an absolute position, not a delta --
    /// tune it against real-hardware testing rather than assuming it should
    /// be small; a held nudge is meant to persist for as long as the stick
    /// stays meaningfully deflected. It is first checked once the nudge has
    /// lasted nudge_hold_time, so a nudge that never goes past it is one
    /// click of that length. After the release the cursor stays still until
    /// the stick is back at rest.
    float nudge_exit_threshold{0.8f};

    /// The time limit within which the magnitude must rise by
    /// nudge_distance_threshold ("nudge time"), and the shortest a nudge
    /// click lasts. While a fast rise might still become a nudge, cursor
    /// movement is withheld for at most this long. The control loop clamps
    /// it to omega_control::NUDGE_MIN_TIME..NUDGE_MAX_TIME.
    std::chrono::milliseconds nudge_hold_time{100};

    /// Master switch for nudge clicks. When false the control loop never
    /// starts a nudge and releases one that is held, so the stick only moves
    /// the cursor; the three tuning values above are kept as they are.
    /// Off by default: a fresh board (no settings file) does not click on a
    /// nudge until the user turns it on. A saved file from before the switch
    /// existed has no key and loads as on (see load()).
    bool nudge_enabled{false};

    // ------------------------------------------------------------------
    // Input mode
    // ------------------------------------------------------------------
    InputMode input_mode{InputMode::MOUSE};

    // ------------------------------------------------------------------
    // Persistence
    // ------------------------------------------------------------------

    /// Convenience: builds a path for the settings file under espp's
    /// mounted file system root (e.g. "/littlefs/omega_settings.cfg").
    /// Deliberately a different file from OmegaCalibration::default_path()
    /// (the calibration file): settings are user-tuned and change far more
    /// often than a calibration sweep's raw center/range measurements, so
    /// keeping them separate means a settings change never risks touching
    /// (or being confused for) the calibration data, and vice versa.
    static std::filesystem::path default_path(const std::string &filename = "omega_settings.cfg") {
      return espp::FileSystem::get().get_root_path() / filename;
    }

    /// Saves settings to a simple "key=value" text file (same format as
    /// OmegaCalibration::save()) at the given path. Atomically replaces any
    /// existing file at that path. An unset manual_*_deadzone override is simply
    /// omitted from the file, so load() correctly restores it as nullopt.
    static bool save(const DeviceSettings &settings, const std::filesystem::path &path,
                     std::error_code &ec) {
      ec.clear();

      return write_file_atomically(path, ec, [&](std::ostream &out) {
        out << "schema=" << SETTINGS_SCHEMA_VERSION << "\n";
        if (settings.manual_center_deadzone) {
          out << "manual_center_deadzone=" << *settings.manual_center_deadzone << "\n";
        }
        if (settings.manual_range_deadzone) {
          out << "manual_range_deadzone=" << *settings.manual_range_deadzone << "\n";
        }
        out << "nudge_distance_threshold=" << settings.nudge_distance_threshold << "\n";
        out << "nudge_exit_threshold=" << settings.nudge_exit_threshold << "\n";
        out << "nudge_hold_time_ms=" << static_cast<float>(settings.nudge_hold_time.count())
            << "\n";
        out << "nudge_enabled=" << (settings.nudge_enabled ? 1 : 0) << "\n";
        out << "input_mode=" << static_cast<float>(static_cast<uint8_t>(settings.input_mode))
            << "\n";
      });
    }

    /// Loads settings previously written by save(). Every field is
    /// optional in the file (unlike OmegaCalibration::load(), which
    /// requires its core fields): a missing manual_*_deadzone key means
    /// "no override" (nullopt), and a missing nudge/mode key falls back to
    /// that field's default -- so a settings file from an older firmware
    /// version, or a hand-written partial file, still loads cleanly.
    /// Returns false (with ec set) only if the file can't be opened or
    /// contains an unparseable line.
    static bool load(DeviceSettings &settings, const std::filesystem::path &path,
                     std::error_code &ec) {
      ec.clear();

      std::ifstream in(path);
      if (!in.is_open()) {
        ec = make_error_code(Error::file_open_failed);
        return false;
      }

      std::unordered_map<std::string, float> values;
      std::string line;
      while (std::getline(in, line)) {
        const auto eq = line.find('=');
        if (eq == std::string::npos) {
          continue;
        }
        const std::string key = line.substr(0, eq);
        const std::string value_str = line.substr(eq + 1);

        char *parse_end = nullptr;
        const float value = std::strtof(value_str.c_str(), &parse_end);
        if (parse_end == value_str.c_str()) {
          ec = make_error_code(Error::file_parse_failed);
          return false;
        }
        values[key] = value;
      }
      if (!check_schema(values, SETTINGS_SCHEMA_VERSION, SETTINGS_SCHEMA_VERSION, ec)) {
        return false;
      }

      // Each value is checked against the range the console protocol enforces
      // for that setting. A bad value (NaN, infinite, out of range) falls back
      // to that key's default and leaves the other keys as loaded. Floats are
      // never cast to an integer type before the range check (that would be
      // undefined behaviour for NaN, infinity or a huge value).
      const auto in_range = [](float v, float lo, float hi) {
        return std::isfinite(v) && v >= lo && v <= hi;
      };
      const auto get = [&](const char *key, float lo, float hi) -> std::optional<float> {
        const auto it = values.find(key);
        if (it == values.end() || !in_range(it->second, lo, hi)) {
          return std::nullopt;
        }
        return it->second;
      };
      const DeviceSettings defaults{};

      // A bad override means "no override", the same as a missing key.
      settings.manual_center_deadzone = get("manual_center_deadzone", 0.0f, MAX_CENTER_DEADZONE);
      settings.manual_range_deadzone = get("manual_range_deadzone", 0.0f, MAX_RANGE_DEADZONE);

      // Enter threshold is in (0, 1], exit threshold in [0, 1] (as SET_NUDGE_SETTINGS).
      const auto enter = get("nudge_distance_threshold", 0.0f, 1.0f);
      settings.nudge_distance_threshold =
          enter && *enter > 0.0f ? *enter : defaults.nudge_distance_threshold;
      settings.nudge_exit_threshold =
          get("nudge_exit_threshold", 0.0f, 1.0f).value_or(defaults.nudge_exit_threshold);
      // The nudge time. Too short, negative or not a number is unusable and
      // takes the default. Too long is a value earlier consoles accepted (up
      // to 2000 ms), so it is held at the maximum, the closest allowed setting,
      // instead of jumping to the much shorter default.
      const auto hold = values.find("nudge_hold_time_ms");
      if (hold == values.end() || !std::isfinite(hold->second) ||
          hold->second < static_cast<float>(MIN_NUDGE_TIME.count())) {
        settings.nudge_hold_time = defaults.nudge_hold_time;
      } else if (hold->second > static_cast<float>(MAX_NUDGE_TIME.count())) {
        settings.nudge_hold_time = MAX_NUDGE_TIME;
      } else {
        settings.nudge_hold_time = std::chrono::milliseconds(static_cast<long long>(hold->second));
      }

      // Asymmetric on purpose: a fresh board defaults to off (the member
      // initializer), but a file written by firmware older than the on/off
      // switch has no key and loads as on, because those sticks were already
      // clicking on nudges and an update must not change that silently. A
      // present but invalid value (the writer only produces 0 or 1) is
      // corrupt, so it takes the member default (off).
      if (const auto it = values.find("nudge_enabled"); it == values.end()) {
        settings.nudge_enabled = true;
      } else if (it->second == 0.0f || it->second == 1.0f) {
        settings.nudge_enabled = it->second == 1.0f;
      } else {
        settings.nudge_enabled = defaults.nudge_enabled;
      }

      // Only the defined modes (MOUSE = 0, XAC = 1, as SET_INPUT_MODE).
      const auto mode = get("input_mode", 0.0f, 1.0f);
      settings.input_mode = mode && *mode == std::floor(*mode)
                                ? static_cast<InputMode>(static_cast<uint8_t>(*mode))
                                : defaults.input_mode;
      return true;
    }
  };

  /// Errors this calibration routine can report.
  enum class Error {
    read_failure = 1,
    no_center_samples,
    no_center_noise_samples,
    no_range_samples,
    file_open_failed,
    file_write_failed,
    file_parse_failed,
    file_missing_field,
    unsupported_schema, ///< file written by newer firmware (schema above what this one reads)
    /// usable radius below MIN_USABLE_TO_NOISE_RATIO x center noise radius (check_usable())
    calibration_unusable,
    /// calibration file from older firmware, in raw mT rather than tilt angles
    /// (schema below CALIBRATION_SCHEMA_VERSION); it cannot be converted
    outdated_schema,
  };

  /// Schema versions written to the persisted files as `schema=N`, each the
  /// highest one this firmware can read. A file without the key is schema 1
  /// (every file written before the key existed). Bumping one is a MAJOR
  /// firmware bump if older firmware cannot read the result (PER-3).
  ///
  /// Calibration schema 2: positions are tilt angles in degrees (tilt_angles()),
  /// not raw mT. Schema 1 files are refused with Error::outdated_schema: they
  /// do not record the Z field, so they cannot be converted.
  static constexpr int CALIBRATION_SCHEMA_VERSION = 2;
  static constexpr int SETTINGS_SCHEMA_VERSION = 1;

  /// Checks the optional `schema` value parsed from a file against the
  /// versions this firmware reads, oldest to newest. Returns false with ec set
  /// when it is malformed, older than `oldest` or newer than `newest`.
  static bool check_schema(const std::unordered_map<std::string, float> &values, int oldest,
                           int newest, std::error_code &ec) {
    const auto it = values.find("schema");
    const float v = it == values.end() ? 1.0f : it->second; // no key: schema 1
    if (!std::isfinite(v) || v < 1.0f || v != std::floor(v)) {
      ec = make_error_code(Error::file_parse_failed);
      return false;
    }
    if (v > static_cast<float>(newest)) {
      ec = make_error_code(Error::unsupported_schema);
      return false;
    }
    if (v < static_cast<float>(oldest)) {
      ec = make_error_code(Error::outdated_schema);
      return false;
    }
    return true;
  }

  // --------------------------------------------------------------------------
  // Tilt angle input
  // --------------------------------------------------------------------------

  /// Smallest |Bz| (mT) tilt_angles() accepts. Below it the field's direction
  /// is lost in sensor noise (or the magnet is missing), so the reading is
  /// refused like a failed read instead of turning noise into large angles.
  static constexpr float MIN_TILT_FIELD_Z_MT = 2.0f;

  /// Converts a TMAG5273 field reading (mT) into the stick position the rest
  /// of the firmware works in: the tilt of the field at the sensor, per axis,
  /// in degrees, atan2(Bx, |Bz|) and atan2(By, |Bz|). A stronger or weaker
  /// magnet, or a different sensor gain, scales Bx, By and Bz together and
  /// leaves these angles unchanged, which raw Bx/By are not. |Bz| makes the
  /// magnet's polarity irrelevant. Returns false, leaving x_deg/y_deg
  /// untouched, when a value is not finite or |Bz| < MIN_TILT_FIELD_Z_MT.
  static bool tilt_angles(float bx, float by, float bz, float &x_deg, float &y_deg) {
    if (!std::isfinite(bx) || !std::isfinite(by) || !std::isfinite(bz)) {
      return false;
    }
    const float z = std::abs(bz);
    if (z < MIN_TILT_FIELD_Z_MT) {
      return false;
    }
    constexpr float kDegPerRad = 57.29577951308232f;
    x_deg = std::atan2(bx, z) * kDegPerRad;
    y_deg = std::atan2(by, z) * kDegPerRad;
    return true;
  }

  static const std::error_category &error_category() {
    static const struct Category : std::error_category {
      const char *name() const noexcept override { return "OmegaCalibration"; }
      std::string message(int ev) const override {
        switch (static_cast<Error>(ev)) {
        case Error::read_failure:
          return "sensor read failed";
        case Error::no_center_samples:
          return "no valid center samples";
        case Error::no_center_noise_samples:
          return "no valid center-noise samples";
        case Error::no_range_samples:
          return "insufficient angular coverage during range calibration";
        case Error::file_open_failed:
          return "failed to open file";
        case Error::file_write_failed:
          return "failed to write file";
        case Error::file_parse_failed:
          return "failed to parse file";
        case Error::file_missing_field:
          return "file is missing a required field";
        case Error::unsupported_schema:
          return "file was written by newer firmware (unsupported schema)";
        case Error::calibration_unusable:
          return "calibration unusable: the swept range is too small for the resting noise "
                 "(was the stick moved to its edges?)";
        case Error::outdated_schema:
          return "calibration was saved by older firmware in different units; "
                 "the stick needs calibrating again";
        default:
          return "unknown error";
        }
      }
    } category;
    return category;
  }

  static std::error_code make_error_code(Error e) {
    return {static_cast<int>(e), error_category()};
  }

  // --------------------------------------------------------------------------
  // Construction
  // --------------------------------------------------------------------------

  explicit OmegaCalibration(const Config &config)
      : read_(config.read)
      , message_(config.message)
      , sleep_(config.sleep ? config.sleep : SleepFunction([](std::chrono::milliseconds d) {
        std::this_thread::sleep_for(d);
      }))
      , progress_fn_(config.progress)
      , finish_requested_(config.finish_requested)
      , logger_({.tag = "OmegaCalibration", .level = config.verbosity}) {}

  // --------------------------------------------------------------------------
  // Calibration steps
  // --------------------------------------------------------------------------

  /// Measures the resting center position and center noise, and derives a
  /// center deadzone. Blocks for roughly 2 * CENTER_SAMPLES * SAMPLE_DELAY
  /// plus two SETTLE_DELAY pauses (stages CENTER_SETTLE to NOISE_MEASURE).
  /// Returns false (with ec set) on failure.
  bool center_calibration(CenterResult &out, std::error_code &ec) {
    ec.clear();
    progress_ = Progress{};

    message("Release the joystick completely.");
    message("Do not touch or move it.");
    begin_stage(Stage::CENTER_SETTLE, SETTLE_DELAY);
    settle(SETTLE_DELAY);

    // ------------------------------------------------------------------
    // Determine center
    // ------------------------------------------------------------------
    float sum_x = 0.0f;
    float sum_y = 0.0f;
    int valid_samples = 0;
    MedianFilter3 x_filter, y_filter;

    message("Measuring center...");
    begin_stage(Stage::CENTER_MEASURE, CENTER_SAMPLES * SAMPLE_DELAY);

    for (int i = 0; i < CENTER_SAMPLES; i++) {
      float x = 0.0f, y = 0.0f;
      const bool ok = read_(&x, &y);
      note_raw(ok, x, y);
      if (!ok) {
        wait(SAMPLE_DELAY);
        continue;
      }
      x = x_filter.update(x);
      y = y_filter.update(y);
      sum_x += x;
      sum_y += y;
      valid_samples++;
      wait(SAMPLE_DELAY);
    }

    if (valid_samples == 0) {
      logger_.error("No valid center samples!");
      ec = make_error_code(Error::no_center_samples);
      return false;
    }

    const float center_x = sum_x / static_cast<float>(valid_samples);
    const float center_y = sum_y / static_cast<float>(valid_samples);

    logger_.info("Center:");
    logger_.info("  X = {:.6f}", center_x);
    logger_.info("  Y = {:.6f}", center_y);

    // ------------------------------------------------------------------
    // Measure center noise
    // ------------------------------------------------------------------
    message("Measuring center movement/noise...");
    message("shake it a bit but do not touch the end effector.");
    begin_stage(Stage::NOISE_SETTLE, SETTLE_DELAY);
    settle(SETTLE_DELAY);

    std::vector<float> center_radii;
    center_radii.reserve(CENTER_SAMPLES);
    MedianFilter3 noise_x_filter, noise_y_filter;
    begin_stage(Stage::NOISE_MEASURE, CENTER_SAMPLES * SAMPLE_DELAY);

    for (int i = 0; i < CENTER_SAMPLES; i++) {
      float x = 0.0f, y = 0.0f;
      const bool ok = read_(&x, &y);
      note_raw(ok, x, y);
      if (!ok) {
        wait(SAMPLE_DELAY);
        continue;
      }
      x = noise_x_filter.update(x);
      y = noise_y_filter.update(y);
      const float dx = x - center_x;
      const float dy = y - center_y;
      center_radii.push_back(std::sqrt(dx * dx + dy * dy));
      wait(SAMPLE_DELAY);
    }

    if (center_radii.empty()) {
      logger_.error("No valid center-noise samples!");
      ec = make_error_code(Error::no_center_noise_samples);
      return false;
    }

    std::sort(center_radii.begin(), center_radii.end());
    const size_t percentile_index =
        static_cast<size_t>((center_radii.size() - 1) * CENTER_PERCENTILE);
    const float noise_radius = center_radii[percentile_index];

    logger_.info("Center noise:");
    logger_.info("  99th percentile radius = {:.6f}", noise_radius);

    out.center_x = center_x;
    out.center_y = center_y;
    out.noise_radius = noise_radius;
    // Deadzone gets finalized (relative to usable_radius) once range
    // calibration has run; store the raw noise radius for now and let
    // finalize_center_deadzone() compute the normalized value.
    out.deadzone = 0.0f;
    return true;
  }

  /// Sweeps the stick through its full range of motion to find axis extrema
  /// and a reliable reachable radius per angular sector, then derives a
  /// range deadzone. Requires a completed CenterResult.
  ///
  /// After one SETTLE_DELAY lead-in (RANGE_PREPARE) it samples every
  /// SAMPLE_DELAY (RANGE_SWEEP, open-ended) until the first of:
  ///  - every sector is covered (see RANGE_SECTOR_MIN_SAMPLES), at least
  ///    RANGE_MIN_SAMPLES valid samples were taken, and the stick has been
  ///    back within the noise floor of the center for RANGE_RETURN_HOLD;
  ///  - Config::finish_requested returns true (the user is done, e.g. with
  ///    a limited reach);
  ///  - RANGE_TIMEOUT.
  /// It then reports FINISHING and evaluates whatever it has: at least
  /// MIN_COVERED_SECTORS sectors with a sample, and check_usable(). So a
  /// full circle and release blocks for the lead-in plus a few seconds, and
  /// a stick nobody moves runs to RANGE_TIMEOUT and fails check_usable().
  bool range_calibration(const CenterResult &center, RangeResult &out, std::error_code &ec) {
    ec.clear();
    // Keep the last raw reading (from center_calibration()) so a position
    // display does not blank between the two calls.
    const Progress previous = progress_;
    progress_ = Progress{};
    progress_.raw_valid = previous.raw_valid;
    progress_.raw_x = previous.raw_x;
    progress_.raw_y = previous.raw_y;
    progress_.center_valid = true;
    progress_.center_x = center.center_x;
    progress_.center_y = center.center_y;
    progress_.noise_radius = center.noise_radius;

    message("Move the joystick slowly through a COMPLETE circle.");
    message("Reach the physical maximum in every direction.");
    message("Try to reach all edges of the joystick.");
    begin_stage(Stage::RANGE_PREPARE, SETTLE_DELAY);
    settle(SETTLE_DELAY);
    message("START!");

    float min_x = std::numeric_limits<float>::max();
    float max_x = std::numeric_limits<float>::lowest();
    float min_y = std::numeric_limits<float>::max();
    float max_y = std::numeric_limits<float>::lowest();

    std::vector<float> sector_max_radius(RANGE_SECTORS, 0.0f);
    std::array<int, RANGE_SECTORS> sector_hits{};
    int covered_sectors = 0;
    int valid_samples = 0;
    // Samples at or inside this radius are the stick at rest: they cover no
    // sector, and a run of them is the release that ends a full sweep.
    const float noise_floor = MIN_USABLE_TO_NOISE_RATIO * center.noise_radius;
    std::chrono::milliseconds released_for{0};
    MedianFilter3 sweep_x_filter, sweep_y_filter;
    const char *end_reason = "time limit reached";

    begin_stage(Stage::RANGE_SWEEP, std::chrono::milliseconds(0));
    while (true) {
      if (finish_requested_ && finish_requested_()) {
        end_reason = "finish requested";
        break;
      }
      if (stage_elapsed_ >= RANGE_TIMEOUT) {
        break;
      }
      float x = 0.0f, y = 0.0f;
      const bool ok = read_(&x, &y);
      note_raw(ok, x, y);
      if (!ok) {
        wait(SAMPLE_DELAY);
        continue;
      }

      x = sweep_x_filter.update(x);
      y = sweep_y_filter.update(y);

      const float dx = x - center.center_x;
      const float dy = y - center.center_y;

      min_x = std::min(min_x, dx);
      max_x = std::max(max_x, dx);
      min_y = std::min(min_y, dy);
      max_y = std::max(max_y, dy);

      const float radius = std::sqrt(dx * dx + dy * dy);

      float angle = std::atan2(dy, dx);
      if (angle < 0.0f) {
        angle += 2.0f * static_cast<float>(M_PI);
      }

      int sector = static_cast<int>(
          angle / (2.0f * static_cast<float>(M_PI) / static_cast<float>(RANGE_SECTORS)));
      sector = std::clamp(sector, 0, RANGE_SECTORS - 1);

      sector_max_radius[sector] = std::max(sector_max_radius[sector], radius);

      if (radius > noise_floor) {
        released_for = std::chrono::milliseconds(0);
        if (sector_hits[sector] < RANGE_SECTOR_MIN_SAMPLES &&
            ++sector_hits[sector] == RANGE_SECTOR_MIN_SAMPLES) {
          covered_sectors++;
          progress_.covered_mask |= 1u << sector;
        }
      } else {
        released_for += SAMPLE_DELAY;
      }

      valid_samples++;
      progress_.min_x = min_x;
      progress_.max_x = max_x;
      progress_.min_y = min_y;
      progress_.max_y = max_y;
      progress_.sector_max_radius[sector] = sector_max_radius[sector];
      progress_.coverage_complete = covered_sectors == RANGE_SECTORS;
      wait(SAMPLE_DELAY);

      if (progress_.coverage_complete && valid_samples >= RANGE_MIN_SAMPLES &&
          released_for >= RANGE_RETURN_HOLD) {
        end_reason = "every direction covered and the stick released";
        break;
      }
    }

    message("STOP!");
    logger_.info("Range sweep ended ({}) after {} ms: {} valid samples, {} of {} sectors covered",
                 end_reason, stage_elapsed_.count(), valid_samples, covered_sectors, RANGE_SECTORS);
    begin_stage(Stage::FINISHING, std::chrono::milliseconds(0));

    if (valid_samples == 0) {
      logger_.error("No valid range samples!");
      ec = make_error_code(Error::no_range_samples);
      return false;
    }

    // ------------------------------------------------------------------
    // Usable (conservative) axis radius
    // ------------------------------------------------------------------
    const float positive_x = std::abs(max_x);
    const float negative_x = std::abs(min_x);
    const float positive_y = std::abs(max_y);
    const float negative_y = std::abs(min_y);

    const float usable_radius = std::min({positive_x, negative_x, positive_y, negative_y});

    logger_.info("Axis range relative to center:");
    logger_.info("  X: {:.6f} to +{:.6f}", min_x, max_x);
    logger_.info("  Y: {:.6f} to +{:.6f}", min_y, max_y);
    logger_.info("Usable axis radius: {:.6f}", usable_radius);

    // ------------------------------------------------------------------
    // Reliable reachable radius (10th percentile across covered sectors)
    // ------------------------------------------------------------------
    std::vector<float> valid_sector_maxima;
    for (float radius : sector_max_radius) {
      if (radius > 0.0f) {
        valid_sector_maxima.push_back(radius);
      }
    }

    if (static_cast<int>(valid_sector_maxima.size()) < MIN_COVERED_SECTORS) {
      logger_.error("Range sweep covered only {} of {} sectors (need {})!",
                    valid_sector_maxima.size(), RANGE_SECTORS, MIN_COVERED_SECTORS);
      ec = make_error_code(Error::no_range_samples);
      return false;
    }

    // A stick left at rest covers every sector with noise, so coverage alone
    // does not catch it; the usable radius against the center noise does.
    {
      RangeResult measured;
      measured.usable_radius = usable_radius;
      if (!check_usable(center, measured, ec)) {
        logger_.error("Usable radius {:.6f} is below {:.1f}x the center noise radius {:.6f}!",
                      usable_radius, MIN_USABLE_TO_NOISE_RATIO, center.noise_radius);
        return false;
      }
    }

    std::sort(valid_sector_maxima.begin(), valid_sector_maxima.end());
    const size_t percentile_index =
        static_cast<size_t>((valid_sector_maxima.size() - 1) * RANGE_PERCENTILE);
    const float reliable_max_radius = valid_sector_maxima[percentile_index];

    float normalized_max_radius = 0.0f;
    if (usable_radius > 0.0f) {
      normalized_max_radius = reliable_max_radius / usable_radius;
    }
    normalized_max_radius = std::clamp(normalized_max_radius, 0.0f, 1.0f);

    float range_deadzone = 1.0f - normalized_max_radius;
    range_deadzone = std::clamp(range_deadzone, 0.0f, MAX_RANGE_DEADZONE);

    logger_.info("Angular sector maxima:");
    for (int i = 0; i < RANGE_SECTORS; i++) {
      logger_.info("  Sector {:2d}: {:.6f}", i, sector_max_radius[i]);
    }

    out.min_x = min_x;
    out.max_x = max_x;
    out.min_y = min_y;
    out.max_y = max_y;
    out.usable_radius = usable_radius;
    out.reliable_max_radius = reliable_max_radius;
    out.normalized_max_radius = normalized_max_radius;
    out.deadzone = range_deadzone;
    out.sector_max_radius = std::move(sector_max_radius);
    out.self_calibrated = false; // a sweep's reach stays as swept (D27)
    return true;
  }

  /// Sets the manual per-axis trim outright, e.g. to dial out mechanical
  /// misalignment (an off-center magnet, a sensor that's slightly rotated
  /// relative to the stick's true axes) that shows up as one direction
  /// feeling "off" even after a clean calibration sweep. offset_x/offset_y
  /// are in the same raw sensor units as the calibration itself, and are
  /// ADDED to the measured center -- a positive offset_x shifts the
  /// effective center in the positive-x direction. This is independent of
  /// center_calibration()/range_calibration() and untouched by
  /// DriftCompensator, so it survives recalibration. Call
  /// apply_calibration() afterward to push the change into a live
  /// Joystick, and save() if it should persist across reboots.
  static void set_manual_offset(CenterResult &center, float offset_x, float offset_y) {
    center.manual_offset_x = offset_x;
    center.manual_offset_y = offset_y;
  }

  /// Nudges the current manual offset by a delta rather than setting it
  /// outright -- convenient for an interactive "press left/right to trim"
  /// style adjustment, or a console command that steps the trim by a fixed
  /// increment each call.
  static void adjust_manual_offset(CenterResult &center, float delta_x, float delta_y) {
    center.manual_offset_x += delta_x;
    center.manual_offset_y += delta_y;
  }

  /// True when a calibration can drive the output: its usable radius is
  /// positive and at least MIN_USABLE_TO_NOISE_RATIO times its center noise
  /// radius. Otherwise sets ec to Error::calibration_unusable and returns
  /// false. A non-finite value is unusable too. range_calibration() applies
  /// this to every sweep and load() to every saved file. `tolerance` relaxes
  /// the ratio by that fraction: load() passes LOAD_RATIO_TOLERANCE so a sweep
  /// accepted right at the threshold still loads after the file's six
  /// significant digits rounded both radii.
  static bool check_usable(const CenterResult &center, const RangeResult &range,
                           std::error_code &ec, float tolerance = 0.0f) {
    const float noise = center.noise_radius;
    const float usable = range.usable_radius;
    if (!std::isfinite(noise) || !std::isfinite(usable) || noise < 0.0f || usable <= 0.0f ||
        usable < MIN_USABLE_TO_NOISE_RATIO * noise * (1.0f - tolerance)) {
      ec = make_error_code(Error::calibration_unusable);
      return false;
    }
    return true;
  }

  /// Normalizes a CenterResult's noise radius into a deadzone fraction of
  /// usable_radius. Call this after range_calibration() has produced a
  /// RangeResult, then use the updated CenterResult when building the
  /// Joystick.
  static void finalize_center_deadzone(CenterResult &center, const RangeResult &range) {
    float deadzone = 0.0f;
    if (range.usable_radius > 0.0f) {
      deadzone = (center.noise_radius * CENTER_MARGIN) / range.usable_radius;
    }
    center.deadzone = std::clamp(deadzone, 0.0f, MAX_CENTER_DEADZONE);
  }

  /// Convenience: runs center calibration, then range calibration, then
  /// finalizes the center deadzone. Returns false (with ec set) at whichever
  /// step fails first; whatever was completed is still written to center/range.
  bool calibrate(CenterResult &center, RangeResult &range, std::error_code &ec) {
    if (!center_calibration(center, ec)) {
      return false;
    }
    if (!range_calibration(center, range, ec)) {
      return false;
    }
    finalize_center_deadzone(center, range);
    return true;
  }

  /// Corrects slow center drift (thermal offset creep, mechanical settling)
  /// that accumulates while the device runs, which a one-time boot
  /// calibration can never fully account for. Call update() every loop tick
  /// with the joystick's current RAW reading and its current MAPPED output
  /// magnitude (e.g. std::hypot(js.x(), js.y())). When the mapped output
  /// stays near zero for a sustained period, that's taken as "the stick is
  /// genuinely at rest," and the stored center is nudged a small amount
  /// toward the raw reading (less the manual offset, which is kept) -- slowly and rate-limited, so
  /// it can never be mistaken for responding to real input.
  ///
  /// On a nudge, update() returns true; the caller should then push the
  /// updated CenterResult into the live Joystick via apply_calibration(),
  /// and may periodically persist it via save() (not on every nudge --
  /// that would wear the flash for no benefit; e.g. once after N nudges or
  /// on a timer).
  class DriftCompensator {
  public:
    struct Config {
      float idle_magnitude_threshold{0.05f};
      std::chrono::milliseconds idle_dwell{std::chrono::seconds(2)};
      float blend_rate{0.02f};
      std::chrono::milliseconds min_nudge_interval{std::chrono::milliseconds(500)};
    };

    // 1. Default constructor uses Config's built-in default values
    DriftCompensator()
        : config_({}) {}

    // 2. Explicit constructor handles a custom configuration pass-in
    explicit DriftCompensator(const Config &config)
        : config_(config) {}

    bool update(float raw_x, float raw_y, float mapped_magnitude, CenterResult &center) {
      return update(raw_x, raw_y, mapped_magnitude, center, std::chrono::steady_clock::now());
    }

    /// Same as above with an explicit timestamp (lets tests drive the clock).
    bool update(float raw_x, float raw_y, float mapped_magnitude, CenterResult &center,
                std::chrono::steady_clock::time_point now) {
      if (mapped_magnitude > config_.idle_magnitude_threshold) {
        idle_since_.reset();
        return false;
      }
      if (!idle_since_) {
        idle_since_ = now;
      }
      if (now - *idle_since_ < config_.idle_dwell) {
        return false;
      }
      if (last_nudge_ && now - *last_nudge_ < config_.min_nudge_interval) {
        return false;
      }

      // Rest maps to effective_center = center + manual_offset, so blend the
      // measured center toward (raw - offset). The effective center then
      // converges on the rest reading and the manual trim is left intact.
      center.center_x += (raw_x - center.manual_offset_x - center.center_x) * config_.blend_rate;
      center.center_y += (raw_y - center.manual_offset_y - center.center_y) * config_.blend_rate;
      last_nudge_ = now;
      return true;
    }

    /// Resets idle tracking, e.g. after a manual recalibration.
    void reset() {
      idle_since_.reset();
      last_nudge_.reset();
    }

  private:
    Config config_;
    std::optional<std::chrono::steady_clock::time_point> idle_since_;
    std::optional<std::chrono::steady_clock::time_point> last_nudge_;
  };

  /// Self-calibration (D27): the stick calibrates itself while it is used,
  /// so the user never has to run a calibration. The console sweep remains
  /// as an optional reset (it replaces the range this learns).
  ///
  /// Three parts, all fed the joystick's RAW reading every loop tick:
  ///
  ///  - seek_center(), only while there is no usable calibration (a new
  ///    board, or a saved file that cannot be used): finds the position the
  ///    stick goes back to by itself. A place counts as a possible center
  ///    once the stick has been still there (still_limit(): no reading
  ///    further from the mean than the sensor's own noise allows) for
  ///    `center_window` readings (2 s). It becomes the center only when the
  ///    stick is then pushed away and comes back to it, and has been still
  ///    there at least as long as anywhere else. Being still is not enough:
  ///    a hand can hold a stick as still as the sensor can tell, and a held
  ///    position taken as the center moves the cursor at full speed as soon
  ///    as the hand lets go. The caller holds the output neutral meanwhile,
  ///    so the first push does nothing until the stick is let go.
  ///  - doubt_center(), on a self-found calibration: the readings cannot
  ///    always tell a rest position from one a hand keeps going back to, so
  ///    the center can still be wrong. When the stick stays still away from
  ///    it for `doubt_after`, the center is given up: the caller
  ///    holds the output neutral and seek_center() runs again. So a stick
  ///    that is let go always stops moving the cursor. Once the stick has
  ///    come back to the center often enough (center_proven()) it takes
  ///    `doubt_proven_after`, and only then is anything saved, so a
  ///    power cycle clears a wrong center that was not proven.
  ///  - learn(), once calibrated, and only on a calibration seek_center()
  ///    made (RangeResult::self_calibrated; a console sweep stays as the user
  ///    left it): whenever a (median-of-3 filtered) reading goes past a
  ///    side's recorded reach by more than `growth_step` of it, that side's
  ///    reach grows to the reading at once. It also follows each push
  ///    toward a side, from leaving the center until coming back; once
  ///    `shrink_after_pushes` pushes in a row have fallen short of the
  ///    reach, the reach comes down to the furthest of them. Without that,
  ///    one hard push or a slip in the socket would leave the side slow for
  ///    good (seen on hardware, made worse by a large manual center
  ///    deadzone). Only pushes close to the side's axis and at least
  ///    `push_count_fraction` of the reach count, so diagonals and small
  ///    adjustments leave it alone. Each side learns on its own (CAL-4).
  ///
  /// should_save() rations flash writes: after learning, it says to save
  /// once the stick has rested for `save_after_rest`, at most once per
  /// `min_save_interval`. The control loop does not ask while a new firmware
  /// image is pending verification (StepInput::defer_saves).
  ///
  /// Only the median filter guards against outliers: a reading that is past
  /// the reach for longer than one sample (for example the stick slipping in
  /// its socket) does grow it.
  class AutoCalibrator {
  public:
    struct Config {
      /// Readings in the center window: 2 s on the 10 ms mouse loop. The XAC
      /// loop polls every 5 ms, so omega_control gives it twice as many.
      int center_window{200};
      /// The stick counts as left alone when no window reading lies further
      /// from the window's mean than this many times the sensor's noise
      /// (still_limit()). Resting noise reaches 6 sigma about once in 1e8
      /// readings; a slow push, a hand holding the stick or a settling stick
      /// moves the mean across the window by far more than that.
      float still_noise_ratio{6.0f};
      /// Spread (degrees of tilt) always accepted, for a sensor quieter than
      /// its resolution, whose consecutive readings are often equal.
      float still_floor{0.05f};
      /// Spread (degrees of tilt) never exceeded, however noisy the sensor:
      /// beyond it the window is not still.
      float still_radius{1.0f};
      /// How close (degrees of tilt) the stick must come back to a place
      /// where it was still to count as back there. Loose enough for a stick
      /// that settles a little off its center after a push (#100).
      float return_tolerance{0.1f};
      /// How long being still at a place counts, at most, when comparing
      /// places, in center windows (4 s). Without a limit, a stick held for
      /// a minute would have to rest for a minute before it works.
      int max_still_windows{2};
      /// How far (degrees of tilt) from the center a still stick casts doubt
      /// on it. More than the 0.13 degrees a stick was seen to settle off
      /// center after a push (#100).
      float doubt_distance{0.2f};
      /// How long it has to stay still there, in quarters of a center
      /// window: 5 s for a new center, 15 s for a proven one. A push held
      /// that long without any sway pauses the output until it is let go.
      int doubt_after{10};
      int doubt_proven_after{30};
      /// A new center is proven after this many returns to it...
      int proven_after_returns{3};
      /// ...and this long still there in all, in quarters of a center window
      /// (10 s).
      int proven_after_rest{20};
      /// Reach (degrees of tilt) assumed on every side before any is
      /// learned. Tiny on purpose, below any stick's full tilt, so the
      /// first push toward each side grows it to that push and the reach
      /// is then the user's own. A guess above the full tilt never grows
      /// and leaves the stick slow: 8 degrees did, and so did 2 on a stick
      /// whose console calibration measured a full throw of about 1 degree
      /// (-0.95 to +1.11 on X, -1.18 to +1.17 on Y). Raised to
      /// 2 x MIN_USABLE_TO_NOISE_RATIO noise radii when the sensor is
      /// noisier than that allows.
      float default_range{0.25f};
      /// Range deadzone of a self-found calibration (the sweep derives its
      /// own from sector coverage, which self-calibration does not have).
      float range_deadzone{0.05f};
      /// A side grows only when a reading passes its reach by more than
      /// this fraction of it, so a slow push does not re-apply the
      /// calibration on every tick.
      float growth_step{0.02f};
      /// Pushes in a row toward a side that must all fall short of its reach
      /// before it shrinks to the furthest of them (at most
      /// MAX_SHRINK_PUSHES). 0 turns shrinking off, so the reach only grows;
      /// on hardware that left a side slow after one hard push.
      int shrink_after_pushes{3};
      /// A push counts toward shrinking only if it reached at least this
      /// fraction of the side's reach: smaller ones are fine adjustments.
      float push_count_fraction{0.4f};
      /// A push toward a side ends when the stick comes back within this
      /// fraction of the side's reach.
      float push_release_fraction{0.25f};
      /// A reading counts toward a push's furthest point only when its
      /// sideways part is at most this fraction of its part along the side's
      /// axis (0.27 is about 15 degrees), so a diagonal push, which never
      /// goes as far along either axis, does not shrink a side.
      float push_axis_ratio{0.27f};
      /// Mapped magnitude at or below which the stick counts as at rest.
      float rest_magnitude{0.05f};
      std::chrono::milliseconds save_after_rest{std::chrono::seconds(3)};
      std::chrono::milliseconds min_save_interval{std::chrono::seconds(30)};
    };

    AutoCalibrator()
        : config_({}) {}
    explicit AutoCalibrator(const Config &config)
        : config_(config) {}

    const Config &config() const { return config_; }

    /// The largest spread (distance of a reading from the window's mean, in
    /// degrees) a still window may have, given the readings' sensor noise
    /// `sigma` (per axis): still_noise_ratio * sigma, at least still_floor
    /// and at most still_radius.
    float still_limit(float sigma) const {
      return std::min(config_.still_radius,
                      std::max(config_.still_floor, config_.still_noise_ratio * sigma));
    }

    /// Feeds one raw reading while there is no usable calibration. Returns
    /// true once the center has been found: `center` then holds the new
    /// center (its manual offset kept, so the effective center is the rest
    /// position), noise radius and deadzone, and `range` the default reach,
    /// marked self_calibrated. Otherwise leaves both untouched.
    ///
    /// A new place needs a whole still window. Coming back to a known one is
    /// recognised from a quarter of a window, so the output starts about half
    /// a second after the stick is let go. A place is "left" once the stick
    /// has been further from it than the default reach.
    ///
    /// What cannot be told apart from readings alone: a stick held still off
    /// center for longer than it has rested, moved away, and held still at
    /// that same spot again. D27 lists that limit.
    bool seek_center(float raw_x, float raw_y, CenterResult &center, RangeResult &range) {
      if (!std::isfinite(raw_x) || !std::isfinite(raw_y)) {
        window_.clear();
        return false;
      }
      window_.emplace_back(raw_x, raw_y);
      const float x = filter_x_.update(raw_x);
      const float y = filter_y_.update(raw_y);
      for (Rest &rest : rests_) {
        rest.left =
            rest.left || std::hypot(x - rest.x, y - rest.y) > start_reach(rest.noise_radius);
      }
      const size_t window = window_size();
      const size_t quarter = window / 4;
      if (window_.size() % quarter != 0) {
        return false;
      }

      const Stillness recent = measure(window_.size() - quarter);
      if (Rest *here = recent.still ? rest_at(recent.x, recent.y) : nullptr) {
        here->still_readings =
            std::min(here->still_readings + quarter,
                     window * static_cast<size_t>(std::max(1, config_.max_still_windows)));
        if (here->left && is_stillest(*here) &&
            accept_center(recent, here->noise_radius, center, range)) {
          return true;
        }
      }
      if (window_.size() < window) {
        return false;
      }
      const Stillness whole = measure(0);
      if (whole.still && rest_at(whole.x, whole.y) == nullptr) {
        if (rests_.size() == MAX_RESTS) {
          rests_.erase(
              std::min_element(rests_.begin(), rests_.end(), [](const Rest &a, const Rest &b) {
                return a.still_readings < b.still_readings;
              }));
        }
        rests_.push_back({whole.x, whole.y, whole.noise_radius, window, false});
      }
      // Slide on by a quarter and look again once as many new readings have
      // arrived.
      window_.erase(window_.begin(), window_.begin() + static_cast<std::ptrdiff_t>(quarter));
      return false;
    }

    /// Feeds one raw reading while a calibration is in use. Returns true when
    /// a self-found center has to be given up because the stick has stayed
    /// still away from it: the caller must hold the output neutral and go
    /// back to seek_center(), which already knows both places. Coming back to
    /// the same center then takes one return to it and keeps the learned
    /// reach. Does nothing on a console sweep's calibration.
    bool doubt_center(float raw_x, float raw_y, const CenterResult &center,
                      const RangeResult &range) {
      if (!range.self_calibrated || !std::isfinite(raw_x) || !std::isfinite(raw_y)) {
        return false;
      }
      const float cx = center.effective_center_x();
      const float cy = center.effective_center_y();
      away_ = away_ || std::hypot(raw_x - cx, raw_y - cy) > start_reach(center.noise_radius);
      window_.emplace_back(raw_x, raw_y);
      const size_t window = window_size();
      if (window_.size() < window / 4) {
        return false;
      }
      const Stillness recent = measure(0);
      window_.clear();
      const float offset = std::hypot(recent.x - cx, recent.y - cy);
      if (!recent.still || offset <= config_.doubt_distance) {
        off_quarters_ = 0;
        if (recent.still && offset <= config_.return_tolerance) {
          follow_rest();
        }
        return false;
      }
      if (off_quarters_ > 0 &&
          std::hypot(recent.x - off_x_, recent.y - off_y_) > config_.return_tolerance) {
        off_quarters_ = 0; // still, but somewhere else than before
      }
      if (off_quarters_ == 0) {
        off_x_ = recent.x;
        off_y_ = recent.y;
      }
      if (++off_quarters_ < (proven_ ? config_.doubt_proven_after : config_.doubt_after)) {
        return false;
      }
      const size_t still = window * static_cast<size_t>(std::max(1, config_.max_still_windows));
      rests_ = {{cx, cy, center.noise_radius, still, true},
                {recent.x, recent.y, recent.noise_radius, still, false}};
      off_quarters_ = 0;
      proven_ = false;
      return true;
    }

    /// Whether the center can be saved: it came from a console sweep or a
    /// saved file, or the stick has come back to it often enough since
    /// seek_center() found it.
    bool center_proven() const { return proven_; }

    /// The center was replaced by one that needs no proof (a console sweep).
    void trust_center() { proven_ = true; }

    /// Most pushes shrink_after_pushes can name.
    static constexpr int MAX_SHRINK_PUSHES = 8;

    /// Feeds one raw reading once calibrated. Returns true when a side's
    /// reach grew or shrank: `range` (usable radius included) and `center`'s
    /// deadzone are updated, and the caller should push them into the
    /// joystick. Does nothing unless `range` is self_calibrated: a console
    /// sweep's reach stays as the user left it.
    bool learn(float raw_x, float raw_y, CenterResult &center, RangeResult &range) {
      if (!range.self_calibrated || !std::isfinite(raw_x) || !std::isfinite(raw_y)) {
        return false;
      }
      // Learning refines a usable calibration; it does not make one (that is
      // seek_center()'s job, or the sweep's).
      std::error_code unusable;
      if (!check_usable(center, range, unusable)) {
        return false;
      }
      const float dx = filter_x_.update(raw_x) - center.effective_center_x();
      const float dy = filter_y_.update(raw_y) - center.effective_center_y();
      // Below the sweep's coverage floor a reading is resting noise, and must
      // not stretch a side whose recorded reach happens to be tiny.
      const bool beyond_noise =
          std::hypot(dx, dy) > MIN_USABLE_TO_NOISE_RATIO * center.noise_radius;
      // Each side as a distance along its own direction: +x, -x, +y, -y.
      const float along[4] = {dx, -dx, dy, -dy};
      const float across[4] = {dy, dy, dx, dx};
      float *reach[4] = {&range.max_x, &range.min_x, &range.max_y, &range.min_y};
      const float sign[4] = {1.0f, -1.0f, 1.0f, -1.0f};
      const float step = 1.0f + config_.growth_step;

      RangeResult learned = range;
      float *learned_reach[4] = {&learned.max_x, &learned.min_x, &learned.max_y, &learned.min_y};
      bool changed = false;
      for (int i = 0; i < 4; ++i) {
        const float current = sign[i] * *reach[i];
        float next = current;
        if (beyond_noise && along[i] > current * step) {
          next = along[i];
        }
        if (const auto shrunk = follow_push(sides_[i], along[i], across[i], next)) {
          next = *shrunk;
        }
        if (next != current) {
          *learned_reach[i] = sign[i] * next;
          changed = true;
        }
      }
      if (!changed) {
        return false;
      }
      refresh_radii(learned);
      std::error_code ec;
      if (!check_usable(center, learned, ec)) {
        return false; // never shrink into a calibration the noise would swamp
      }
      range = learned;
      finalize_center_deadzone(center, range);
      dirty_ = true;
      return true;
    }

    /// True when learned reach is waiting to be saved and the stick has now
    /// rested (mapped magnitude at or below rest_magnitude) for
    /// save_after_rest, the last save was at least min_save_interval ago, and
    /// the center is proven (center_proven()).
    /// A true return counts as the save.
    bool should_save(float mapped_magnitude, std::chrono::steady_clock::time_point now) {
      if (mapped_magnitude > config_.rest_magnitude) {
        rest_since_.reset();
        return false;
      }
      if (!rest_since_) {
        rest_since_ = now;
      }
      if (!dirty_ || !proven_ || now - *rest_since_ < config_.save_after_rest) {
        return false;
      }
      if (last_save_ && now - *last_save_ < config_.min_save_interval) {
        return false;
      }
      dirty_ = false;
      last_save_ = now;
      return true;
    }

    /// Whether learned reach has not been saved yet.
    bool dirty() const { return dirty_; }

    /// Asks for a save at the next should_save() that allows one: for a
    /// self-found center, or any other change, that could not be saved when
    /// it was made (StepInput::defer_saves, or a center not proven yet).
    void mark_dirty() { dirty_ = true; }

    /// Records a save made for another reason (drift correction, a self-found
    /// center): it wrote the whole calibration, learned reach included.
    void mark_saved(std::chrono::steady_clock::time_point now) {
      dirty_ = false;
      last_save_ = now;
    }

    /// Restarts the center search and the filters and forgets unsaved
    /// learning, e.g. after a console sweep (which saves its own result).
    void reset() {
      window_.clear();
      rests_.clear();
      filter_x_.reset();
      filter_y_.reset();
      rest_since_.reset();
      dirty_ = false;
      sides_ = {};
      away_ = false;
      off_quarters_ = 0;
      returns_ = 0;
      rest_quarters_ = 0;
    }

  private:
    // A place where the stick has been still for a whole center window.
    struct Rest {
      float x, y;            // mean of that window
      float noise_radius;    // and its spread
      size_t still_readings; // how long the stick has been still here in all
      bool left;             // the stick has been pushed away from it since
    };
    static constexpr size_t MAX_RESTS = 4;

    // The mean and spread of a run of readings, and whether it was still.
    struct Stillness {
      float x{0.0f}, y{0.0f};
      float noise_radius{0.0f};
      bool still{false};
    };

    // Measures the window's readings from index `first` on.
    //
    // The noise is estimated from the steps between consecutive readings: for
    // independent noise of sigma per axis a step's squared length averages
    // 4 sigma^2. Movement slow enough to hide in a single step (a slow push,
    // a hand's sway, a stick settling) still carries the readings far from
    // their mean, so it fails still_limit().
    Stillness measure(size_t first) const {
      const float n = static_cast<float>(window_.size() - first);
      Stillness out;
      float step_sq = 0.0f;
      for (size_t i = first; i < window_.size(); ++i) {
        out.x += window_[i].first / n;
        out.y += window_[i].second / n;
        if (i > first) {
          const float sx = window_[i].first - window_[i - 1].first;
          const float sy = window_[i].second - window_[i - 1].second;
          step_sq += sx * sx + sy * sy;
        }
      }
      const float sigma = n > 1.0f ? std::sqrt(step_sq / (4.0f * (n - 1.0f))) : 0.0f;
      std::vector<float> radii;
      radii.reserve(window_.size() - first);
      for (size_t i = first; i < window_.size(); ++i) {
        radii.push_back(std::hypot(window_[i].first - out.x, window_[i].second - out.y));
      }
      std::sort(radii.begin(), radii.end());
      out.still = radii.back() <= still_limit(sigma);
      out.noise_radius =
          radii[static_cast<size_t>(CENTER_PERCENTILE * static_cast<float>(radii.size() - 1))];
      return out;
    }

    size_t window_size() const { return static_cast<size_t>(std::max(4, config_.center_window)); }

    // The stick has been still at the center for another quarter window.
    void follow_rest() {
      if (proven_) {
        return;
      }
      if (away_) {
        away_ = false;
        ++returns_;
      }
      ++rest_quarters_;
      proven_ =
          returns_ >= config_.proven_after_returns && rest_quarters_ >= config_.proven_after_rest;
    }

    // The known place within return_tolerance of (x, y), or nullptr.
    Rest *rest_at(float x, float y) {
      for (Rest &rest : rests_) {
        if (std::hypot(x - rest.x, y - rest.y) <= config_.return_tolerance) {
          return &rest;
        }
      }
      return nullptr;
    }

    // Whether the stick has been still nowhere longer than at `here`.
    bool is_stillest(const Rest &here) const {
      return std::all_of(rests_.begin(), rests_.end(), [&here](const Rest &rest) {
        return rest.still_readings <= here.still_readings;
      });
    }

    // The reach every side starts from, above what the noise would swamp.
    float start_reach(float noise_radius) const {
      return std::max(config_.default_range, 2.0f * MIN_USABLE_TO_NOISE_RATIO * noise_radius);
    }

    // Makes the measured position the center, with the default reach, or the
    // learned one when this is the center doubt_center() gave up.
    bool accept_center(const Stillness &at, float noise_radius, CenterResult &center,
                       RangeResult &range) {
      CenterResult found = center;
      found.center_x = at.x - center.manual_offset_x;
      found.center_y = at.y - center.manual_offset_y;
      found.noise_radius = noise_radius;
      std::error_code ec;
      RangeResult reach = range;
      const bool same_center =
          std::hypot(at.x - center.effective_center_x(), at.y - center.effective_center_y()) <=
          config_.return_tolerance;
      if (!range.self_calibrated || !same_center || !check_usable(found, reach, ec)) {
        const float start = start_reach(noise_radius);
        reach = {};
        reach.min_x = -start;
        reach.max_x = start;
        reach.min_y = -start;
        reach.max_y = start;
        reach.deadzone = std::clamp(config_.range_deadzone, 0.0f, MAX_RANGE_DEADZONE);
        reach.self_calibrated = true;
        refresh_radii(reach);
        if (!check_usable(found, reach, ec)) {
          return false; // only with a misconfigured default_range / still_radius
        }
      }
      finalize_center_deadzone(found, reach);
      center = found;
      range = reach;
      reset();
      proven_ = false;
      return true;
    }

    // The pushes toward one side, for shrinking its reach.
    struct SidePushes {
      bool active{false};
      float peak{0.0f}; // furthest on-axis distance of the push under way
      std::array<float, MAX_SHRINK_PUSHES> recent{};
      int count{0};
      int next{0};
    };

    // Follows the pushes toward one side (`along` its direction, `across`
    // it). When a push ends, records how far it went; returns the reach to
    // shrink to once the last shrink_after_pushes pushes all fell short.
    std::optional<float> follow_push(SidePushes &side, float along, float across,
                                     float reach) const {
      const int n = std::min(config_.shrink_after_pushes, MAX_SHRINK_PUSHES);
      if (n <= 0 || reach <= 0.0f) {
        return std::nullopt;
      }
      if (along > config_.push_release_fraction * reach) {
        side.active = true;
        if (std::abs(across) <= config_.push_axis_ratio * along) {
          side.peak = std::max(side.peak, along);
        }
        return std::nullopt;
      }
      if (!side.active) {
        return std::nullopt;
      }
      side.active = false;
      const float peak = std::exchange(side.peak, 0.0f);
      if (peak < config_.push_count_fraction * reach) {
        return std::nullopt; // a small adjustment, or a diagonal push
      }
      side.recent[static_cast<size_t>(side.next)] = peak;
      side.next = (side.next + 1) % n;
      side.count = std::min(side.count + 1, n);
      if (side.count < n) {
        return std::nullopt;
      }
      const float furthest = *std::max_element(side.recent.begin(), side.recent.begin() + n);
      if (furthest * (1.0f + config_.growth_step) >= reach) {
        return std::nullopt; // reached, or near enough not to re-apply
      }
      return furthest;
    }

    // The weakest side's reach, which the center deadzone is a fraction of.
    // The sector statistics only a sweep produces are set to the plain reach.
    static void refresh_radii(RangeResult &range) {
      range.usable_radius = std::min({std::abs(range.min_x), std::abs(range.max_x),
                                      std::abs(range.min_y), std::abs(range.max_y)});
      range.reliable_max_radius = range.usable_radius;
      range.normalized_max_radius = range.usable_radius > 0.0f ? 1.0f : 0.0f;
    }

    Config config_;
    std::vector<std::pair<float, float>> window_;
    std::vector<Rest> rests_;
    // doubt_center(): a loaded or swept center counts as proven.
    bool proven_{true};
    bool away_{false};     // pushed away from the center since it last rested there
    int returns_{0};       // times it came back
    int rest_quarters_{0}; // quarter windows it was still there
    int off_quarters_{0};  // quarter windows in a row still at (off_x_, off_y_)
    float off_x_{0.0f}, off_y_{0.0f};
    MedianFilter3 filter_x_, filter_y_;
    std::optional<std::chrono::steady_clock::time_point> rest_since_;
    std::optional<std::chrono::steady_clock::time_point> last_save_;
    bool dirty_{false};
    std::array<SidePushes, 4> sides_{};
  };

  /// Decides when the sensor can no longer be trusted, so the caller can
  /// report a centered stick instead of whatever espp::Joystick last mapped
  /// (its update() returns early on a failed read and keeps the old output,
  /// which would hold a deflection forever once the sensor drops off the
  /// bus). See D21 in docs/decisions.md for the rules and their rationale.
  ///
  /// Call update() every loop tick with whether the read succeeded and the
  /// raw reading. While it returns true the output must be neutral. Two
  /// conditions trip it:
  ///
  ///  - trip_after_failed_reads consecutive failed reads (a single failure
  ///    is a bus glitch, not a fault), and
  ///  - stuck_after_samples consecutive readings that are exactly identical
  ///    in both axes. Real hall readings carry noise, so a long run of bit-
  ///    identical samples means the conversion engine has stopped. 0
  ///    disables this check.
  ///
  /// Either way the fault clears only after recover_after_good_reads
  /// consecutive successful reads (and, for a stuck fault, the reading has
  /// changed), so a sensor that flaps stays centered instead of jittering.
  /// The first fault since reset() is latched for later status reporting.
  ///
  /// Thresholds are in loop ticks, not time, because the tick period is the
  /// caller's; both the 10 ms mouse loop and the 5 ms XAC loop feed this.
  class SensorFaultMonitor {
  public:
    enum class Fault : uint8_t { NONE, READ_FAILED, STUCK };

    struct Config {
      int trip_after_failed_reads{3};
      int stuck_after_samples{500};
      /// Consecutive polls on which the sensor's conversion counter did not
      /// advance (see TMAG5273::MagneticData::conversion_count). The
      /// counter normally moves several steps per 10 ms poll, so 50 polls
      /// (500 ms, the SEN-5 budget) with no movement means the conversion
      /// engine has stopped. Only applies to the update() overload that is
      /// given the counter; 0 disables.
      int stuck_after_stale_conversions{50};
      int recover_after_good_reads{10};
    };

    SensorFaultMonitor()
        : config_({}) {}

    explicit SensorFaultMonitor(const Config &config)
        : config_(config) {}

    /// Returns true while the output must be held neutral.
    bool update(bool read_ok, float raw_x, float raw_y) {
      return update(read_ok, raw_x, raw_y, std::nullopt);
    }

    /// As above, also watching the sensor's conversion counter. A counter
    /// that stops advancing is the direct "conversion engine stuck" signal
    /// and trips far sooner than the identical-sample check can.
    bool update(bool read_ok, float raw_x, float raw_y, std::optional<uint8_t> conversion_count) {
      if (!read_ok) {
        failed_streak_++;
        good_streak_ = 0;
        if (failed_streak_ >= config_.trip_after_failed_reads) {
          trip(Fault::READ_FAILED);
        }
        return faulted();
      }

      failed_streak_ = 0;
      good_streak_++;

      // Streaks saturate at their thresholds so a sensor that stays frozen
      // for months cannot overflow them.
      if (have_last_ && raw_x == last_x_ && raw_y == last_y_) {
        identical_streak_ = saturating_increment(identical_streak_, config_.stuck_after_samples);
      } else {
        identical_streak_ = 0;
      }
      have_last_ = true;
      last_x_ = raw_x;
      last_y_ = raw_y;

      if (conversion_count) {
        if (have_last_conversion_ && *conversion_count == last_conversion_) {
          stale_conversion_streak_ =
              saturating_increment(stale_conversion_streak_, config_.stuck_after_stale_conversions);
        } else {
          stale_conversion_streak_ = 0;
        }
        have_last_conversion_ = true;
        last_conversion_ = *conversion_count;
      }

      const bool samples_stuck =
          config_.stuck_after_samples > 0 && identical_streak_ >= config_.stuck_after_samples;
      const bool conversions_stuck =
          config_.stuck_after_stale_conversions > 0 &&
          stale_conversion_streak_ >= config_.stuck_after_stale_conversions;
      if (samples_stuck || conversions_stuck) {
        trip(Fault::STUCK);
        // Recovery is counted from the first sample that changes again.
        good_streak_ = 0;
        return true;
      }

      if (faulted() && good_streak_ >= config_.recover_after_good_reads) {
        fault_ = Fault::NONE;
      }
      return faulted();
    }

    bool faulted() const { return fault_ != Fault::NONE; }

    /// The fault in effect now, or NONE.
    Fault fault() const { return fault_; }

    /// The first fault seen since construction or reset(); stays set after
    /// recovery so a later status query can still say what happened.
    Fault first_fault() const { return first_fault_; }

    /// How many times the monitor has tripped since construction or reset().
    uint32_t fault_count() const { return fault_count_; }

    static const char *to_string(Fault fault) {
      switch (fault) {
      case Fault::READ_FAILED:
        return "read failed";
      case Fault::STUCK:
        return "reading stuck";
      case Fault::NONE:
      default:
        return "none";
      }
    }

    /// Forgets all streaks and the latched first fault.
    void reset() { *this = SensorFaultMonitor(config_); }

  private:
    static int saturating_increment(int streak, int limit) {
      return (limit > 0 && streak >= limit) ? limit : streak + 1;
    }

    void trip(Fault new_fault) {
      if (fault_ == new_fault) {
        return;
      }
      fault_ = new_fault;
      fault_count_++;
      good_streak_ = 0;
      if (first_fault_ == Fault::NONE) {
        first_fault_ = new_fault;
      }
    }

    Config config_;
    Fault fault_{Fault::NONE};
    Fault first_fault_{Fault::NONE};
    uint32_t fault_count_{0};
    int failed_streak_{0};
    int good_streak_{0};
    int identical_streak_{0};
    bool have_last_{false};
    float last_x_{0};
    float last_y_{0};
    int stale_conversion_streak_{0};
    bool have_last_conversion_{false};
    uint8_t last_conversion_{0};
  };

  /// Applies completed calibration results to an already-constructed
  /// espp::Joystick -- e.g. after a fresh interactive recalibration
  /// (following clear() + calibrate()) -- without needing to destroy and
  /// rebuild the Joystick (and everything downstream of it, like the USB/HID
  /// setup).
  ///
  /// This goes through Joystick::set_calibration() rather than rebuilding a
  /// Joystick::Config from scratch, because set_calibration() (like
  /// set_type()) zeroes the per-axis FloatRangeMapper deadbands whenever the
  /// joystick's type is CIRCULAR -- which is exactly what espp::Joystick's
  /// own class documentation recommends ("it's recommended to set the
  /// individual x/y calibration deadzones to be 0 and to only use the
  /// deadzone_radius field"). Joystick's plain constructor does NOT perform
  /// this zeroing, so prefer this function (or at least call it once right
  /// after construction) instead of relying on the constructor alone.
  ///
  /// This overload uses the calibration-derived deadzones (center.deadzone /
  /// range.deadzone) verbatim. Prefer the DeviceSettings-aware overload
  /// below once manual deadzone overrides are in play, so a live-edited
  /// override actually takes effect.
  ///
  /// @note Does not change the joystick's type or its get_values function.
  ///       The joystick must already have been constructed with
  ///       Type::CIRCULAR (e.g. via make_joystick_config()) for the
  ///       deadband-zeroing in set_calibration() to actually trigger.
  static void apply_calibration(espp::Joystick &js, const CenterResult &center,
                                const RangeResult &range) {
    js.set_calibration(
        espp::FloatRangeMapper::Config{.center = center.effective_center_x(),
                                       .minimum = center.effective_center_x() + range.min_x,
                                       .maximum = center.effective_center_x() + range.max_x},
        espp::FloatRangeMapper::Config{.center = center.effective_center_y(),
                                       .minimum = center.effective_center_y() + range.min_y,
                                       .maximum = center.effective_center_y() + range.max_y},
        center.deadzone, range.deadzone);
  }

  /// Same as the three-argument apply_calibration() above, but resolves the
  /// center/range deadzones through DeviceSettings first -- so a manual
  /// deadzone override set via set_manual_offset()-style live editing (e.g.
  /// from a console/browser UI) actually reaches the joystick, instead of
  /// always using the raw calibration-derived values. Use this overload
  /// once DeviceSettings is in play; use the plain three-argument overload
  /// only where no DeviceSettings exists yet.
  static void apply_calibration(espp::Joystick &js, const CenterResult &center,
                                const RangeResult &range, const DeviceSettings &settings) {
    js.set_calibration(
        espp::FloatRangeMapper::Config{.center = center.effective_center_x(),
                                       .minimum = center.effective_center_x() + range.min_x,
                                       .maximum = center.effective_center_x() + range.max_x},
        espp::FloatRangeMapper::Config{.center = center.effective_center_y(),
                                       .minimum = center.effective_center_y() + range.min_y,
                                       .maximum = center.effective_center_y() + range.max_y},
        settings.effective_center_deadzone(center), settings.effective_range_deadzone(range));
  }

  /// Builds the espp::Joystick config from completed calibration results.
  /// The caller supplies get_values since it typically closes over a sensor
  /// object (e.g. a TMAG5273) that this class doesn't own. Uses the
  /// calibration-derived deadzones verbatim; see the DeviceSettings-aware
  /// overload below to honor manual deadzone overrides from construction
  /// onward.
  ///
  /// @note Use this for the initial construction of the Joystick only. To
  ///       push a new calibration onto an already-constructed Joystick (e.g.
  ///       after recalibrating at runtime), use apply_calibration() instead
  ///       -- it goes through Joystick::set_calibration(), which correctly
  ///       zeroes the per-axis deadbands for CIRCULAR joysticks, unlike
  ///       constructing a fresh Joystick::Config and assigning it directly.
  static espp::Joystick::Config
  make_joystick_config(const CenterResult &center, const RangeResult &range,
                       std::function<bool(float *, float *)> get_values) {
    return espp::Joystick::Config{
        .x_calibration = {.center = center.effective_center_x(),
                          .minimum = center.effective_center_x() + range.min_x,
                          .maximum = center.effective_center_x() + range.max_x},
        .y_calibration = {.center = center.effective_center_y(),
                          .minimum = center.effective_center_y() + range.min_y,
                          .maximum = center.effective_center_y() + range.max_y},
        .type = espp::Joystick::Type::CIRCULAR,
        .center_deadzone_radius = center.deadzone,
        .range_deadzone = range.deadzone,
        .get_values = std::move(get_values),
    };
  }

  /// Same as make_joystick_config() above, but resolves the center/range
  /// deadzones through DeviceSettings first (manual override if set, else
  /// the calibration-derived value) -- prefer this overload once
  /// DeviceSettings is in play.
  static espp::Joystick::Config
  make_joystick_config(const CenterResult &center, const RangeResult &range,
                       const DeviceSettings &settings,
                       std::function<bool(float *, float *)> get_values) {
    return espp::Joystick::Config{
        .x_calibration = {.center = center.effective_center_x(),
                          .minimum = center.effective_center_x() + range.min_x,
                          .maximum = center.effective_center_x() + range.max_x},
        .y_calibration = {.center = center.effective_center_y(),
                          .minimum = center.effective_center_y() + range.min_y,
                          .maximum = center.effective_center_y() + range.max_y},
        .type = espp::Joystick::Type::CIRCULAR,
        .center_deadzone_radius = settings.effective_center_deadzone(center),
        .range_deadzone = settings.effective_range_deadzone(range),
        .get_values = std::move(get_values),
    };
  }

  /// Convenience: builds a path for the calibration file under espp's
  /// mounted file system root (e.g. "/<partition_label>/omega_calibration.cfg").
  /// Requires that espp::FileSystem's partition/label is already set up
  /// correctly (see FileSystem::get_root_path()). For the separate,
  /// independently-persisted live settings (deadzone overrides, nudge
  /// tuning, input mode), see DeviceSettings::default_path().
  static std::filesystem::path default_path(const std::string &filename = "omega_calibration.cfg") {
    return espp::FileSystem::get().get_root_path() / filename;
  }

  /// Saves completed calibration results to a simple "key=value" text file
  /// at the given path (e.g. under espp::FileSystem::get().get_root_path()).
  /// Atomically replaces any existing file at that path.
  static bool save(const CenterResult &center, const RangeResult &range,
                   const std::filesystem::path &path, std::error_code &ec) {
    ec.clear();

    return write_file_atomically(path, ec, [&](std::ostream &out) {
      out << "schema=" << CALIBRATION_SCHEMA_VERSION << "\n";
      out << "center_x=" << center.center_x << "\n";
      out << "center_y=" << center.center_y << "\n";
      out << "center_noise_radius=" << center.noise_radius << "\n";
      out << "center_deadzone=" << center.deadzone << "\n";
      out << "center_manual_offset_x=" << center.manual_offset_x << "\n";
      out << "center_manual_offset_y=" << center.manual_offset_y << "\n";
      out << "range_min_x=" << range.min_x << "\n";
      out << "range_max_x=" << range.max_x << "\n";
      out << "range_min_y=" << range.min_y << "\n";
      out << "range_max_y=" << range.max_y << "\n";
      out << "range_usable_radius=" << range.usable_radius << "\n";
      out << "range_reliable_max_radius=" << range.reliable_max_radius << "\n";
      out << "range_normalized_max_radius=" << range.normalized_max_radius << "\n";
      out << "range_deadzone=" << range.deadzone << "\n";
      out << "range_self_calibrated=" << (range.self_calibrated ? 1 : 0) << "\n";
    });
  }

  /// Loads calibration results previously written by save(). Only the
  /// fields needed to reconstruct a Joystick config are required; the
  /// diagnostic fields (noise_radius, usable_radius, etc.) are restored
  /// when present but default to 0 otherwise (a missing usable radius is
  /// worked out from the range bounds). Returns false (with ec set) if the
  /// file can't be opened, can't be parsed, or is missing a required field.
  ///
  /// A file that parses but fails check_usable() also returns false, with
  /// Error::calibration_unusable: center and range then hold what the file
  /// says (so a caller can keep its manual offset), but must not be used to
  /// drive the output. The file is left in place.
  static bool load(CenterResult &center, RangeResult &range, const std::filesystem::path &path,
                   std::error_code &ec) {
    ec.clear();

    std::ifstream in(path);
    if (!in.is_open()) {
      ec = make_error_code(Error::file_open_failed);
      return false;
    }

    std::unordered_map<std::string, float> values;
    std::string line;
    while (std::getline(in, line)) {
      const auto eq = line.find('=');
      if (eq == std::string::npos) {
        continue;
      }
      const std::string key = line.substr(0, eq);
      const std::string value_str = line.substr(eq + 1);

      char *parse_end = nullptr;
      const float value = std::strtof(value_str.c_str(), &parse_end);
      if (parse_end == value_str.c_str()) {
        // No characters were consumed -> not a valid float.
        ec = make_error_code(Error::file_parse_failed);
        return false;
      }
      values[key] = value;
    }
    if (!check_schema(values, CALIBRATION_SCHEMA_VERSION, CALIBRATION_SCHEMA_VERSION, ec)) {
      return false;
    }

    static const std::vector<std::string> required = {
        "center_x",    "center_y",    "center_deadzone", "range_min_x",
        "range_max_x", "range_min_y", "range_max_y",     "range_deadzone",
    };
    for (const auto &key : required) {
      if (values.find(key) == values.end()) {
        ec = make_error_code(Error::file_missing_field);
        return false;
      }
    }

    center.center_x = values["center_x"];
    center.center_y = values["center_y"];
    center.noise_radius =
        values.count("center_noise_radius") ? values["center_noise_radius"] : 0.0f;
    center.deadzone = values["center_deadzone"];
    center.manual_offset_x =
        values.count("center_manual_offset_x") ? values["center_manual_offset_x"] : 0.0f;
    center.manual_offset_y =
        values.count("center_manual_offset_y") ? values["center_manual_offset_y"] : 0.0f;

    range.min_x = values["range_min_x"];
    range.max_x = values["range_max_x"];
    range.min_y = values["range_min_y"];
    range.max_y = values["range_max_y"];
    range.usable_radius = values.count("range_usable_radius")
                              ? values["range_usable_radius"]
                              : std::min({std::abs(range.min_x), std::abs(range.max_x),
                                          std::abs(range.min_y), std::abs(range.max_y)});
    range.reliable_max_radius =
        values.count("range_reliable_max_radius") ? values["range_reliable_max_radius"] : 0.0f;
    range.normalized_max_radius =
        values.count("range_normalized_max_radius") ? values["range_normalized_max_radius"] : 0.0f;
    range.deadzone = values["range_deadzone"];
    range.sector_max_radius.clear(); // not persisted; diagnostic only
    // Without the key, a sweep's reach, which does not learn (D27).
    range.self_calibrated =
        values.count("range_self_calibrated") && values["range_self_calibrated"] != 0.0f;

    return check_usable(center, range, ec, LOAD_RATIO_TOLERANCE);
  }

  /// Deletes the persisted calibration file at the given path, so the next
  /// load() finds none and the device waits for a calibration (e.g. from a
  /// "hold button at boot to recalibrate" check, or a debug/console
  /// command). It is not an error for the file to already be missing:
  /// this returns true in that case too. Returns false (with ec set) only
  /// if the file exists but couldn't actually be removed.
  static bool clear(const std::filesystem::path &path, std::error_code &ec) {
    ec.clear();

    std::error_code exists_ec;
    if (!std::filesystem::exists(path, exists_ec)) {
      // Nothing to clear.
      return true;
    }

    if (!espp::FileSystem::get().remove(path, ec)) {
      if (!ec) {
        // FileSystem::remove() didn't set a specific error; report a
        // generic failure rather than silently claiming success.
        ec = make_error_code(Error::file_write_failed);
      }
      return false;
    }
    return true;
  }

protected:
  void message(const std::string &text) const {
    if (message_) {
      message_(text);
    } else {
      logger_.info(text);
    }
  }

  // ---- progress bookkeeping (see Config::progress) --------------------------

  /// Enters a stage: resets its clock and reports it.
  void begin_stage(Stage stage, std::chrono::milliseconds total) {
    progress_.stage = stage;
    progress_.stage_total_ms = static_cast<uint32_t>(total.count());
    progress_.finish_available = stage == Stage::RANGE_SWEEP && finish_requested_ != nullptr;
    stage_elapsed_ = std::chrono::milliseconds(0);
    progress_.stage_elapsed_ms = 0;
    emit_progress();
  }

  /// Sleeps through sleep_, counts the time towards the stage, and reports
  /// progress once PROGRESS_PERIOD has passed since the last report.
  void wait(std::chrono::milliseconds d) {
    sleep_(d);
    stage_elapsed_ += d;
    progress_.stage_elapsed_ms = static_cast<uint32_t>(stage_elapsed_.count());
    if (progress_fn_ && stage_elapsed_ - last_emit_ >= PROGRESS_PERIOD) {
      emit_progress();
    }
  }

  /// A settle pause. Without a progress callback it is one sleep (as it
  /// always was); with one it is PROGRESS_PERIOD slices, each after a read
  /// that keeps the reported raw position live. The total slept is the same.
  void settle(std::chrono::milliseconds total) {
    if (!progress_fn_) {
      wait(total);
      return;
    }
    while (stage_elapsed_ < total) {
      float x = 0.0f, y = 0.0f;
      const bool ok = read_(&x, &y);
      note_raw(ok, x, y);
      wait(std::min<std::chrono::milliseconds>(PROGRESS_PERIOD, total - stage_elapsed_));
    }
  }

  void note_raw(bool ok, float x, float y) {
    progress_.raw_valid = ok;
    if (ok) {
      progress_.raw_x = x;
      progress_.raw_y = y;
    }
  }

  void emit_progress() {
    last_emit_ = stage_elapsed_;
    if (progress_fn_) {
      progress_fn_(progress_);
    }
  }

  ReadFunction read_;
  MessageFunction message_;
  SleepFunction sleep_;
  ProgressFunction progress_fn_;
  FinishPollFunction finish_requested_;
  mutable espp::Logger logger_;
  Progress progress_{};
  std::chrono::milliseconds stage_elapsed_{0};
  std::chrono::milliseconds last_emit_{0};
};

} // namespace espp

namespace std {
template <> struct is_error_code_enum<espp::OmegaCalibration::Error> : true_type {};
} // namespace std