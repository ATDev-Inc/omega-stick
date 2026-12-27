// OmegaCalibration measurement math: center_calibration, range_calibration,
// finalize_center_deadzone, the manual offset helpers, MedianFilter3 and the
// error category. The sensor is a deterministic fake ReadFunction and the
// settle/sample sleeps are replaced by a recorder, so the suite stays fast.
//
// Expected values come from the algorithm as documented in
// omega_calibration.hpp (percentile rules, margins, clamps), not from running
// the code and pasting its output.

#include <chrono>
#include <cmath>
#include <cstdint>
#include <functional>
#include <limits>
#include <random>
#include <string>
#include <system_error>
#include <vector>

#include "omega_calibration.hpp"
#include "test_harness.hpp"
#include "test_support.hpp"

using Cal = espp::OmegaCalibration;
using std::chrono::milliseconds;

namespace {

constexpr float kPi = 3.14159265358979323846f;

/// Deterministic noise: a fixed LCG (Numerical Recipes constants) mapped to [-1, 1).
struct Lcg {
  std::uint32_t state;
  explicit Lcg(std::uint32_t seed)
      : state(seed) {}
  float next() {
    state = state * 1664525u + 1013904223u;
    return static_cast<float>(state >> 8) / 8388608.0f - 1.0f;
  }
};

/// Records what the calibration routine asked for instead of doing it.
struct Recorder {
  std::vector<milliseconds> sleeps;
  std::vector<std::string> messages;

  milliseconds total_sleep() const {
    milliseconds sum{0};
    for (const auto &s : sleeps) {
      sum += s;
    }
    return sum;
  }
  bool said(const std::string &text) const {
    for (const auto &m : messages) {
      if (m == text) {
        return true;
      }
    }
    return false;
  }
};

Cal::Config make_config(Recorder &rec, Cal::ReadFunction read) {
  return Cal::Config{.read = std::move(read),
                     .message = [&rec](const std::string &m) { rec.messages.push_back(m); },
                     .sleep = [&rec](milliseconds d) { rec.sleeps.push_back(d); },
                     .verbosity = espp::Logger::Verbosity::NONE};
}

using Point = std::pair<float, float>;

/// Replays a list of points, repeating the last one once exhausted.
Cal::ReadFunction replay(std::vector<Point> points) {
  return [points = std::move(points), i = std::size_t{0}](float *x, float *y) mutable {
    const Point &p = points[std::min(i, points.size() - 1)];
    ++i;
    *x = p.first;
    *y = p.second;
    return true;
  };
}

/// Center phase: uniform noise of +-amplitude around (cx, cy). Both
/// center_calibration phases (center, then noise) read from this.
struct NoisyCenter {
  float cx{}, cy{}, amplitude{};
  Lcg rng{12345u};
  void operator()(float *x, float *y) {
    *x = cx + amplitude * rng.next();
    *y = cy + amplitude * rng.next();
  }
};

/// A sweep with one point per angular sector, at the sector's mid angle, with
/// radius radii[k]. Every point is repeated three times so the 3-sample median
/// filter returns each point unchanged. Mid-sector angles stay well away from
/// the sector boundaries.
std::vector<Point> sector_sweep(float cx, float cy, const std::vector<float> &radii) {
  std::vector<Point> pts;
  for (std::size_t k = 0; k < radii.size(); ++k) {
    const float angle = (static_cast<float>(k) + 0.5f) * 2.0f * kPi / 32.0f;
    const Point p{cx + radii[k] * std::cos(angle), cy + radii[k] * std::sin(angle)};
    for (int rep = 0; rep < 3; ++rep) {
      pts.push_back(p);
    }
  }
  return pts;
}

std::vector<float> constant_radii(int sectors, float r) {
  return std::vector<float>(static_cast<std::size_t>(sectors), r);
}

Cal::CenterResult center_at(float cx, float cy) {
  Cal::CenterResult c;
  c.center_x = cx;
  c.center_y = cy;
  return c;
}

/// Distance from a sector mid-angle to the nearest axis is half a sector
/// (pi / 32), so with a constant sector radius r every axis extreme is
/// r * cos(pi / 32).
float axis_extreme(float r) { return r * std::cos(kPi / 32.0f); }

} // namespace

// ---- MedianFilter3 ---------------------------------------------------------

TEST(median3_passes_the_first_three_samples_unfiltered) {
  Cal::MedianFilter3 f;
  CHECK_NEAR(f.update(1.0f), 1.0f, 0.0);
  CHECK_NEAR(f.update(100.0f), 100.0f, 0.0); // a spike this early cannot be rejected
  CHECK_NEAR(f.update(2.0f), 2.0f, 0.0);
}

TEST(median3_rejects_a_single_sample_spike) {
  Cal::MedianFilter3 f;
  f.update(5.0f);
  f.update(5.0f);
  f.update(5.0f);
  CHECK_NEAR(f.update(1000.0f), 5.0f, 0.0); // window {1000, 5, 5}
  CHECK_NEAR(f.update(5.0f), 5.0f, 0.0);    // window {1000, 5, 5} again
  CHECK_NEAR(f.update(5.0f), 5.0f, 0.0);    // window {5, 5, 5}
}

TEST(median3_passes_a_sustained_step_one_sample_late) {
  Cal::MedianFilter3 f;
  f.update(0.0f);
  f.update(0.0f);
  f.update(0.0f);
  CHECK_NEAR(f.update(9.0f), 0.0f, 0.0); // window {9, 0, 0}
  CHECK_NEAR(f.update(9.0f), 9.0f, 0.0); // window {9, 9, 0}
  CHECK_NEAR(f.update(9.0f), 9.0f, 0.0);
}

TEST(median3_passes_a_monotonic_ramp_delayed_by_one_sample) {
  Cal::MedianFilter3 f;
  f.update(1.0f);
  f.update(2.0f);
  f.update(3.0f);
  CHECK_NEAR(f.update(4.0f), 3.0f, 0.0); // median of {4, 2, 3}
  CHECK_NEAR(f.update(5.0f), 4.0f, 0.0); // median of {4, 5, 3}
}

TEST(median3_reset_restarts_the_passthrough_phase) {
  Cal::MedianFilter3 f;
  for (int i = 0; i < 6; ++i) {
    f.update(5.0f);
  }
  f.reset();
  CHECK_NEAR(f.update(77.0f), 77.0f, 0.0); // unfiltered again
}

// ---- error category --------------------------------------------------------

TEST(error_category_messages) {
  using E = Cal::Error;
  const auto msg = [](E e) { return Cal::make_error_code(e).message(); };
  CHECK_EQ(msg(E::read_failure), std::string("sensor read failed"));
  CHECK_EQ(msg(E::no_center_samples), std::string("no valid center samples"));
  CHECK_EQ(msg(E::no_center_noise_samples), std::string("no valid center-noise samples"));
  CHECK_EQ(msg(E::no_range_samples),
           std::string("insufficient angular coverage during range calibration"));
  CHECK_EQ(msg(E::file_open_failed), std::string("failed to open file"));
  CHECK_EQ(msg(E::file_write_failed), std::string("failed to write file"));
  CHECK_EQ(msg(E::file_parse_failed), std::string("failed to parse file"));
  CHECK_EQ(msg(E::file_missing_field), std::string("file is missing a required field"));
  CHECK_EQ(msg(E::unsupported_schema),
           std::string("file was written by newer firmware (unsupported schema)"));
  CHECK_EQ(msg(E::outdated_schema),
           std::string("calibration was saved by older firmware in different units; "
                       "the stick needs calibrating again"));
  CHECK_EQ(msg(static_cast<E>(99)), std::string("unknown error"));
  CHECK_EQ(std::string(Cal::make_error_code(E::read_failure).category().name()),
           std::string("OmegaCalibration"));
}

// ---- tilt_angles -----------------------------------------------------------

TEST(tilt_angles_are_the_field_direction_in_degrees) {
  float x = 0, y = 0;
  CHECK(Cal::tilt_angles(0.0f, 0.0f, 50.0f, x, y));
  CHECK_NEAR(x, 0.0f, 1e-6);
  CHECK_NEAR(y, 0.0f, 1e-6);
  CHECK(Cal::tilt_angles(50.0f, -50.0f, 50.0f, x, y)); // 45 degrees each way
  CHECK_NEAR(x, 45.0f, 1e-4);
  CHECK_NEAR(y, -45.0f, 1e-4);
  CHECK(Cal::tilt_angles(10.0f, 0.0f, 10.0f * std::sqrt(3.0f), x, y));
  CHECK_NEAR(x, 30.0f, 1e-4);
}

// The reason for tilt angles: a stronger or weaker magnet (or sensor gain)
// scales every field component together and leaves the position unchanged.
TEST(tilt_angles_do_not_depend_on_field_strength) {
  float x1 = 0, y1 = 0, x2 = 0, y2 = 0;
  CHECK(Cal::tilt_angles(12.0f, -7.0f, 60.0f, x1, y1));
  CHECK(Cal::tilt_angles(12.0f * 2.5f, -7.0f * 2.5f, 60.0f * 2.5f, x2, y2));
  CHECK_NEAR(x1, x2, 1e-4);
  CHECK_NEAR(y1, y2, 1e-4);
  CHECK(Cal::tilt_angles(12.0f * 0.2f, -7.0f * 0.2f, 60.0f * 0.2f, x2, y2));
  CHECK_NEAR(x1, x2, 1e-4);
  CHECK_NEAR(y1, y2, 1e-4);
}

TEST(tilt_angles_ignore_the_magnet_polarity) {
  float x1 = 0, y1 = 0, x2 = 0, y2 = 0;
  CHECK(Cal::tilt_angles(12.0f, -7.0f, 60.0f, x1, y1));
  CHECK(Cal::tilt_angles(12.0f, -7.0f, -60.0f, x2, y2));
  CHECK_NEAR(x1, x2, 1e-6);
  CHECK_NEAR(y1, y2, 1e-6);
}

// A field too weak along Z has no reliable direction (or the magnet is gone):
// refused like a failed read, and the outputs are left alone.
TEST(tilt_angles_refuse_a_weak_z_field_and_non_finite_values) {
  float x = 123.0f, y = 456.0f;
  const float weak = Cal::MIN_TILT_FIELD_Z_MT * 0.9f;
  CHECK(!Cal::tilt_angles(30.0f, 30.0f, weak, x, y));
  CHECK(!Cal::tilt_angles(30.0f, 30.0f, -weak, x, y));
  CHECK(!Cal::tilt_angles(0.0f, 0.0f, 0.0f, x, y));
  CHECK(!Cal::tilt_angles(std::nanf(""), 0.0f, 50.0f, x, y));
  CHECK(!Cal::tilt_angles(0.0f, std::numeric_limits<float>::infinity(), 50.0f, x, y));
  CHECK(!Cal::tilt_angles(0.0f, 0.0f, std::numeric_limits<float>::infinity(), x, y));
  CHECK_NEAR(x, 123.0f, 0.0);
  CHECK_NEAR(y, 456.0f, 0.0);
  CHECK(Cal::tilt_angles(0.0f, 0.0f, Cal::MIN_TILT_FIELD_Z_MT, x, y)); // the limit itself is fine
}

// ---- AutoCalibrator (self-calibration, D27) --------------------------------

namespace {

// Feeds `n` readings at (x, y) to seek_center(), with a +/-`jitter` wobble on
// x. Returns whether the last one found the center.
bool feed_still(Cal::AutoCalibrator &a, Cal::CenterResult &c, Cal::RangeResult &r, int n, float x,
                float y, float jitter = 0.0f) {
  bool found = false;
  for (int i = 0; i < n; ++i) {
    found = a.seek_center(x + ((i % 2) ? jitter : -jitter), y, c, r);
  }
  return found;
}

// Lets the stick rest at (x, y) for a window, pushes it `away` along x and
// lets it go again: what it takes for (x, y) to become the center. Returns
// whether it did, at most half a window after the release.
bool find_center(Cal::AutoCalibrator &a, Cal::CenterResult &c, Cal::RangeResult &r, float x,
                 float y, float jitter = 0.0f, float away = 1.0f) {
  const int window = a.config().center_window;
  if (feed_still(a, c, r, window, x, y, jitter) ||
      feed_still(a, c, r, window / 4, x + away, y, jitter)) {
    return false; // too early
  }
  for (int i = 0; i < window / 2; ++i) {
    if (a.seek_center(x + ((i % 2) ? jitter : -jitter), y, c, r)) {
      return true;
    }
  }
  return false;
}

// Learns from three identical readings (so the median filter passes them).
bool learn3(Cal::AutoCalibrator &a, float x, float y, Cal::CenterResult &c, Cal::RangeResult &r) {
  bool grew = false;
  for (int i = 0; i < 3; ++i) {
    grew = a.learn(x, y, c, r) || grew;
  }
  return grew;
}

// One push out to (x, y) and back to the center; true if the reach changed.
bool push(Cal::AutoCalibrator &a, float x, float y, Cal::CenterResult &c, Cal::RangeResult &r) {
  const bool out = learn3(a, x, y, c, r);
  return learn3(a, 0.0f, 0.0f, c, r) || out;
}

// A usable self-found calibration (which learns) centered on (0, 0).
void usable(Cal::CenterResult &c, Cal::RangeResult &r, float reach, float noise = 0.1f) {
  c = {};
  c.noise_radius = noise;
  r = {};
  r.min_x = -reach;
  r.max_x = reach;
  r.min_y = -reach;
  r.max_y = reach;
  r.usable_radius = reach;
  r.self_calibrated = true;
}

// An AutoCalibrator that shrinks after 3 short pushes (the default, spelled
// out so the tests of shrinking do not depend on it).
Cal::AutoCalibrator shrinking() {
  Cal::AutoCalibrator::Config cfg;
  cfg.shrink_after_pushes = 3;
  return Cal::AutoCalibrator(cfg);
}

// Deterministic Gaussian sensor noise, the same on every standard library
// (std::normal_distribution is not): Box-Muller over std::mt19937.
struct Gauss {
  std::mt19937 rng;
  explicit Gauss(std::uint32_t seed)
      : rng(seed) {}
  float operator()(float sigma) {
    const double u1 = (static_cast<double>(rng()) + 1.0) / 4294967297.0;
    const double u2 = static_cast<double>(rng()) / 4294967296.0;
    return static_cast<float>(sigma * std::sqrt(-2.0 * std::log(u1)) *
                              std::cos(2.0 * 3.14159265358979323846 * u2));
  }
};

} // namespace

TEST(autocal_seek_center_takes_the_mean_and_spread_of_a_still_window) {
  Cal::AutoCalibrator a;
  const auto cfg = a.config();
  Cal::CenterResult c;
  Cal::RangeResult r;
  // However long it is still, it is not the center before it has been left and
  // come back to: a hand could be holding it.
  CHECK(!feed_still(a, c, r, 5 * cfg.center_window, 3.0f, -2.0f, 0.03f));
  CHECK_NEAR(c.center_x, 0.0f, 0.0); // untouched until found
  CHECK(find_center(a, c, r, 3.0f, -2.0f, 0.03f));
  CHECK(!a.center_proven());
  // The mean of a +/-0.03 wobble is the rest position, and the spread is the
  // noise radius (quiet enough for the default reach).
  CHECK_NEAR(c.center_x, 3.0f, 0.002);
  CHECK_NEAR(c.center_y, -2.0f, 1e-5);
  CHECK_NEAR(c.noise_radius, 0.03f, 0.002);
  CHECK_NEAR(r.max_x, cfg.default_range, 0.0);
  CHECK_NEAR(r.min_x, -cfg.default_range, 0.0);
  CHECK_NEAR(r.max_y, cfg.default_range, 0.0);
  CHECK_NEAR(r.min_y, -cfg.default_range, 0.0);
  CHECK_NEAR(r.usable_radius, cfg.default_range, 0.0);
  CHECK_NEAR(r.deadzone, cfg.range_deadzone, 0.0);
  // The same center deadzone a sweep would derive from that noise and reach.
  CHECK_NEAR(c.deadzone, c.noise_radius * Cal::CENTER_MARGIN / cfg.default_range, 1e-6);
  std::error_code ec;
  CHECK(Cal::check_usable(c, r, ec));
}

TEST(autocal_seek_center_starts_a_noisy_sensor_above_its_noise_floor) {
  Cal::AutoCalibrator a;
  Cal::CenterResult c;
  Cal::RangeResult r;
  // A +/-0.8 wobble is still (under still_radius) but too noisy for the tiny
  // default reach: the start is raised to twice the usable floor.
  // It has to be pushed further than that start to count as pushed away.
  CHECK(find_center(a, c, r, 0.0f, 0.0f, 0.8f, 8.0f));
  CHECK(a.config().default_range < 2.0f * Cal::MIN_USABLE_TO_NOISE_RATIO * c.noise_radius);
  CHECK_NEAR(r.max_x, 2.0f * Cal::MIN_USABLE_TO_NOISE_RATIO * c.noise_radius, 1e-5);
  CHECK_NEAR(r.min_y, -2.0f * Cal::MIN_USABLE_TO_NOISE_RATIO * c.noise_radius, 1e-5);
  std::error_code ec;
  CHECK(Cal::check_usable(c, r, ec));
}

TEST(autocal_first_push_grows_the_tiny_default_to_the_users_reach) {
  Cal::AutoCalibrator a;
  Cal::CenterResult c;
  Cal::RangeResult r;
  CHECK(find_center(a, c, r, 0.0f, 0.0f, 0.02f));
  CHECK_NEAR(r.max_x, a.config().default_range, 0.0);
  // A full push at 5 degrees, reached gradually.
  for (float x = 0.5f; x <= 5.0f; x += 0.5f) {
    learn3(a, x, 0.0f, c, r);
  }
  learn3(a, 0.0f, 0.0f, c, r);
  CHECK_NEAR(r.max_x, 5.0f, 1e-5);
}

// A bench stick whose console calibration measured a full throw of about 1
// degree (-0.95 to +1.11 on X, -1.18 to +1.17 on Y, noise radius 0.022) kept
// the old 2 degree default on every side: no push could pass it, so nothing
// grew and the cursor stayed slow. The default must start below that throw
// so the first push each way finds the stick's own reach.
TEST(autocal_learns_a_one_degree_throw_from_the_first_pushes) {
  Cal::AutoCalibrator a;
  Cal::CenterResult c;
  Cal::RangeResult r;
  CHECK(find_center(a, c, r, -6.2f, 0.9f, 0.01f, 0.5f));
  CHECK(r.max_x < 0.95f);
  struct Push {
    float x, y;
  };
  const Push pushes[] = {{1.105f, 0.0f}, {-0.950f, 0.0f}, {0.0f, 1.167f}, {0.0f, -1.183f}};
  for (const Push &p : pushes) {
    for (int step = 1; step <= 10; ++step) { // pushed out gradually
      const float f = 0.1f * static_cast<float>(step);
      learn3(a, -6.2f + f * p.x, 0.9f + f * p.y, c, r);
    }
    learn3(a, -6.2f, 0.9f, c, r);
  }
  CHECK_NEAR(r.max_x, 1.105f, 1e-3);
  CHECK_NEAR(r.min_x, -0.950f, 1e-3);
  CHECK_NEAR(r.max_y, 1.167f, 1e-3);
  CHECK_NEAR(r.min_y, -1.183f, 1e-3);
}

TEST(autocal_seek_center_keeps_the_manual_offset) {
  Cal::AutoCalibrator a;
  Cal::CenterResult c;
  c.manual_offset_x = 0.5f;
  c.manual_offset_y = -0.25f;
  Cal::RangeResult r;
  CHECK(find_center(a, c, r, 3.0f, 1.0f));
  CHECK_NEAR(c.manual_offset_x, 0.5f, 0.0);
  CHECK_NEAR(c.effective_center_x(), 3.0f, 1e-5);
  CHECK_NEAR(c.effective_center_y(), 1.0f, 1e-5);
}

TEST(autocal_seek_center_rejects_a_window_with_movement) {
  Cal::AutoCalibrator a;
  const auto cfg = a.config();
  Cal::CenterResult c;
  Cal::RangeResult r;
  // One reading beyond still_radius spoils the whole window...
  CHECK(!feed_still(a, c, r, cfg.center_window - 1, 0.0f, 0.0f));
  CHECK(!a.seek_center(cfg.still_radius * 1.5f + 0.1f, 0.0f, c, r));
  // ...and a wobble wider than still_radius never settles.
  CHECK(!feed_still(a, c, r, 3 * cfg.center_window, 0.0f, 0.0f, cfg.still_radius * 1.2f));
  // Left still, pushed and let go, it is found.
  CHECK(find_center(a, c, r, 0.0f, 0.0f));
}

// The review's reproducers (PR #165): a slow push and a held stick used to
// pass the 0.5 s, 1 degree stillness test and become the center.

TEST(autocal_seek_center_rejects_a_slow_push_on_the_mouse_loop) {
  Cal::AutoCalibrator a; // the 2 s mouse window
  Gauss noise(1);
  Cal::CenterResult c;
  Cal::RangeResult r;
  // 4 degrees a second, read every 10 ms, for 6 s (out to 24 degrees).
  bool found = false;
  for (int i = 0; i < 600 && !found; ++i) {
    found = a.seek_center(0.04f * static_cast<float>(i) + noise(0.02f), noise(0.02f), c, r);
  }
  CHECK(!found);
}

TEST(autocal_seek_center_rejects_a_slow_push_on_the_xac_loop) {
  Cal::AutoCalibrator::Config cfg;
  cfg.center_window = 400; // 2 s on the 5 ms XAC loop, as omega_control sets it
  Cal::AutoCalibrator a(cfg);
  Gauss noise(2);
  Cal::CenterResult c;
  Cal::RangeResult r;
  // 8 degrees a second, read every 5 ms, for 3 s.
  bool found = false;
  for (int i = 0; i < 600 && !found; ++i) {
    found = a.seek_center(noise(0.02f), -0.04f * static_cast<float>(i) + noise(0.02f), c, r);
  }
  CHECK(!found);
}

TEST(autocal_seek_center_rejects_a_stick_held_off_center_by_a_hand) {
  Cal::AutoCalibrator a;
  Gauss noise(3);
  Cal::CenterResult c;
  Cal::RangeResult r;
  // Held at 3 degrees for 10 s: a hand sways a little (0.2 degrees at 1 Hz
  // here), far more than the sensor's noise between two readings.
  bool found = false;
  for (int i = 0; i < 1000 && !found; ++i) {
    const float t = 0.01f * static_cast<float>(i);
    found =
        a.seek_center(3.0f + 0.2f * std::sin(2.0f * kPi * t) + noise(0.02f), noise(0.02f), c, r);
  }
  CHECK(!found);
}

// The same at the scale of a real stick, whose full push is about 1 degree: a
// steady hand sways less than the sensor's noise lets through, so stillness
// alone cannot refuse it. Held at half push from power-up, then let go: neither
// place may become the center until the stick has been pushed and let go again.
TEST(autocal_seek_center_does_not_take_a_steadily_held_stick_for_the_center) {
  Cal::AutoCalibrator a;
  Gauss noise(5);
  Cal::CenterResult c;
  Cal::RangeResult r;
  const auto hold = [&](float x, float sway, int readings) {
    for (int i = 0; i < readings; ++i) {
      const float t = 0.01f * static_cast<float>(i);
      if (a.seek_center(x + sway * std::sin(2.0f * kPi * t) + noise(0.0075f), noise(0.0075f), c,
                        r)) {
        return true;
      }
    }
    return false;
  };
  CHECK(!hold(0.5f, 0.02f, 1000));
  CHECK(!hold(0.0f, 0.0f, 1000)); // let go
  CHECK(!hold(0.8f, 0.02f, 100)); // the first push
  CHECK(hold(0.0f, 0.0f, 100));   // let go again: found within a second
  CHECK_NEAR(c.effective_center_x(), 0.0f, 0.01);
  CHECK_NEAR(c.effective_center_y(), 0.0f, 0.01);
}

TEST(autocal_seek_center_prefers_the_place_it_has_been_still_longest) {
  Cal::AutoCalibrator a;
  const int window = a.config().center_window;
  Cal::CenterResult c;
  Cal::RangeResult r;
  // At rest for 4 s, then one push held still for 2 s, let go for a moment,
  // and the same push again: that is still not the center.
  CHECK(!feed_still(a, c, r, 2 * window, 0.0f, 0.0f, 0.01f));
  CHECK(!feed_still(a, c, r, window, 0.8f, 0.0f, 0.01f));
  CHECK(!feed_still(a, c, r, window / 8, 0.0f, 0.0f, 0.01f));
  CHECK(!feed_still(a, c, r, window / 2, 0.8f, 0.0f, 0.01f));
  bool found = false;
  for (int i = 0; i < window / 2 && !found; ++i) {
    found = feed_still(a, c, r, 1, 0.0f, 0.0f);
  }
  CHECK(found);
  CHECK_NEAR(c.effective_center_x(), 0.0f, 0.01);
}

TEST(autocal_doubts_a_center_the_stick_stays_away_from) {
  Cal::AutoCalibrator a;
  const auto cfg = a.config();
  const int quarter = cfg.center_window / 4;
  Cal::CenterResult c;
  Cal::RangeResult r;
  const auto stay = [&](float x, int readings) {
    for (int i = 0; i < readings; ++i) {
      if (a.doubt_center(x + ((i % 2) ? 0.01f : -0.01f), 0.0f, c, r)) {
        return true;
      }
    }
    return false;
  };
  // A hand kept going back to 0.5 degrees, so that became the center.
  CHECK(find_center(a, c, r, 0.5f, 0.0f, 0.01f));
  // Let go, the stick rests at 0: given up after 5 s, not before.
  CHECK(!stay(0.0f, cfg.doubt_after * quarter - 1));
  CHECK(stay(0.0f, 1));
  // The search goes on from there: one push and release finds the real one.
  CHECK(!feed_still(a, c, r, quarter, 0.8f, 0.0f, 0.01f));
  bool found = false;
  for (int i = 0; i < 2 * quarter && !found; ++i) {
    found = feed_still(a, c, r, 1, 0.0f, 0.0f);
  }
  CHECK(found);
  CHECK_NEAR(c.effective_center_x(), 0.0f, 0.02);

  // Settling a little off center (#100), or moving, is no reason for doubt.
  CHECK(!stay(cfg.doubt_distance - 0.05f, 100 * quarter));
  for (int i = 0; i < 100 * quarter; ++i) {
    CHECK(!a.doubt_center(0.5f + 0.3f * std::sin(0.05f * static_cast<float>(i)), 0.0f, c, r));
  }
}

TEST(autocal_a_doubted_center_that_was_right_comes_back_with_its_reach) {
  Cal::AutoCalibrator a;
  const auto cfg = a.config();
  const int quarter = cfg.center_window / 4;
  Cal::CenterResult c;
  Cal::RangeResult r;
  CHECK(find_center(a, c, r, 0.0f, 0.0f, 0.01f));
  learn3(a, 1.0f, 0.0f, c, r);
  CHECK_NEAR(r.max_x, 1.0f, 1e-5);
  // One push held without any sway for 5 s pauses the output...
  bool doubted = false;
  for (int i = 0; i < cfg.doubt_after * quarter; ++i) {
    doubted = a.doubt_center(1.0f, 0.0f, c, r) || doubted;
  }
  CHECK(doubted);
  // ...until it is let go: the same center, and the reach it had learned.
  bool found = false;
  for (int i = 0; i < 2 * quarter && !found; ++i) {
    found = feed_still(a, c, r, 1, 0.0f, 0.0f);
  }
  CHECK(found);
  CHECK_NEAR(c.effective_center_x(), 0.0f, 0.01);
  CHECK_NEAR(r.max_x, 1.0f, 1e-5);
}

TEST(autocal_a_center_is_proven_by_returns_and_rest) {
  Cal::AutoCalibrator a;
  const auto cfg = a.config();
  const int quarter = cfg.center_window / 4;
  Cal::CenterResult c;
  Cal::RangeResult r;
  CHECK(a.center_proven()); // a loaded calibration needs no proof
  CHECK(find_center(a, c, r, 0.0f, 0.0f, 0.01f));
  const auto stay = [&](float x, int quarters) {
    for (int i = 0; i < quarters * quarter; ++i) {
      CHECK(!a.doubt_center(x + ((i % 2) ? 0.01f : -0.01f), 0.0f, c, r));
    }
  };
  stay(0.0f, 2 * cfg.proven_after_rest); // rest alone proves nothing
  CHECK(!a.center_proven());
  a.mark_dirty();
  const auto t0 = std::chrono::steady_clock::time_point{} + std::chrono::hours(1);
  CHECK(!a.should_save(0.0f, t0));
  CHECK(!a.should_save(0.0f, t0 + std::chrono::minutes(1))); // nor is it saved
  for (int i = 0; i < cfg.proven_after_returns; ++i) {
    CHECK(!a.center_proven());
    stay(0.8f, 1);
    stay(0.0f, 1);
  }
  CHECK(a.center_proven());
  CHECK(a.should_save(0.0f, t0 + std::chrono::minutes(2)));
  // A proven center is given up too, later.
  bool doubted = false;
  int readings = 0;
  while (!doubted && readings < 2 * cfg.doubt_proven_after * quarter) {
    doubted = a.doubt_center(0.8f, 0.0f, c, r);
    ++readings;
  }
  CHECK_EQ(readings, cfg.doubt_proven_after * quarter);
}

TEST(autocal_never_doubts_a_sweeps_center) {
  Cal::AutoCalibrator a;
  Cal::CenterResult c;
  Cal::RangeResult r;
  usable(c, r, 1.0f, 0.02f);
  r.self_calibrated = false;
  for (int i = 0; i < 100 * a.config().center_window; ++i) {
    CHECK(!a.doubt_center(0.8f, 0.0f, c, r));
  }
}

TEST(autocal_seek_center_finds_a_noisy_rest_soon_after_the_release) {
  Cal::AutoCalibrator a;
  const int window = a.config().center_window;
  Gauss noise(4);
  Cal::CenterResult c;
  Cal::RangeResult r;
  // Moving for a while, then let go at (1, -2) with Gaussian noise of 0.1
  // degrees per axis, pushed after a window and a quarter and let go again:
  // found at most half a window later.
  for (int i = 0; i < 3 * window; ++i) {
    CHECK(!a.seek_center(0.05f * static_cast<float>(i % 100), 0.0f, c, r));
  }
  const auto rest = [&] { return a.seek_center(1.0f + noise(0.1f), -2.0f + noise(0.1f), c, r); };
  for (int i = 0; i < window + window / 4; ++i) {
    CHECK(!rest());
  }
  for (int i = 0; i < window / 4; ++i) {
    CHECK(!a.seek_center(5.0f + noise(0.1f), -2.0f + noise(0.1f), c, r));
  }
  int readings = 0;
  bool found = false;
  while (!found && readings < 2 * window) {
    found = rest();
    ++readings;
  }
  CHECK(found);
  CHECK(readings <= window / 2);
  CHECK_NEAR(c.center_x, 1.0f, 0.05);
  CHECK_NEAR(c.center_y, -2.0f, 0.05);
  CHECK(r.self_calibrated);
}

TEST(autocal_still_limit_follows_the_noise_between_its_floor_and_cap) {
  Cal::AutoCalibrator a;
  const auto cfg = a.config();
  CHECK_NEAR(a.still_limit(0.0f), cfg.still_floor, 0.0);
  CHECK_NEAR(a.still_limit(0.1f), cfg.still_noise_ratio * 0.1f, 1e-6);
  CHECK_NEAR(a.still_limit(10.0f), cfg.still_radius, 0.0);
}

TEST(autocal_seek_center_restarts_on_a_non_finite_reading) {
  Cal::AutoCalibrator a;
  const auto cfg = a.config();
  Cal::CenterResult c;
  Cal::RangeResult r;
  CHECK(!feed_still(a, c, r, cfg.center_window - 1, 1.0f, 1.0f));
  CHECK(!a.seek_center(std::nanf(""), 1.0f, c, r));
  // The window started again, so this one is one reading short...
  CHECK(!feed_still(a, c, r, cfg.center_window - 1, 1.0f, 1.0f));
  CHECK(!feed_still(a, c, r, cfg.center_window / 4, 3.0f, 1.0f));
  CHECK(!feed_still(a, c, r, cfg.center_window / 2, 1.0f, 1.0f));
  // ...and a whole one is needed.
  CHECK(find_center(a, c, r, 1.0f, 1.0f));
}

TEST(autocal_learn_leaves_a_sweeps_reach_alone) {
  Cal::AutoCalibrator a;
  Cal::CenterResult c;
  Cal::RangeResult r;
  usable(c, r, 8.0f);
  r.self_calibrated = false; // what a console sweep produces
  CHECK(!learn3(a, 12.0f, 0.0f, c, r));
  CHECK_NEAR(r.max_x, 8.0f, 0.0);
  Cal::AutoCalibrator s = shrinking();
  for (int i = 0; i < 4; ++i) {
    CHECK(!push(s, 4.0f, 0.0f, c, r));
  }
  CHECK_NEAR(r.max_x, 8.0f, 0.0);
  CHECK(!a.dirty());
  CHECK(!s.dirty());
}

// A reach that only grew left a side slow on hardware after one hard push,
// so a self-found reach shrinks by default. (A sweep's never does: see
// autocal_learn_leaves_a_sweeps_reach_alone.)
TEST(autocal_a_self_found_reach_recovers_from_a_hard_push_by_default) {
  Cal::AutoCalibrator a;
  CHECK_EQ(a.config().shrink_after_pushes, 3);
  Cal::CenterResult c;
  Cal::RangeResult r;
  usable(c, r, 4.0f);
  CHECK(push(a, 7.0f, 0.0f, c, r)); // one hard push against the stop
  CHECK_NEAR(r.max_x, 7.0f, 1e-5);
  for (int i = 0; i < 3; ++i) {
    push(a, 4.0f, 0.0f, c, r); // ordinary full pushes
  }
  CHECK_NEAR(r.max_x, 4.0f, 1e-5);
}

TEST(autocal_learn_grows_each_side_on_its_own) {
  Cal::AutoCalibrator a;
  Cal::CenterResult c;
  Cal::RangeResult r;
  usable(c, r, 8.0f);
  CHECK(learn3(a, 12.0f, 0.0f, c, r));
  CHECK_NEAR(r.max_x, 12.0f, 1e-5);
  CHECK_NEAR(r.min_x, -8.0f, 0.0);
  CHECK_NEAR(r.max_y, 8.0f, 0.0);
  CHECK_NEAR(r.min_y, -8.0f, 0.0);
  CHECK_NEAR(r.usable_radius, 8.0f, 0.0); // still the weakest side
  CHECK(learn3(a, -5.0f, -20.0f, c, r));  // a diagonal grows y only
  CHECK_NEAR(r.min_y, -20.0f, 1e-5);
  CHECK_NEAR(r.min_x, -8.0f, 0.0);
  CHECK(a.dirty());
}

TEST(autocal_learn_measures_from_the_effective_center) {
  Cal::AutoCalibrator a;
  Cal::CenterResult c;
  Cal::RangeResult r;
  usable(c, r, 8.0f);
  c.center_x = 2.0f;
  c.manual_offset_x = 1.0f; // effective center x = 3
  CHECK(learn3(a, 13.0f, 0.0f, c, r));
  CHECK_NEAR(r.max_x, 10.0f, 1e-5);
}

TEST(autocal_learn_ignores_small_overshoots) {
  Cal::AutoCalibrator a;
  Cal::CenterResult c;
  Cal::RangeResult r;
  usable(c, r, 8.0f);
  CHECK(!learn3(a, 4.0f, -3.0f, c, r)); // inside the reach
  // Past the reach by less than growth_step of it: not worth re-applying.
  CHECK(!learn3(a, 8.0f * (1.0f + a.config().growth_step * 0.5f), 0.0f, c, r));
  CHECK_NEAR(r.max_x, 8.0f, 0.0);
  CHECK_NEAR(r.min_y, -8.0f, 0.0);
  CHECK(!a.dirty());
}

TEST(autocal_learn_shrinks_a_side_after_pushes_that_fall_short) {
  Cal::AutoCalibrator a = shrinking();
  const auto cfg = a.config();
  Cal::CenterResult c;
  Cal::RangeResult r;
  usable(c, r, 8.0f);
  CHECK(learn3(a, 20.0f, 0.0f, c, r)); // say the stick slipped
  CHECK(!learn3(a, 0.0f, 0.0f, c, r));
  CHECK_NEAR(r.max_x, 20.0f, 1e-5);
  // Pushes that go only so far: the side holds until the last
  // shrink_after_pushes of them have all fallen short...
  for (int i = 0; i < cfg.shrink_after_pushes - 1; ++i) {
    CHECK(!push(a, 11.0f + static_cast<float>(i), 0.0f, c, r));
  }
  CHECK_NEAR(r.max_x, 20.0f, 1e-5);
  // ...then comes down to the furthest of them.
  CHECK(push(a, 10.0f, 0.0f, c, r));
  CHECK_NEAR(r.max_x, 11.0f + static_cast<float>(cfg.shrink_after_pushes - 2), 1e-5);
  CHECK_NEAR(r.min_x, -8.0f, 0.0); // the other sides are untouched
  CHECK_NEAR(r.max_y, 8.0f, 0.0);
  CHECK(a.dirty());
}

TEST(autocal_learn_shrinks_a_default_reach_the_stick_cannot_reach) {
  Cal::AutoCalibrator a = shrinking();
  Cal::CenterResult c;
  Cal::RangeResult r;
  usable(c, r, 8.0f);
  for (int i = 0; i < a.config().shrink_after_pushes; ++i) {
    push(a, 0.0f, -5.0f, c, r);
  }
  CHECK_NEAR(r.min_y, -5.0f, 1e-5);
  CHECK_NEAR(r.usable_radius, 5.0f, 1e-5);
}

TEST(autocal_learn_keeps_a_reach_that_one_recent_push_reached) {
  Cal::AutoCalibrator a = shrinking();
  const int n = a.config().shrink_after_pushes;
  Cal::CenterResult c;
  Cal::RangeResult r;
  usable(c, r, 12.0f);
  push(a, 12.0f, 0.0f, c, r);
  for (int i = 0; i < n - 1; ++i) {
    CHECK(!push(a, 8.0f, 0.0f, c, r));
  }
  CHECK_NEAR(r.max_x, 12.0f, 0.0);
  // Once that full push is no longer among the last n, the side shrinks.
  CHECK(push(a, 8.0f, 0.0f, c, r));
  CHECK_NEAR(r.max_x, 8.0f, 1e-5);
}

TEST(autocal_learn_does_not_shrink_for_small_or_diagonal_pushes) {
  Cal::AutoCalibrator a = shrinking();
  const int n = a.config().shrink_after_pushes;
  Cal::CenterResult c;
  Cal::RangeResult r;
  usable(c, r, 12.0f);
  for (int i = 0; i < 3 * n; ++i) {
    CHECK(!push(a, 4.0f, 0.0f, c, r));          // a fine adjustment (1/3 of the reach)
    CHECK(!push(a, 6.0f, 6.0f, c, r));          // a full diagonal: 8.5 off center
    CHECK(!push(a, -8.0f, -8.0f * 0.5f, c, r)); // ~27 degrees off the axis
  }
  CHECK_NEAR(r.max_x, 12.0f, 0.0);
  CHECK_NEAR(r.min_x, -12.0f, 0.0);
  CHECK_NEAR(r.max_y, 12.0f, 0.0);
  CHECK_NEAR(r.min_y, -12.0f, 0.0);
  CHECK(!a.dirty());
}

TEST(autocal_learn_counts_a_push_only_once_it_comes_back) {
  Cal::AutoCalibrator a = shrinking();
  const int n = a.config().shrink_after_pushes;
  Cal::CenterResult c;
  Cal::RangeResult r;
  usable(c, r, 12.0f);
  // Held out at 8 for a long time, wobbling: still one push.
  for (int i = 0; i < 10 * n; ++i) {
    CHECK(!learn3(a, 8.0f + ((i % 2) ? 0.5f : -0.5f), 0.0f, c, r));
  }
  CHECK(!learn3(a, 0.0f, 0.0f, c, r));
  CHECK_NEAR(r.max_x, 12.0f, 0.0);
}

TEST(autocal_learn_never_shrinks_below_the_noise_floor) {
  Cal::AutoCalibrator a = shrinking();
  Cal::CenterResult c;
  Cal::RangeResult r;
  // Noise 1: check_usable wants a reach of at least MIN_USABLE_TO_NOISE_RATIO.
  usable(c, r, 6.0f, 1.0f);
  const float short_push = Cal::MIN_USABLE_TO_NOISE_RATIO * 0.95f; // counts: over 0.4 x 6
  for (int i = 0; i < a.config().shrink_after_pushes; ++i) {
    CHECK(!push(a, short_push, 0.0f, c, r)); // the shrink would be unusable, so refused
  }
  CHECK_NEAR(r.max_x, 6.0f, 0.0);
}

TEST(autocal_reset_forgets_the_pushes) {
  Cal::AutoCalibrator a = shrinking();
  const int n = a.config().shrink_after_pushes;
  Cal::CenterResult c;
  Cal::RangeResult r;
  usable(c, r, 12.0f);
  for (int i = 0; i < n - 1; ++i) {
    push(a, 8.0f, 0.0f, c, r);
  }
  a.reset();
  CHECK(!push(a, 8.0f, 0.0f, c, r));
  CHECK_NEAR(r.max_x, 12.0f, 0.0);
}

TEST(autocal_learn_raises_the_usable_radius_and_shrinks_the_center_deadzone) {
  Cal::AutoCalibrator a;
  Cal::CenterResult c;
  Cal::RangeResult r;
  usable(c, r, 8.0f, 0.2f);
  Cal::finalize_center_deadzone(c, r);
  const float before = c.deadzone;
  learn3(a, 16.0f, 0.0f, c, r);
  learn3(a, -16.0f, 0.0f, c, r);
  learn3(a, 0.0f, 16.0f, c, r);
  learn3(a, 0.0f, -16.0f, c, r);
  CHECK_NEAR(r.usable_radius, 16.0f, 1e-5);
  CHECK_NEAR(c.deadzone, before / 2.0f, 1e-5);
}

TEST(autocal_learn_filters_a_single_spike) {
  Cal::AutoCalibrator a;
  Cal::CenterResult c;
  Cal::RangeResult r;
  usable(c, r, 8.0f);
  for (int i = 0; i < 3; ++i) {
    a.learn(1.0f, 0.0f, c, r); // fill the filter
  }
  CHECK(!a.learn(30.0f, 0.0f, c, r)); // one bad sample
  CHECK(!a.learn(1.0f, 0.0f, c, r));
  CHECK_NEAR(r.max_x, 8.0f, 0.0);
}

TEST(autocal_learn_ignores_resting_noise_and_unusable_calibrations) {
  Cal::AutoCalibrator a;
  Cal::CenterResult c;
  Cal::RangeResult r;
  // A side whose recorded reach is tiny (here below what usable_radius says)
  // is not stretched by noise inside the 3x noise floor.
  usable(c, r, 8.0f, 0.5f);
  r.max_x = 1.2f;
  CHECK(!learn3(a, 1.4f, 0.0f, c, r)); // 1.4 <= 3 x 0.5
  CHECK_NEAR(r.max_x, 1.2f, 0.0);
  // No usable calibration: nothing to refine.
  Cal::AutoCalibrator b;
  Cal::CenterResult c0;
  Cal::RangeResult r0;
  CHECK(!learn3(b, 5.0f, 5.0f, c0, r0));
  CHECK_NEAR(r0.max_x, 0.0f, 0.0);
}

TEST(autocal_should_save_after_rest_and_at_most_once_per_interval) {
  Cal::AutoCalibrator a;
  const auto cfg = a.config();
  const auto t0 = std::chrono::steady_clock::time_point{} + std::chrono::hours(1);
  Cal::CenterResult c;
  Cal::RangeResult r;
  usable(c, r, 8.0f);
  CHECK(!a.should_save(0.0f, t0)); // nothing learned yet
  CHECK(!a.should_save(0.0f, t0 + cfg.save_after_rest * 2));

  learn3(a, 12.0f, 0.0f, c, r);
  const auto t1 = t0 + std::chrono::minutes(5);
  CHECK(!a.should_save(0.5f, t1)); // moving
  CHECK(!a.should_save(0.0f, t1)); // rest starts here
  CHECK(!a.should_save(0.0f, t1 + cfg.save_after_rest - std::chrono::milliseconds(10)));
  CHECK(a.should_save(0.0f, t1 + cfg.save_after_rest));
  CHECK(!a.dirty());

  // Learned again soon after: waits for min_save_interval since that save.
  const auto t2 = t1 + cfg.save_after_rest;
  learn3(a, -12.0f, 0.0f, c, r);
  CHECK(!a.should_save(0.0f, t2 + cfg.save_after_rest * 2));
  CHECK(a.should_save(0.0f, t2 + cfg.min_save_interval));
}

// ---- center_calibration ----------------------------------------------------

TEST(center_calibration_finds_the_center_of_a_noisy_rest_position) {
  constexpr float noise = 0.2f;
  Recorder rec;
  NoisyCenter src{10.0f, -5.0f, noise};
  Cal cal(make_config(rec, [&src](float *x, float *y) {
    src(x, y);
    return true;
  }));

  Cal::CenterResult out;
  std::error_code ec;
  CHECK(cal.center_calibration(out, ec));
  CHECK(!ec);
  // Mean of 200 median-filtered uniform samples: sigma is about 0.01, so a
  // quarter of the noise amplitude is a very safe bound.
  CHECK_NEAR(out.center_x, 10.0f, noise * 0.25);
  CHECK_NEAR(out.center_y, -5.0f, noise * 0.25);
  // The deadzone is only finalized once the usable radius is known.
  CHECK_NEAR(out.deadzone, 0.0f, 0.0);
}

TEST(center_calibration_noise_radius_tracks_the_scatter) {
  constexpr float noise = 0.2f;
  Recorder rec;
  NoisyCenter src{10.0f, -5.0f, noise};
  Cal cal(make_config(rec, [&src](float *x, float *y) {
    src(x, y);
    return true;
  }));

  Cal::CenterResult out;
  std::error_code ec;
  CHECK(cal.center_calibration(out, ec));
  // The 99th-percentile radius can never exceed the corner of the noise square
  // (plus the small center error), and for median-of-3 uniform noise about 5%
  // of samples exceed 0.8 * amplitude on one axis alone, so the 99th
  // percentile of the radius is above that.
  CHECK(out.noise_radius > 0.8f * noise);
  CHECK(out.noise_radius < std::sqrt(2.0f) * noise + 0.05f);
}

TEST(center_calibration_of_a_motionless_stick_has_no_noise) {
  Recorder rec;
  Cal cal(make_config(rec, replay({{10.0f, -5.0f}})));
  Cal::CenterResult out;
  std::error_code ec;
  CHECK(cal.center_calibration(out, ec));
  CHECK_NEAR(out.center_x, 10.0f, 1e-5);
  CHECK_NEAR(out.center_y, -5.0f, 1e-5);
  CHECK_NEAR(out.noise_radius, 0.0f, 1e-5);
}

TEST(center_calibration_noise_radius_uses_the_99th_percentile_index) {
  // Phase 1 (center) is constant at (10, -5). Phase 2 ramps the offset from the
  // center along a 3-4-5 direction: sample i sits at radius m_i = 0.01 * i
  // (0 .. 1.99). A median of three on a monotonic ramp returns the middle
  // sample, so after the three pass-through samples the filtered radius for
  // sample i is m_{i-1}. The sorted list therefore has m_{k-1} at index k
  // (k >= 3), and the documented index is floor((200 - 1) * 0.99) = 197,
  // giving m_196 = 1.96. Using 200 * 0.99 = 198 would give 1.97 instead.
  Recorder rec;
  int n = 0;
  Cal cal(make_config(rec, [&n](float *x, float *y) {
    const int i = n++;
    if (i < Cal::CENTER_SAMPLES) {
      *x = 10.0f;
      *y = -5.0f;
    } else {
      const float m = 0.01f * static_cast<float>(i - Cal::CENTER_SAMPLES);
      *x = 10.0f + 0.6f * m;
      *y = -5.0f + 0.8f * m;
    }
    return true;
  }));

  Cal::CenterResult out;
  std::error_code ec;
  CHECK(cal.center_calibration(out, ec));
  CHECK_NEAR(out.center_x, 10.0f, 1e-5);
  CHECK_NEAR(out.noise_radius, 1.96f, 0.004);
}

TEST(center_calibration_skips_failed_reads) {
  constexpr float noise = 0.2f;
  Recorder rec;
  NoisyCenter src{10.0f, -5.0f, noise};
  int calls = 0;
  Cal cal(make_config(rec, [&](float *x, float *y) {
    if (++calls % 5 == 0) {
      return false; // every fifth read glitches
    }
    src(x, y);
    return true;
  }));

  Cal::CenterResult out;
  std::error_code ec;
  CHECK(cal.center_calibration(out, ec));
  CHECK_NEAR(out.center_x, 10.0f, noise * 0.25);
  CHECK_NEAR(out.center_y, -5.0f, noise * 0.25);
  // A failed read still waits one sample period before retrying.
  CHECK_EQ(rec.sleeps.size(), std::size_t{2 + 2 * Cal::CENTER_SAMPLES});
}

TEST(center_calibration_fails_when_no_center_sample_reads) {
  Recorder rec;
  Cal cal(make_config(rec, [](float *, float *) { return false; }));
  Cal::CenterResult out = center_at(99.0f, 99.0f);
  std::error_code ec;
  CHECK(!cal.center_calibration(out, ec));
  CHECK(support::is_error(ec, Cal::Error::no_center_samples));
  CHECK_NEAR(out.center_x, 99.0f, 0.0); // untouched on failure
}

TEST(center_calibration_fails_when_the_noise_phase_cannot_read) {
  Recorder rec;
  int n = 0;
  Cal cal(make_config(rec, [&n](float *x, float *y) {
    if (n++ >= Cal::CENTER_SAMPLES) {
      return false; // the center phase succeeds, the noise phase never does
    }
    *x = 1.0f;
    *y = 2.0f;
    return true;
  }));
  Cal::CenterResult out = center_at(99.0f, 99.0f);
  std::error_code ec;
  CHECK(!cal.center_calibration(out, ec));
  CHECK(support::is_error(ec, Cal::Error::no_center_noise_samples));
  CHECK_NEAR(out.center_x, 99.0f, 0.0);
}

TEST(center_calibration_clears_a_stale_error_code_on_success) {
  Recorder rec;
  Cal cal(make_config(rec, replay({{1.0f, 1.0f}})));
  Cal::CenterResult out;
  std::error_code ec = Cal::make_error_code(Cal::Error::read_failure);
  CHECK(cal.center_calibration(out, ec));
  CHECK(!ec);
}

TEST(center_calibration_sleep_schedule_matches_the_documented_duration) {
  // Documented: two SETTLE_DELAY pauses plus 2 * CENTER_SAMPLES * SAMPLE_DELAY.
  Recorder rec;
  Cal cal(make_config(rec, replay({{1.0f, 1.0f}})));
  Cal::CenterResult out;
  std::error_code ec;
  CHECK(cal.center_calibration(out, ec));
  CHECK_EQ(rec.sleeps.front(), milliseconds(5000));
  CHECK_EQ(rec.total_sleep(), milliseconds(2 * 5000 + 2 * 200 * 10));
  CHECK(rec.said("Measuring center..."));
}

// ---- range_calibration -----------------------------------------------------

TEST(range_calibration_of_a_full_circle_reports_the_radius) {
  constexpr float R = 30.0f;
  Recorder rec;
  Cal cal(make_config(rec, replay(sector_sweep(10.0f, -5.0f, constant_radii(32, R)))));

  Cal::RangeResult range;
  std::error_code ec;
  CHECK(cal.range_calibration(center_at(10.0f, -5.0f), range, ec));
  CHECK(!ec);

  const float edge = axis_extreme(R);
  CHECK_NEAR(range.max_x, edge, 1e-3);
  CHECK_NEAR(range.min_x, -edge, 1e-3);
  CHECK_NEAR(range.max_y, edge, 1e-3);
  CHECK_NEAR(range.min_y, -edge, 1e-3);
  // The usable radius is the weakest axis extreme.
  CHECK_NEAR(range.usable_radius, edge, 1e-3);
  CHECK_NEAR(range.reliable_max_radius, R, 1e-3);
  // reliable (30) is larger than usable (29.86): the ratio clamps to 1 and the
  // range deadzone is therefore 0.
  CHECK_NEAR(range.normalized_max_radius, 1.0f, 0.0);
  CHECK_NEAR(range.deadzone, 0.0f, 0.0);
  CHECK_EQ(range.sector_max_radius.size(), std::size_t{32});
  for (float r : range.sector_max_radius) {
    CHECK_NEAR(r, R, 1e-3);
  }
}

TEST(range_calibration_reliable_radius_is_the_tenth_percentile_of_sectors) {
  // Four weak sectors (3..6) at radius 28, the other 28 at radius 30. The
  // sorted covered-sector maxima are [28 x4, 30 x28]; the documented index is
  // floor((32 - 1) * 0.10) = 3, which is the last of the weak sectors: 28.
  // The axis extremes come from sectors 0/31, 7/8, 15/16 and 23/24, all radius 30.
  std::vector<float> radii = constant_radii(32, 30.0f);
  for (std::size_t k = 3; k <= 6; ++k) {
    radii[k] = 28.0f;
  }
  Recorder rec;
  Cal cal(make_config(rec, replay(sector_sweep(0.0f, 0.0f, radii))));

  Cal::RangeResult range;
  std::error_code ec;
  CHECK(cal.range_calibration(center_at(0.0f, 0.0f), range, ec));

  const float usable = axis_extreme(30.0f);
  CHECK_NEAR(range.usable_radius, usable, 1e-3);
  CHECK_NEAR(range.reliable_max_radius, 28.0f, 1e-3);
  CHECK_NEAR(range.normalized_max_radius, 28.0f / usable, 1e-4);
  CHECK_NEAR(range.deadzone, 1.0f - 28.0f / usable, 1e-4); // about 0.062, below the clamp
}

TEST(range_calibration_one_weak_direction_does_not_move_the_reliable_radius) {
  // The point of using the 10th percentile: a single dead direction (sector 5
  // at radius 5) is index 0 of the sorted list, and index 3 is still 30.
  std::vector<float> radii = constant_radii(32, 30.0f);
  radii[5] = 5.0f;
  Recorder rec;
  Cal cal(make_config(rec, replay(sector_sweep(0.0f, 0.0f, radii))));

  Cal::RangeResult range;
  std::error_code ec;
  CHECK(cal.range_calibration(center_at(0.0f, 0.0f), range, ec));
  CHECK_NEAR(range.reliable_max_radius, 30.0f, 1e-3);
  CHECK_NEAR(range.deadzone, 0.0f, 0.0);
}

TEST(range_calibration_deadzone_is_clamped_to_the_maximum) {
  // Sectors 0..3 only reach 15, so reliable = 15 and 1 - 15 / 29.86 = 0.50,
  // far above MAX_RANGE_DEADZONE.
  std::vector<float> radii = constant_radii(32, 30.0f);
  for (std::size_t k = 0; k <= 3; ++k) {
    radii[k] = 15.0f;
  }
  Recorder rec;
  Cal cal(make_config(rec, replay(sector_sweep(0.0f, 0.0f, radii))));

  Cal::RangeResult range;
  std::error_code ec;
  CHECK(cal.range_calibration(center_at(0.0f, 0.0f), range, ec));
  CHECK_NEAR(range.reliable_max_radius, 15.0f, 1e-3);
  CHECK(range.normalized_max_radius < 0.6f);
  CHECK_NEAR(range.deadzone, Cal::MAX_RANGE_DEADZONE, 0.0);
}

TEST(range_calibration_measures_relative_to_the_given_center) {
  // The same circle around two different centers gives the same result.
  Recorder rec;
  Cal a(make_config(rec, replay(sector_sweep(0.0f, 0.0f, constant_radii(32, 20.0f)))));
  Cal b(make_config(rec, replay(sector_sweep(-7.0f, 13.0f, constant_radii(32, 20.0f)))));
  Cal::RangeResult ra, rb;
  std::error_code ec;
  CHECK(a.range_calibration(center_at(0.0f, 0.0f), ra, ec));
  CHECK(b.range_calibration(center_at(-7.0f, 13.0f), rb, ec));
  CHECK_NEAR(ra.usable_radius, rb.usable_radius, 1e-3);
  CHECK_NEAR(ra.max_x, rb.max_x, 1e-3);
  CHECK_NEAR(ra.min_y, rb.min_y, 1e-3);
}

TEST(range_calibration_fails_when_no_sample_reads) {
  Recorder rec;
  Cal cal(make_config(rec, [](float *, float *) { return false; }));
  Cal::RangeResult range;
  range.usable_radius = 99.0f;
  std::error_code ec;
  CHECK(!cal.range_calibration(center_at(0.0f, 0.0f), range, ec));
  CHECK(support::is_error(ec, Cal::Error::no_range_samples));
  CHECK_NEAR(range.usable_radius, 99.0f, 0.0);
}

TEST(range_calibration_accepts_exactly_half_the_sectors) {
  // MIN_COVERED_SECTORS = 16: sectors 0..15 is the upper half circle.
  Recorder rec;
  Cal cal(make_config(rec, replay(sector_sweep(0.0f, 0.0f, constant_radii(16, 30.0f)))));
  Cal::RangeResult range;
  std::error_code ec;
  CHECK(cal.range_calibration(center_at(0.0f, 0.0f), range, ec));
}

TEST(range_calibration_rejects_insufficient_sector_coverage) {
  Recorder rec;
  Cal cal(make_config(rec, replay(sector_sweep(0.0f, 0.0f, constant_radii(8, 30.0f)))));
  Cal::RangeResult range;
  std::error_code ec;
  CHECK(!cal.range_calibration(center_at(0.0f, 0.0f), range, ec));
  CHECK(support::is_error(ec, Cal::Error::no_range_samples));
}

TEST(range_calibration_sleep_schedule_matches_the_documented_duration) {
  // The sweep used to be a fixed 2 s window after two SETTLE_DELAY pauses. It
  // is now open-ended after one: this replay ends out at the edge and never
  // comes back to center, so it samples until RANGE_TIMEOUT.
  Recorder rec;
  Cal cal(make_config(rec, replay(sector_sweep(0.0f, 0.0f, constant_radii(32, 30.0f)))));
  Cal::RangeResult range;
  std::error_code ec;
  CHECK(cal.range_calibration(center_at(0.0f, 0.0f), range, ec));
  // One SETTLE_DELAY lead-in pause, then one SAMPLE_DELAY per sample.
  CHECK_EQ(rec.total_sleep(), milliseconds(5000 + 90000));
  CHECK_EQ(rec.sleeps.front(), milliseconds(5000));
  const auto start = [&] {
    for (std::size_t i = 0; i < rec.messages.size(); ++i) {
      if (rec.messages[i] == "START!") {
        return i;
      }
    }
    return rec.messages.size();
  }();
  CHECK(start + 2 == rec.messages.size()); // START!, then STOP!
  CHECK(rec.said("STOP!"));
}

// ---- open-ended range sweep: coverage, release, finish, timeout -----------

namespace {

/// sector_sweep() with every point repeated `reps` times instead of three.
std::vector<Point> sector_sweep_n(float cx, float cy, const std::vector<float> &radii, int reps) {
  std::vector<Point> pts;
  for (std::size_t k = 0; k < radii.size(); ++k) {
    const float angle = (static_cast<float>(k) + 0.5f) * 2.0f * kPi / 32.0f;
    const Point p{cx + radii[k] * std::cos(angle), cy + radii[k] * std::sin(angle)};
    for (int rep = 0; rep < reps; ++rep) {
      pts.push_back(p);
    }
  }
  return pts;
}

/// Appends `n` readings of the stick released at (cx, cy).
std::vector<Point> then_rest(std::vector<Point> pts, float cx, float cy, int n) {
  pts.insert(pts.end(), static_cast<std::size_t>(n), Point{cx, cy});
  return pts;
}

/// With a progress callback the range lead-in reads the sensor once per
/// PROGRESS_PERIOD slice (for the live position) and those reads do not enter
/// the sweep: prepends that many released readings so a replay's sweep starts
/// with the sampling.
std::vector<Point> after_lead_in(const std::vector<Point> &pts) {
  std::vector<Point> out(5000 / 50, Point{0.0f, 0.0f});
  out.insert(out.end(), pts.begin(), pts.end());
  return out;
}

Cal::CenterResult center_with_noise(float cx, float cy, float noise_radius) {
  Cal::CenterResult c = center_at(cx, cy);
  c.noise_radius = noise_radius;
  return c;
}

/// A finish poll that answers true from its `n`th call on, counting calls.
struct FinishAfter {
  int n{};
  int calls{0};
  bool operator()() { return ++calls >= n; }
};

Cal::Config make_progress_config(Recorder &rec, std::vector<Cal::Progress> &reports,
                                 Cal::ReadFunction read, Cal::FinishPollFunction finish = nullptr) {
  return Cal::Config{.read = std::move(read),
                     .message = [&rec](const std::string &m) { rec.messages.push_back(m); },
                     .sleep = [&rec](milliseconds d) { rec.sleeps.push_back(d); },
                     .progress = [&reports](const Cal::Progress &p) { reports.push_back(p); },
                     .finish_requested = std::move(finish),
                     .verbosity = espp::Logger::Verbosity::NONE};
}

constexpr milliseconds kLeadIn{5000}; // the range stage's one SETTLE_DELAY

} // namespace

TEST(range_sweep_constants_are_the_documented_ones) {
  CHECK_EQ(Cal::RANGE_MIN_SAMPLES, 200);
  CHECK_EQ(Cal::RANGE_SECTOR_MIN_SAMPLES, 3);
  CHECK_EQ(milliseconds(Cal::RANGE_RETURN_HOLD), milliseconds(500));
  CHECK_EQ(milliseconds(Cal::RANGE_TIMEOUT), milliseconds(90000));
  CHECK_EQ(milliseconds(Cal::PROGRESS_PERIOD), milliseconds(50));
}

TEST(range_sweep_result_is_not_self_calibrated) {
  // Run over a self-found calibration: the sweep's reach must not go on
  // learning (D27), so the flag is cleared, not carried over.
  Recorder rec;
  Cal cal(
      make_config(rec, replay(then_rest(sector_sweep_n(0.0f, 0.0f, constant_radii(32, 30.0f), 4),
                                        0.0f, 0.0f, 1000))));
  Cal::RangeResult range;
  range.self_calibrated = true;
  std::error_code ec;
  CHECK(cal.range_calibration(center_with_noise(0.0f, 0.0f, 0.1f), range, ec));
  CHECK(!range.self_calibrated);
}

TEST(range_sweep_ends_once_covered_and_released_but_not_before_the_minimum_samples) {
  // A quick circle (4 samples per sector, 128 samples) and then the stick is
  // released. Coverage and the 500 ms release are both met by sample 178, so
  // the sweep runs on to RANGE_MIN_SAMPLES (200) and stops exactly there.
  Recorder rec;
  Cal cal(
      make_config(rec, replay(then_rest(sector_sweep_n(0.0f, 0.0f, constant_radii(32, 30.0f), 4),
                                        0.0f, 0.0f, 1000))));
  Cal::RangeResult range;
  std::error_code ec;
  CHECK(cal.range_calibration(center_with_noise(0.0f, 0.0f, 0.1f), range, ec));
  CHECK(!ec);
  CHECK_EQ(rec.total_sleep(), kLeadIn + Cal::RANGE_MIN_SAMPLES * Cal::SAMPLE_DELAY);
  CHECK_NEAR(range.usable_radius, axis_extreme(30.0f), 1e-3);
}

TEST(range_sweep_ends_after_the_release_hold_once_past_the_minimum) {
  // A slow circle (10 samples per sector, 320 samples), then released. The
  // first released sample still reads the edge (median of three), the second
  // is back at center; RANGE_RETURN_HOLD (50 samples) later the sweep ends.
  Recorder rec;
  Cal cal(
      make_config(rec, replay(then_rest(sector_sweep_n(0.0f, 0.0f, constant_radii(32, 30.0f), 10),
                                        0.0f, 0.0f, 1000))));
  Cal::RangeResult range;
  std::error_code ec;
  CHECK(cal.range_calibration(center_with_noise(0.0f, 0.0f, 0.1f), range, ec));
  CHECK_EQ(rec.total_sleep(), kLeadIn + (320 + 1 + 50) * Cal::SAMPLE_DELAY);
  CHECK_NEAR(range.reliable_max_radius, 30.0f, 1e-3);
}

TEST(range_sweep_without_full_coverage_runs_to_the_timeout_and_is_still_evaluated) {
  // Sectors 0..27 only (one diagonal never reached), then released: rule A
  // needs every sector, so only RANGE_TIMEOUT ends it. 28 sectors pass
  // MIN_COVERED_SECTORS and every axis was reached, so it calibrates.
  Recorder rec;
  Cal cal(make_config(
      rec,
      replay(then_rest(sector_sweep_n(0.0f, 0.0f, constant_radii(28, 30.0f), 4), 0.0f, 0.0f, 1))));
  Cal::RangeResult range;
  std::error_code ec;
  CHECK(cal.range_calibration(center_with_noise(0.0f, 0.0f, 0.1f), range, ec));
  CHECK(!ec);
  CHECK_EQ(rec.total_sleep(), kLeadIn + milliseconds(Cal::RANGE_TIMEOUT));
}

TEST(range_sweep_finish_request_ends_it_early_and_evaluates) {
  // The same partial sweep, but the user presses Done: it ends at once and
  // passes with the 28 sectors it has.
  Recorder rec;
  std::vector<Cal::Progress> reports;
  FinishAfter finish{150};
  Cal cal(make_progress_config(
      rec, reports,
      replay(after_lead_in(
          then_rest(sector_sweep_n(0.0f, 0.0f, constant_radii(28, 30.0f), 4), 0.0f, 0.0f, 1))),
      std::ref(finish)));
  Cal::RangeResult range;
  std::error_code ec;
  CHECK(cal.range_calibration(center_with_noise(0.0f, 0.0f, 0.1f), range, ec));
  CHECK(!ec);
  // Polled once before each sample: the 150th poll comes after 149 samples.
  CHECK_EQ(finish.calls, 150);
  CHECK_EQ(rec.total_sleep(), kLeadIn + 149 * Cal::SAMPLE_DELAY);
  CHECK(reports.back().stage == Cal::Stage::FINISHING);
  CHECK(!reports.back().coverage_complete);
}

TEST(range_sweep_finish_with_half_the_sectors_passes_and_with_fewer_fails) {
  // MIN_COVERED_SECTORS still decides after a finish request.
  {
    Recorder rec;
    FinishAfter finish{100};
    std::vector<Cal::Progress> reports;
    Cal cal(make_progress_config(
        rec, reports,
        replay(after_lead_in(sector_sweep_n(0.0f, 0.0f, constant_radii(16, 30.0f), 4))),
        std::ref(finish)));
    Cal::RangeResult range;
    std::error_code ec;
    CHECK(cal.range_calibration(center_at(0.0f, 0.0f), range, ec));
  }
  {
    Recorder rec;
    FinishAfter finish{100};
    std::vector<Cal::Progress> reports;
    Cal cal(make_progress_config(
        rec, reports,
        replay(after_lead_in(sector_sweep_n(0.0f, 0.0f, constant_radii(8, 30.0f), 4))),
        std::ref(finish)));
    Cal::RangeResult range;
    std::error_code ec;
    CHECK(!cal.range_calibration(center_at(0.0f, 0.0f), range, ec));
    CHECK(support::is_error(ec, Cal::Error::no_range_samples));
    CHECK_EQ(rec.total_sleep(), kLeadIn + 99 * Cal::SAMPLE_DELAY);
  }
}

TEST(range_sweep_of_a_resting_stick_covers_no_sector_and_fails_after_a_finish) {
  // Noise all the way round at 0.056 against a noise radius of 0.08: below
  // the 3x floor (0.24), so not one sector counts as covered.
  Recorder rec;
  std::vector<Cal::Progress> reports;
  FinishAfter finish{300};
  Cal cal(make_progress_config(
      rec, reports,
      replay(after_lead_in(sector_sweep_n(0.0f, 0.0f, constant_radii(32, 0.056f), 6))),
      std::ref(finish)));
  Cal::RangeResult range;
  std::error_code ec;
  CHECK(!cal.range_calibration(center_with_noise(0.0f, 0.0f, 0.08f), range, ec));
  CHECK(support::is_error(ec, Cal::Error::calibration_unusable));
  for (const auto &p : reports) {
    CHECK_EQ(p.covered_mask, 0u);
    CHECK(!p.coverage_complete);
  }
  // The sector maxima still show where the noise went.
  CHECK_NEAR(reports.back().sector_max_radius[5], 0.056f, 1e-4);
}

TEST(range_sweep_covers_a_sector_only_after_three_samples_beyond_the_floor) {
  // Through the median filter: four readings in sector 0 give it five
  // samples (the first sector-8 reading still filters to sector 0), and two
  // readings in sector 8 give it two (the first center reading still filters
  // to sector 8), one short of RANGE_SECTOR_MIN_SAMPLES.
  const float a0 = 0.5f * 2.0f * kPi / 32.0f;
  const float a8 = 8.5f * 2.0f * kPi / 32.0f;
  std::vector<Point> pts(4, Point{30.0f * std::cos(a0), 30.0f * std::sin(a0)});
  pts.insert(pts.end(), 2, Point{30.0f * std::cos(a8), 30.0f * std::sin(a8)});
  pts.push_back({0.0f, 0.0f});
  Recorder rec;
  std::vector<Cal::Progress> reports;
  FinishAfter finish{50};
  Cal cal(make_progress_config(rec, reports, replay(after_lead_in(pts)), std::ref(finish)));
  Cal::RangeResult range;
  std::error_code ec;
  CHECK(!cal.range_calibration(center_with_noise(0.0f, 0.0f, 0.1f), range, ec));
  CHECK_EQ(reports.back().covered_mask, 1u << 0);
  CHECK(reports.back().sector_max_radius[8] > 29.0f); // sampled, just not covered
}

TEST(calibration_progress_walks_the_stages_in_order) {
  // The read follows the stage the sweep last reported: noise around the
  // center until the range sweep, then a slow circle and a release.
  Recorder rec;
  std::vector<Cal::Progress> reports;
  NoisyCenter noise{0.0f, 0.0f, 0.05f};
  const std::vector<Point> sweep =
      then_rest(sector_sweep_n(0.0f, 0.0f, constant_radii(32, 30.0f), 10), 0.0f, 0.0f, 1000);
  std::size_t sweep_i = 0;
  int finish_polls_outside_the_sweep = 0;
  Cal cal(make_progress_config(
      rec, reports,
      [&](float *x, float *y) {
        if (reports.empty() || reports.back().stage != Cal::Stage::RANGE_SWEEP) {
          noise(x, y);
        } else {
          const Point &p = sweep[std::min(sweep_i++, sweep.size() - 1)];
          *x = p.first;
          *y = p.second;
        }
        return true;
      },
      [&] {
        if (reports.back().stage != Cal::Stage::RANGE_SWEEP) {
          ++finish_polls_outside_the_sweep;
        }
        return false;
      }));
  Cal::CenterResult center;
  Cal::RangeResult range;
  std::error_code ec;
  CHECK(cal.calibrate(center, range, ec));
  CHECK_EQ(finish_polls_outside_the_sweep, 0);

  // Stage order, each entered once, at elapsed 0, with its planned length.
  std::vector<Cal::Stage> order;
  for (std::size_t i = 0; i < reports.size(); ++i) {
    if (i == 0 || reports[i].stage != reports[i - 1].stage) {
      order.push_back(reports[i].stage);
      CHECK_EQ(reports[i].stage_elapsed_ms, 0u);
    } else {
      // Within a stage: one report per PROGRESS_PERIOD of sleeps.
      CHECK_EQ(reports[i].stage_elapsed_ms - reports[i - 1].stage_elapsed_ms, 50u);
    }
  }
  const std::vector<Cal::Stage> expected = {Cal::Stage::CENTER_SETTLE, Cal::Stage::CENTER_MEASURE,
                                            Cal::Stage::NOISE_SETTLE,  Cal::Stage::NOISE_MEASURE,
                                            Cal::Stage::RANGE_PREPARE, Cal::Stage::RANGE_SWEEP,
                                            Cal::Stage::FINISHING};
  CHECK(order == expected);
  const auto total_of = [&](Cal::Stage s) {
    for (const auto &p : reports) {
      if (p.stage == s) {
        return p.stage_total_ms;
      }
    }
    return 0xFFFFFFFFu;
  };
  CHECK_EQ(total_of(Cal::Stage::CENTER_SETTLE), 5000u);
  CHECK_EQ(total_of(Cal::Stage::CENTER_MEASURE), 2000u);
  CHECK_EQ(total_of(Cal::Stage::NOISE_SETTLE), 5000u);
  CHECK_EQ(total_of(Cal::Stage::NOISE_MEASURE), 2000u);
  CHECK_EQ(total_of(Cal::Stage::RANGE_PREPARE), 5000u);
  CHECK_EQ(total_of(Cal::Stage::RANGE_SWEEP), 0u);
  CHECK_EQ(total_of(Cal::Stage::FINISHING), 0u);

  uint32_t mask = 0;
  CHECK(!reports.front().raw_valid); // reported on entry, before the first read
  for (const auto &p : reports) {
    CHECK(p.raw_valid || &p == &reports.front());
    const bool range_stage = p.stage >= Cal::Stage::RANGE_PREPARE;
    CHECK_EQ(p.center_valid, range_stage);
    CHECK_EQ(p.finish_available, p.stage == Cal::Stage::RANGE_SWEEP);
    CHECK_EQ(p.covered_mask & mask, mask); // coverage only ever grows
    mask = p.covered_mask;
    if (p.stage < Cal::Stage::RANGE_SWEEP) {
      CHECK_EQ(p.covered_mask, 0u);
      CHECK_NEAR(p.max_x, 0.0f, 0.0);
    }
  }
  const Cal::Progress &last = reports.back();
  CHECK(last.stage == Cal::Stage::FINISHING);
  CHECK(last.coverage_complete);
  CHECK_EQ(last.covered_mask, 0xFFFFFFFFu);
  CHECK_NEAR(last.center_x, center.center_x, 0.0);
  CHECK_NEAR(last.noise_radius, center.noise_radius, 0.0);
  CHECK_NEAR(last.max_x, range.max_x, 0.0);
  CHECK_NEAR(last.sector_max_radius[3], range.sector_max_radius[3], 0.0);

  // Settles are sliced for the countdown; the time slept is unchanged.
  for (const auto &s : rec.sleeps) {
    CHECK(s <= milliseconds(50));
  }
  CHECK_EQ(rec.total_sleep(),
           milliseconds(2 * 5000 + 2 * 2000) + kLeadIn + (320 + 1 + 50) * Cal::SAMPLE_DELAY);
}

TEST(center_calibration_with_progress_keeps_its_documented_duration) {
  Recorder rec;
  std::vector<Cal::Progress> reports;
  Cal cal(make_progress_config(rec, reports, replay({{1.0f, 1.0f}})));
  Cal::CenterResult out;
  std::error_code ec;
  CHECK(cal.center_calibration(out, ec));
  CHECK_EQ(rec.total_sleep(), milliseconds(2 * 5000 + 2 * 200 * 10));
  CHECK_EQ(rec.sleeps.front(), milliseconds(50));
  CHECK(reports.back().stage == Cal::Stage::NOISE_MEASURE);
  CHECK_EQ(reports.back().stage_elapsed_ms, 2000u);
}

TEST(live_progress_reports_the_effective_center_when_given_one) {
  Cal::CenterResult c = center_at(10.0f, -5.0f);
  c.noise_radius = 0.2f;
  Cal::set_manual_offset(c, 0.5f, -0.25f);
  const Cal::Progress p = Cal::live_progress(true, 11.0f, -4.0f, &c);
  CHECK(p.stage == Cal::Stage::LIVE);
  CHECK(p.raw_valid);
  CHECK(p.center_valid);
  CHECK_NEAR(p.raw_x, 11.0f, 0.0);
  CHECK_NEAR(p.center_x, 10.5f, 1e-6);
  CHECK_NEAR(p.center_y, -5.25f, 1e-6);
  CHECK_NEAR(p.noise_radius, 0.2f, 0.0);
  CHECK_EQ(p.covered_mask, 0u);

  CHECK(!p.output_valid); // no mapped output given

  const Cal::Progress q = Cal::live_progress(false, 11.0f, -4.0f);
  CHECK(!q.raw_valid);
  CHECK(!q.center_valid);
  CHECK_NEAR(q.raw_x, 0.0f, 0.0); // a failed read reports no position
}

TEST(live_progress_reports_the_mapped_output_only_with_a_good_read) {
  const Cal::CenterResult c = center_at(10.0f, -5.0f);
  const Cal::MappedOutput out{0.5f, -0.75f};
  const Cal::Progress p = Cal::live_progress(true, 11.0f, -4.0f, &c, &out);
  CHECK(p.output_valid);
  CHECK_NEAR(p.output_x, 0.5f, 0.0);
  CHECK_NEAR(p.output_y, -0.75f, 0.0);
  CHECK_NEAR(p.raw_x, 11.0f, 0.0); // the raw reading is still reported

  // A failed read leaves the joystick's old output in place: not reported.
  const Cal::Progress q = Cal::live_progress(false, 11.0f, -4.0f, &c, &out);
  CHECK(!q.output_valid);
  CHECK_NEAR(q.output_x, 0.0f, 0.0);
  CHECK_NEAR(q.output_y, 0.0f, 0.0);
}

// ---- finalize_center_deadzone ----------------------------------------------

TEST(finalize_center_deadzone_applies_the_margin_over_the_usable_radius) {
  Recorder rec;
  Cal cal(make_config(rec, replay({{0.0f, 0.0f}})));
  Cal::CenterResult center;
  center.noise_radius = 0.75f;
  Cal::RangeResult range;
  range.usable_radius = 37.0f;
  cal.finalize_center_deadzone(center, range);
  // deadzone * usable_radius is the noise radius widened by CENTER_MARGIN.
  CHECK_NEAR(center.deadzone * range.usable_radius, 0.75f * Cal::CENTER_MARGIN, 1e-4);
  CHECK_NEAR(center.deadzone, 0.75f * 1.5f / 37.0f, 1e-6);
}

TEST(finalize_center_deadzone_clamps_to_the_maximum) {
  Recorder rec;
  Cal cal(make_config(rec, replay({{0.0f, 0.0f}})));
  Cal::CenterResult center;
  center.noise_radius = 100.0f;
  Cal::RangeResult range;
  range.usable_radius = 10.0f; // 100 * 1.5 / 10 = 15
  cal.finalize_center_deadzone(center, range);
  CHECK_NEAR(center.deadzone, Cal::MAX_CENTER_DEADZONE, 0.0);
}

TEST(finalize_center_deadzone_with_no_usable_radius_is_zero) {
  Recorder rec;
  Cal cal(make_config(rec, replay({{0.0f, 0.0f}})));
  Cal::CenterResult center;
  center.noise_radius = 5.0f;
  center.deadzone = 0.3f;
  Cal::RangeResult range; // usable_radius defaults to 0
  cal.finalize_center_deadzone(center, range);
  CHECK_NEAR(center.deadzone, 0.0f, 0.0);
}

TEST(finalize_center_deadzone_is_idempotent) {
  Recorder rec;
  Cal cal(make_config(rec, replay({{0.0f, 0.0f}})));
  Cal::CenterResult center;
  center.noise_radius = 0.4f;
  Cal::RangeResult range;
  range.usable_radius = 20.0f;
  cal.finalize_center_deadzone(center, range);
  const float first = center.deadzone;
  cal.finalize_center_deadzone(center, range);
  CHECK_NEAR(center.deadzone, first, 0.0);
}

// ---- manual offsets --------------------------------------------------------

TEST(manual_offset_set_and_adjust_shift_the_effective_center_only) {
  Cal::CenterResult c = center_at(10.0f, -5.0f);
  CHECK_NEAR(c.effective_center_x(), 10.0f, 0.0);
  CHECK_NEAR(c.effective_center_y(), -5.0f, 0.0);

  Cal::set_manual_offset(c, 0.5f, -0.25f);
  CHECK_NEAR(c.effective_center_x(), 10.5f, 1e-6);
  CHECK_NEAR(c.effective_center_y(), -5.25f, 1e-6);
  CHECK_NEAR(c.center_x, 10.0f, 0.0); // the measured center is untouched

  Cal::adjust_manual_offset(c, 0.5f, 0.25f);
  CHECK_NEAR(c.manual_offset_x, 1.0f, 1e-6);
  CHECK_NEAR(c.manual_offset_y, 0.0f, 1e-6);
  CHECK_NEAR(c.effective_center_x(), 11.0f, 1e-6);

  Cal::set_manual_offset(c, 0.0f, 0.0f); // set replaces, it does not accumulate
  CHECK_NEAR(c.effective_center_x(), 10.0f, 0.0);
}

// ---- calibrate() end to end ------------------------------------------------

namespace {

/// 400 reads of noise around (cx, cy) for the center step, then the sweep.
Cal::ReadFunction center_then_sweep(float cx, float cy, float amplitude, std::vector<Point> sweep) {
  return [src = NoisyCenter{cx, cy, amplitude}, sweep = std::move(sweep), n = 0](float *x,
                                                                                 float *y) mutable {
    const int i = n++;
    if (i < 2 * Cal::CENTER_SAMPLES) {
      src(x, y);
    } else {
      const std::size_t j = static_cast<std::size_t>(i - 2 * Cal::CENTER_SAMPLES);
      const Point &p = sweep[std::min(j, sweep.size() - 1)];
      *x = p.first;
      *y = p.second;
    }
    return true;
  };
}

} // namespace

TEST(calibrate_runs_center_then_range_then_finalizes_the_deadzone) {
  constexpr float noise = 0.2f;
  Recorder rec;
  Cal cal(
      make_config(rec, center_then_sweep(10.0f, -5.0f, noise,
                                         sector_sweep(10.0f, -5.0f, constant_radii(32, 30.0f)))));
  Cal::CenterResult center;
  Cal::RangeResult range;
  std::error_code ec;
  CHECK(cal.calibrate(center, range, ec));

  CHECK_NEAR(center.center_x, 10.0f, noise * 0.25);
  CHECK_NEAR(center.center_y, -5.0f, noise * 0.25);
  // The sweep is a circle around the true center, so the measured center
  // error leaves the usable radius within that error of the ideal.
  CHECK_NEAR(range.usable_radius, axis_extreme(30.0f), noise * 0.25 + 1e-3);
  CHECK(center.noise_radius > 0.0f);
  CHECK_NEAR(center.deadzone, center.noise_radius * Cal::CENTER_MARGIN / range.usable_radius, 1e-6);
  CHECK(center.deadzone < Cal::MAX_CENTER_DEADZONE);
}

TEST(calibrate_refuses_noise_bigger_than_the_travel) {
  // Before D26 this calibrated with the center deadzone clamped to
  // MAX_CENTER_DEADZONE, which leaves most of the noise as output. The clamp
  // itself is still covered by finalize_center_deadzone_is_clamped_*.
  constexpr float noise = 50.0f; // bigger than the stick's whole travel
  Recorder rec;
  Cal cal(make_config(rec, center_then_sweep(0.0f, 0.0f, noise,
                                             sector_sweep(0.0f, 0.0f, constant_radii(32, 30.0f)))));
  Cal::CenterResult center;
  Cal::RangeResult range;
  std::error_code ec;
  CHECK(!cal.calibrate(center, range, ec));
  CHECK(support::is_error(ec, Cal::Error::calibration_unusable));
  CHECK(center.noise_radius > 0.8f * noise);
  CHECK_NEAR(range.usable_radius, 0.0f, 0.0); // the refused sweep is not written out
}

// ---- check_usable (D26) ----------------------------------------------------

namespace {

Cal::CenterResult with_noise(float noise_radius) {
  Cal::CenterResult c;
  c.noise_radius = noise_radius;
  return c;
}

Cal::RangeResult with_usable(float usable_radius) {
  Cal::RangeResult r;
  r.usable_radius = usable_radius;
  return r;
}

} // namespace

TEST(min_usable_to_noise_ratio_is_where_the_deadzone_cap_stops_covering_the_noise) {
  // At the ratio the auto center deadzone is exactly MAX_CENTER_DEADZONE.
  CHECK_NEAR(Cal::MIN_USABLE_TO_NOISE_RATIO, 3.0f, 1e-6);
  Recorder rec;
  Cal cal(make_config(rec, replay({{0.0f, 0.0f}})));
  Cal::CenterResult center = with_noise(0.5f);
  cal.finalize_center_deadzone(center, with_usable(0.5f * Cal::MIN_USABLE_TO_NOISE_RATIO));
  CHECK_NEAR(center.deadzone, Cal::MAX_CENTER_DEADZONE, 1e-6);
}

TEST(check_usable_accepts_a_real_calibration) {
  std::error_code ec = Cal::make_error_code(Cal::Error::read_failure);
  CHECK(Cal::check_usable(support::sample_center(), support::sample_range(), ec)); // ratio ~49
  CHECK(ec == Cal::make_error_code(Cal::Error::read_failure)); // untouched on success
  // A file without a noise radius (0) cannot be judged against noise: usable.
  CHECK(Cal::check_usable(with_noise(0.0f), with_usable(1.0f), ec));
}

TEST(check_usable_rejects_the_board_calibrated_untouched) {
  // The maintainer's board ran its first-boot sweep with nobody touching the
  // stick and saved usable radii of 0.049 to 0.060 against center noise radii
  // of 0.074 to 0.086. Every pairing is unusable.
  for (float usable : {0.049f, 0.060f}) {
    for (float noise : {0.074f, 0.086f}) {
      std::error_code ec;
      CHECK(!Cal::check_usable(with_noise(noise), with_usable(usable), ec));
      CHECK(support::is_error(ec, Cal::Error::calibration_unusable));
    }
  }
}

TEST(check_usable_boundary_is_the_ratio) {
  std::error_code ec;
  CHECK(Cal::check_usable(with_noise(0.08f), with_usable(0.08f * 3.0f), ec));
  CHECK(!Cal::check_usable(with_noise(0.08f), with_usable(0.08f * 2.99f), ec));
}

TEST(check_usable_rejects_zero_negative_and_non_finite_values) {
  std::error_code ec;
  CHECK(!Cal::check_usable(with_noise(0.0f), with_usable(0.0f), ec));
  CHECK(!Cal::check_usable(with_noise(-1.0f), with_usable(10.0f), ec));
  CHECK(!Cal::check_usable(with_noise(0.1f), with_usable(-10.0f), ec));
  CHECK(!Cal::check_usable(with_noise(NAN), with_usable(10.0f), ec));
  CHECK(!Cal::check_usable(with_noise(0.1f), with_usable(INFINITY), ec));
  CHECK(support::is_error(ec, Cal::Error::calibration_unusable));
}

TEST(range_calibration_refuses_a_sweep_of_a_resting_stick) {
  // Noise around the center reaches every sector, so MIN_COVERED_SECTORS
  // passes, but the usable radius (0.055) is below 3x the noise (0.08).
  Recorder rec;
  Cal cal(make_config(rec, replay(sector_sweep(0.0f, 0.0f, constant_radii(32, 0.056f)))));
  Cal::CenterResult center = center_at(0.0f, 0.0f);
  center.noise_radius = 0.08f;
  Cal::RangeResult range;
  range.usable_radius = 99.0f;
  std::error_code ec;
  CHECK(!cal.range_calibration(center, range, ec));
  CHECK(support::is_error(ec, Cal::Error::calibration_unusable));
  CHECK_NEAR(range.usable_radius, 99.0f, 0.0); // untouched on failure
}

TEST(calibration_unusable_has_its_own_message) {
  const auto ec = Cal::make_error_code(Cal::Error::calibration_unusable);
  CHECK(ec.message().find("unusable") != std::string::npos);
  CHECK(ec != Cal::make_error_code(Cal::Error::no_range_samples));
}

TEST(calibrate_keeps_the_manual_offset_across_recalibration) {
  Recorder rec;
  Cal cal(make_config(rec, center_then_sweep(0.0f, 0.0f, 0.1f,
                                             sector_sweep(0.0f, 0.0f, constant_radii(32, 30.0f)))));
  Cal::CenterResult center;
  Cal::set_manual_offset(center, 1.5f, -2.5f);
  Cal::RangeResult range;
  std::error_code ec;
  CHECK(cal.calibrate(center, range, ec));
  CHECK_NEAR(center.manual_offset_x, 1.5f, 0.0);
  CHECK_NEAR(center.manual_offset_y, -2.5f, 0.0);
}

TEST(calibrate_stops_at_the_first_failing_step) {
  Recorder rec;
  int reads = 0;
  Cal cal(make_config(rec, [&reads](float *, float *) {
    ++reads;
    return false;
  }));
  Cal::CenterResult center;
  Cal::RangeResult range;
  range.usable_radius = 99.0f;
  std::error_code ec;
  CHECK(!cal.calibrate(center, range, ec));
  CHECK(support::is_error(ec, Cal::Error::no_center_samples));
  CHECK_EQ(reads, Cal::CENTER_SAMPLES); // range calibration never ran
  CHECK_NEAR(range.usable_radius, 99.0f, 0.0);
}

TEST(calibration_accepted_at_the_threshold_survives_the_save_load_round_trip) {
  // The file keeps six significant digits, so the noise and usable radii round
  // independently; a sweep accepted exactly at the ratio must still load.
  support::TempDir dir("cal_threshold");
  const auto path = dir.file("omega_calibration.cfg");
  espp::OmegaCalibration::CenterResult c;
  c.center_x = 0.1f;
  c.center_y = -0.2f;
  c.noise_radius = 0.0861234f;
  c.deadzone = 0.5f;
  espp::OmegaCalibration::RangeResult r;
  r.usable_radius = espp::OmegaCalibration::MIN_USABLE_TO_NOISE_RATIO * c.noise_radius;
  r.min_x = -r.usable_radius;
  r.max_x = r.usable_radius;
  r.min_y = -r.usable_radius;
  r.max_y = r.usable_radius;
  r.deadzone = 0.1f;
  std::error_code ec;
  CHECK(espp::OmegaCalibration::check_usable(c, r, ec));
  CHECK(espp::OmegaCalibration::save(c, r, path, ec));
  espp::OmegaCalibration::CenterResult center;
  espp::OmegaCalibration::RangeResult range;
  CHECK(espp::OmegaCalibration::load(center, range, path, ec));
  CHECK(!ec);
}
