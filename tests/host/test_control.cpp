// components/omega_control: the pure core of main.cpp's mouse and XAC polling
// loops. Time is injected through StepInput::now (a base time_point plus
// offsets) and every hardware effect goes through a fake Ports that records
// the calls in order, so nothing sleeps and nothing touches USB.
//
// Expected values come from the constants in omega_control.hpp and the default
// DeviceSettings / DriftCompensator::Config, not from running the code.

#include <array>
#include <chrono>
#include <cmath>
#include <string>
#include <system_error>
#include <vector>

#include "omega_calibration.hpp"
#include "omega_control.hpp"
#include "test_harness.hpp"

namespace oc = espp::omega_control;
using Cal = espp::OmegaCalibration;
using oc::Clock;
using oc::NudgeDirection;
using std::chrono::milliseconds;

namespace {

const Clock::time_point T0 = Clock::time_point{} + std::chrono::seconds(100);

Clock::time_point at(int ms) { return T0 + milliseconds(ms); }

// The "away from the user" sign for the Y axis, honouring INVERT_NUDGE_Y.
constexpr float FORWARD_Y = oc::INVERT_NUDGE_Y ? 1.0f : -1.0f;

oc::StepInput input(float x, float y, int ms, bool recal = false, float raw_x = 0.0f,
                    float raw_y = 0.0f) {
  oc::StepInput in;
  in.stick = {x, y, raw_x, raw_y};
  in.now = at(ms);
  in.recalibration_requested = recal;
  // DeviceSettings defaults (100 ms nudge time, 0.5 enter, 0.8 exit), but with
  // nudge clicks on: they are off by default and these tests exercise them.
  in.settings.nudge_enabled = true;
  return in;
}

// An input whose sensor read failed: the sample is the stale previous one.
oc::StepInput failed_read(float x, float y, int ms, float raw_x = 0.0f, float raw_y = 0.0f) {
  oc::StepInput in = input(x, y, ms, false, raw_x, raw_y);
  in.stick.read_ok = false;
  return in;
}

// A mouse state that has taken its first sample (stick at rest) at T0.
oc::MouseState fresh_mouse() {
  oc::MouseState s;
  oc::mouse_step(s, input(0.0f, 0.0f, 0));
  return s;
}

// Expected movement for a stick axis value: truncate, then clamp to +/-127.
std::int8_t expected_delta(float axis) {
  float v = std::trunc(axis * oc::SENSITIVITY);
  v = std::fmin(127.0f, std::fmax(-127.0f, v));
  return static_cast<std::int8_t>(v);
}

// Drives the state into a held nudge at t = 100 ms with the stick at (x, y):
// the push is seen at 90 ms and confirmed at 100 ms (a nudge needs two polls).
// Returns the report of the poll that started the nudge.
oc::StepOutput enter_nudge(oc::MouseState &s, float x, float y) {
  oc::mouse_step(s, input(x, y, 90));
  return oc::mouse_step(s, input(x, y, 100));
}

struct FakePorts : oc::Ports {
  std::vector<std::string> calls;
  std::vector<oc::MouseReport> mouse;
  std::vector<oc::XacReport> xac;
  int observed{0};
  bool sweep_ok{true};
  Cal::CenterResult sweep_center;
  Cal::RangeResult sweep_range;
  oc::StickSample post_sweep;
  Clock::time_point clock{};
  Cal::CenterResult last_applied;
  float live_offset_x{0.0f};
  float live_offset_y{0.0f};

  void send_mouse(const oc::MouseReport &r) override {
    calls.push_back("send_mouse");
    mouse.push_back(r);
  }
  void send_xac(const oc::XacReport &r) override {
    calls.push_back("send_xac");
    xac.push_back(r);
  }
  bool run_sweep(Cal::CenterResult &c, Cal::RangeResult &r) override {
    calls.push_back("run_sweep");
    if (sweep_ok) {
      c = sweep_center;
      r = sweep_range;
    }
    return sweep_ok;
  }
  void save_to_flash() override { calls.push_back("save"); }
  void apply_drift(Cal::CenterResult &c, const Cal::RangeResult &) override {
    calls.push_back("apply_drift");
    last_applied = c;
  }
  // Not recorded in `calls`, so the exact-sequence checks are unaffected.
  void refresh_manual_offset(Cal::CenterResult &c) override {
    c.manual_offset_x = live_offset_x;
    c.manual_offset_y = live_offset_y;
  }
  oc::StickSample read_stick() override {
    calls.push_back("read_stick");
    return post_sweep;
  }
  oc::Clock::time_point now() override { return clock; }
  void sensor_fault_changed(bool faulted, Cal::SensorFaultMonitor::Fault, std::uint32_t) override {
    calls.push_back(faulted ? "fault" : "recovered");
  }
  // Counted apart from `calls` so the exact-sequence checks below are unaffected.
  void sensor_observed_healthy() override { ++observed; }
  // Kept apart from `calls` too: a running calibration reports every 50 ms.
  std::vector<Cal::NudgeCalibrationReport> nudge_reports;
  void nudge_calibration_report(const Cal::NudgeCalibrationReport &r) override {
    nudge_reports.push_back(r);
  }

  int count(const std::string &name) const {
    int n = 0;
    for (const auto &c : calls) {
      if (c == name) {
        ++n;
      }
    }
    return n;
  }
};

// enter_nudge() through mouse_tick, for the tests that check what was sent.
void enter_nudge_tick(oc::MouseState &s, FakePorts &ports, float x, float y) {
  oc::mouse_tick(s, input(x, y, 90), ports);
  oc::mouse_tick(s, input(x, y, 100), ports);
}

// Polls a mouse state every 10 ms, as the firmware does, starting from rest at
// t = 0, and totals what it sends.
struct Poller {
  oc::MouseState s = fresh_mouse();
  Cal::DeviceSettings settings = input(0.0f, 0.0f, 0).settings;
  int ms{0};
  int sum_dx{0}, sum_dy{0};
  int moved_polls{0};  // polls whose report moved the cursor
  int button_polls{0}; // polls whose report had a button down
  int wheel_polls{0};
  oc::StepOutput last;

  oc::StepOutput poll(float x, float y) {
    ms += 10;
    oc::StepInput in = input(x, y, ms);
    in.settings = settings;
    last = oc::mouse_step(s, in);
    sum_dx += last.mouse.dx;
    sum_dy += last.mouse.dy;
    moved_polls += (last.mouse.dx != 0 || last.mouse.dy != 0) ? 1 : 0;
    button_polls += last.mouse.buttons != 0 ? 1 : 0;
    wheel_polls += last.mouse.wheel != 0 ? 1 : 0;
    return last;
  }
  void hold(float x, float y, int polls) {
    for (int i = 0; i < polls; ++i) {
      poll(x, y);
    }
  }
  // A quick push to the right over three polls: 0.3, 0.6, then `peak` (0.6 or
  // more). The second poll is the first over the enter threshold, so the
  // nudge starts on the third.
  void flick_right(float peak) {
    poll(0.3f, 0.0f);
    poll(0.6f, 0.0f);
    poll(peak, 0.0f);
  }
};

const std::vector<std::string> RECAL_SEQUENCE_MOUSE = {"send_mouse", "run_sweep", "read_stick",
                                                       "send_mouse"};
const std::vector<std::string> RECAL_SEQUENCE_XAC = {"send_xac", "run_sweep", "read_stick",
                                                     "send_xac"};

} // namespace

// ---- classify_nudge ---------------------------------------------------------

TEST(control_classify_nudge_picks_the_dominant_axis) {
  CHECK(oc::classify_nudge(0.9f, 0.1f) == NudgeDirection::RIGHT);
  CHECK(oc::classify_nudge(-0.9f, 0.1f) == NudgeDirection::LEFT);
  CHECK(oc::classify_nudge(0.1f, FORWARD_Y * 0.9f) == NudgeDirection::FORWARD);
  CHECK(oc::classify_nudge(0.1f, -FORWARD_Y * 0.9f) == NudgeDirection::BACK);
}

TEST(control_classify_nudge_axis_tie_goes_to_x) {
  CHECK(oc::classify_nudge(0.5f, 0.5f) == NudgeDirection::RIGHT);
  CHECK(oc::classify_nudge(0.5f, -0.5f) == NudgeDirection::RIGHT);
  CHECK(oc::classify_nudge(-0.5f, 0.5f) == NudgeDirection::LEFT);
  CHECK(oc::classify_nudge(-0.5f, -0.5f) == NudgeDirection::LEFT);
}

// ---- nudge detection -------------------------------------------------------

// A rise spread over longer than the nudge time is cursor movement.
TEST(control_nudge_ignores_a_rise_spread_over_longer_than_the_nudge_time) {
  oc::MouseState s = fresh_mouse();
  // 0.9 over 400 ms: at most about 0.23 in any 100 ms, under 0.5.
  for (int t = 10; t <= 400; t += 10) {
    oc::mouse_step(s, input(0.0f, FORWARD_Y * 0.9f * static_cast<float>(t) / 400.0f, t));
    CHECK(s.nudge == NudgeDirection::NONE);
  }
}

TEST(control_nudge_push_that_straddles_polls_still_enters_with_a_high_threshold) {
  // 0 to 0.9 over 60 ms, starting at t = 70: the rise is followed from where it
  // began, so it counts in full however it lines up with the polls.
  oc::MouseState s;
  oc::StepInput in = input(0.0f, 0.0f, 0);
  in.settings.nudge_distance_threshold = 0.75f;
  oc::mouse_step(s, in);
  for (int t = 10; t <= 200; t += 10) {
    const float m = t <= 70 ? 0.0f : std::fmin(0.9f, 0.9f * static_cast<float>(t - 70) / 60.0f);
    in = input(0.0f, FORWARD_Y * m, t);
    in.settings.nudge_distance_threshold = 0.75f;
    oc::mouse_step(s, in);
  }
  CHECK(s.nudge == NudgeDirection::FORWARD);
}

TEST(control_nudge_needs_two_polls_over_the_threshold) {
  oc::MouseState s = fresh_mouse();
  // First sight of the push: a gesture is pending, nothing is sent yet.
  auto out = oc::mouse_step(s, input(0.0f, FORWARD_Y * 0.9f, 90));
  CHECK(s.phase == oc::NudgePhase::PENDING);
  CHECK(s.nudge == NudgeDirection::NONE);
  CHECK_EQ(out.mouse.buttons, 0);
  CHECK_EQ(out.mouse.dy, 0);
  // Still there on the next poll: the nudge starts.
  out = oc::mouse_step(s, input(0.0f, FORWARD_Y * 0.9f, 100));
  CHECK(s.phase == oc::NudgePhase::HELD);
  CHECK(s.nudge == NudgeDirection::FORWARD);
  CHECK_EQ(out.mouse.buttons, 0x01);
}

TEST(control_one_bad_sample_cannot_click_and_its_movement_is_not_lost) {
  Poller p;
  p.hold(0.0f, 0.0f, 3);
  p.poll(0.9f, 0.0f); // a single wild reading
  CHECK_EQ(p.last.mouse.dx, 0);
  p.hold(0.0f, 0.0f, 20);
  CHECK(p.s.nudge == NudgeDirection::NONE);
  CHECK_EQ(p.button_polls, 0);
  // It moved the cursor exactly as it would have with no gesture detection.
  CHECK_EQ(p.sum_dx, expected_delta(0.9f));
}

TEST(control_a_failed_read_can_neither_start_nor_confirm_a_nudge) {
  // A failed read repeats the previous sample. One wild reading followed by
  // failed reads must not click, however long they go on (the sensor monitor,
  // not exercised by mouse_step, is what ends that).
  oc::MouseState s = fresh_mouse();
  oc::mouse_step(s, input(0.9f, 0.0f, 10));
  CHECK(s.phase == oc::NudgePhase::PENDING);
  for (int ms = 20; ms <= 60; ms += 10) {
    const auto out = oc::mouse_step(s, failed_read(0.9f, 0.0f, ms));
    CHECK(s.nudge == NudgeDirection::NONE);
    CHECK_EQ(out.mouse.buttons, 0);
  }
  // Nor can a stale sample that differs from the last good one start one.
  oc::MouseState t = fresh_mouse();
  for (int ms = 10; ms <= 60; ms += 10) {
    oc::mouse_step(t, failed_read(0.9f, 0.0f, ms));
    CHECK(t.phase == oc::NudgePhase::IDLE);
    CHECK(t.nudge == NudgeDirection::NONE);
  }
}

TEST(control_nudge_is_recognised_on_any_poll_not_only_every_nudge_time) {
  // The same flick started at ten different offsets inside one 100 ms nudge
  // time always starts the nudge on its third poll.
  for (int offset = 0; offset < 10; ++offset) {
    Poller p;
    p.hold(0.0f, 0.0f, 3 + offset);
    p.flick_right(0.9f);
    CHECK(p.s.nudge == NudgeDirection::RIGHT);
    CHECK_EQ(p.last.mouse.buttons, 0x02);
    CHECK_EQ(p.button_polls, 1);
    CHECK_EQ(p.moved_polls, 0);
  }
}

TEST(control_nudge_ignores_a_sub_threshold_rise) {
  Poller p;
  p.poll(0.0f, FORWARD_Y * 0.3f); // rise 0.3 < 0.5
  p.hold(0.0f, FORWARD_Y * 0.3f, 20);
  CHECK(p.s.nudge == NudgeDirection::NONE);
  CHECK_EQ(p.button_polls, 0);
  // Plain cursor motion, and none of it lost.
  CHECK_EQ(p.last.mouse.dy, expected_delta(FORWARD_Y * 0.3f));
  CHECK_EQ(p.sum_dy, 21 * expected_delta(FORWARD_Y * 0.3f));
}

TEST(control_a_slow_push_moves_the_cursor_at_once_and_never_clicks) {
  // 0.02 per poll: half the pace of the slowest nudge is 0.025 per poll.
  Poller p;
  for (int k = 1; k <= 45; ++k) {
    const float x = 0.02f * static_cast<float>(k);
    p.poll(x, 0.0f);
    CHECK(p.s.phase == oc::NudgePhase::IDLE);
    CHECK_EQ(p.last.mouse.dx, expected_delta(x));
  }
  CHECK_EQ(p.button_polls, 0);
}

TEST(control_a_rise_that_takes_longer_than_the_nudge_time_is_not_a_nudge) {
  // 0.03 per poll is fast enough to be watched, but takes 170 ms to cover the
  // 0.5 enter threshold, longer than the 100 ms nudge time.
  Poller p;
  int expected_sum = 0;
  for (int k = 1; k <= 20; ++k) {
    const float x = 0.03f * static_cast<float>(k);
    p.poll(x, 0.0f);
    expected_sum += expected_delta(x);
  }
  for (int k = 0; k < 20; ++k) {
    p.poll(0.6f, 0.0f);
    expected_sum += expected_delta(0.6f);
  }
  CHECK(p.s.nudge == NudgeDirection::NONE);
  CHECK_EQ(p.button_polls, 0);
  CHECK_EQ(p.sum_dx, expected_sum);
}

TEST(control_a_fast_push_that_stops_short_starts_late_but_loses_no_movement) {
  Poller p;
  int expected_sum = expected_delta(0.2f) + expected_delta(0.4f);
  p.poll(0.2f, 0.0f);
  p.poll(0.4f, 0.0f);
  CHECK(p.s.phase == oc::NudgePhase::PENDING);
  CHECK_EQ(p.moved_polls, 0);
  int first_moved_ms = 0;
  for (int k = 0; k < 20; ++k) {
    p.poll(0.4f, 0.0f);
    expected_sum += expected_delta(0.4f);
    if (first_moved_ms == 0 && p.moved_polls > 0) {
      first_moved_ms = p.ms;
    }
  }
  CHECK(first_moved_ms > 0);
  CHECK(first_moved_ms <= 100); // within the nudge time of the push starting
  CHECK(p.s.phase == oc::NudgePhase::IDLE);
  CHECK_EQ(p.button_polls, 0);
  CHECK_EQ(p.sum_dx, expected_sum);
}

TEST(control_withheld_movement_larger_than_one_report_follows_in_the_next) {
  // A long nudge time and a push that stops just short of the enter threshold:
  // 300 ms of movement at 0.45 is 30 polls of 6 counts, more than one report.
  Poller p;
  p.settings.nudge_hold_time = milliseconds(300);
  int expected_sum = 0;
  for (int k = 0; k < 40; ++k) {
    p.poll(0.45f, 0.0f);
    expected_sum += expected_delta(0.45f);
    CHECK(p.last.mouse.dx <= 127);
  }
  CHECK_EQ(p.button_polls, 0);
  CHECK_EQ(p.sum_dx, expected_sum);
  CHECK_EQ(p.s.owed_dx, 0);
}

TEST(control_a_nudge_does_not_discard_movement_owed_from_before_it) {
  // 300 ms at 0.45 is rejected as a nudge at t=300 and is owed 180 counts: one
  // report takes 127 and 53 are left. A real nudge starts on the very next
  // polls. It drops its own withheld movement, not those 53 counts: they wait
  // through the nudge and go out when the cursor is given back.
  Poller p;
  p.settings.nudge_hold_time = milliseconds(300);
  p.hold(0.45f, 0.0f, 30);
  const int owed_total = 30 * expected_delta(0.45f);
  CHECK_EQ(p.sum_dx, 127);
  CHECK_EQ(p.s.owed_dx, owed_total - 127);
  p.poll(1.0f, 0.0f);
  p.poll(1.0f, 0.0f);
  CHECK(p.s.nudge == NudgeDirection::RIGHT);
  CHECK_EQ(p.s.pending_dx, 0);
  CHECK_EQ(p.s.owed_dx, owed_total - 127); // untouched by the nudge
  CHECK_EQ(p.sum_dx, 127);                 // and not sent while the button is down
  while (p.ms < 1000) {
    p.poll(0.0f, 0.0f);
  }
  CHECK(p.s.phase == oc::NudgePhase::IDLE);
  CHECK_EQ(p.sum_dx, owed_total);
  CHECK_EQ(p.s.owed_dx, 0);
  CHECK_EQ(p.sum_dy, 0);
}

// ---- cursor stays still around a nudge --------------------------------------

TEST(control_a_quick_nudge_and_release_never_moves_the_cursor) {
  Poller p;
  p.hold(0.0f, 0.0f, 3);
  p.flick_right(0.9f); // the nudge starts on the poll at t = 60 ms
  CHECK(p.s.nudge == NudgeDirection::RIGHT);
  // Let go straight away: back through 0.6, 0.3 and 0.1 to rest.
  p.poll(0.6f, 0.0f);
  p.poll(0.3f, 0.0f);
  p.poll(0.1f, 0.0f);
  p.hold(0.0f, 0.0f, 30);
  CHECK(p.s.nudge == NudgeDirection::NONE);
  CHECK(p.s.phase == oc::NudgePhase::IDLE);
  CHECK_EQ(p.moved_polls, 0);
  CHECK_EQ(p.sum_dx, 0);
  // The click lasted the nudge time: ten 10 ms polls with the button down.
  CHECK_EQ(p.button_polls, 10);
}

TEST(control_nudge_lasts_the_nudge_time_then_ends_at_the_exit_threshold) {
  oc::MouseState s = fresh_mouse();
  enter_nudge(s, 0.0f, FORWARD_Y * 0.9f); // starts at t = 100 ms
  CHECK(s.nudge == NudgeDirection::FORWARD);

  // Before the nudge time has passed even a released stick does not end it.
  oc::mouse_step(s, input(0.0f, 0.0f, 150));
  CHECK(s.nudge == NudgeDirection::FORWARD);
  oc::mouse_step(s, input(0.0f, FORWARD_Y * 0.9f, 190));
  CHECK(s.nudge == NudgeDirection::FORWARD);

  // After it, magnitude 0.85 is above the 0.8 exit threshold: still held.
  oc::mouse_step(s, input(0.0f, FORWARD_Y * 0.85f, 200));
  CHECK(s.nudge == NudgeDirection::FORWARD);
  oc::mouse_step(s, input(0.0f, FORWARD_Y * 0.85f, 250));
  CHECK(s.nudge == NudgeDirection::FORWARD);

  // 0.79 is below it: released on that very poll, not at a later boundary.
  const auto out = oc::mouse_step(s, input(0.0f, FORWARD_Y * 0.79f, 260));
  CHECK(s.nudge == NudgeDirection::NONE);
  CHECK(s.phase == oc::NudgePhase::SETTLING);
  CHECK_EQ(out.mouse.buttons, 0);
  CHECK_EQ(out.mouse.dy, 0);
}

TEST(control_a_nudge_that_stays_below_the_exit_threshold_clicks_once_and_keeps_still) {
  // Pushed to 0.6 and held there. 0.6 never reaches the 0.8 exit threshold,
  // so the click ends after the nudge time, and the cursor must not start
  // moving although the stick is still deflected.
  Poller p;
  p.flick_right(0.6f);
  CHECK(p.s.nudge == NudgeDirection::RIGHT);
  p.hold(0.6f, 0.0f, 200);
  CHECK(p.s.nudge == NudgeDirection::NONE);
  CHECK(p.s.phase == oc::NudgePhase::SETTLING);
  CHECK_EQ(p.button_polls, 10);
  CHECK_EQ(p.moved_polls, 0);
  // Back to rest: ordinary movement again.
  p.poll(0.3f, 0.0f);
  p.hold(0.0f, 0.0f, 5);
  CHECK(p.s.phase == oc::NudgePhase::IDLE);
  CHECK_EQ(p.moved_polls, 0);
  for (int k = 1; k <= 10; ++k) {
    const float x = 0.02f * static_cast<float>(k);
    p.poll(x, 0.0f);
    CHECK_EQ(p.last.mouse.dx, expected_delta(x));
  }
}

TEST(control_cursor_stays_still_while_the_stick_returns_after_a_held_nudge) {
  Poller p;
  p.flick_right(0.95f);
  p.hold(0.95f, 0.0f, 50); // held well past the nudge time: button stays down
  CHECK(p.s.nudge == NudgeDirection::RIGHT);
  CHECK_EQ(p.button_polls, 51);
  // A slow return stroke, 0.05 per poll, from the 0.8 exit threshold down:
  // the button comes up on its first poll.
  for (int k = 16; k >= 0; --k) {
    p.poll(0.05f * static_cast<float>(k), 0.0f);
    CHECK_EQ(p.last.mouse.buttons, 0);
  }
  CHECK(p.s.phase == oc::NudgePhase::IDLE);
  CHECK_EQ(p.moved_polls, 0);
  CHECK_EQ(p.button_polls, 51);
}

TEST(control_pushing_out_again_after_a_nudge_gives_the_cursor_back) {
  // The way out when the stick does not come back to rest: push it out by
  // NUDGE_SETTLE_BREAKOUT (0.2) from the lowest point since the nudge ended.
  Poller p;
  p.flick_right(0.95f);
  p.hold(0.95f, 0.0f, 20);
  p.poll(0.6f, 0.0f);
  p.hold(0.3f, 0.0f, 20); // parked at 0.3, never at rest
  CHECK(p.s.phase == oc::NudgePhase::SETTLING);
  CHECK_EQ(p.moved_polls, 0);
  // Slowly outward, 0.02 per poll (too slow to be a second nudge).
  for (int k = 1; k <= 7; ++k) {
    p.poll(0.3f + 0.02f * static_cast<float>(k), 0.0f); // up to 0.44
  }
  CHECK(p.s.phase == oc::NudgePhase::SETTLING);
  CHECK_EQ(p.moved_polls, 0);
  for (int k = 8; k <= 13; ++k) {
    p.poll(0.3f + 0.02f * static_cast<float>(k), 0.0f); // up to 0.56
  }
  CHECK(p.s.phase == oc::NudgePhase::IDLE);
  CHECK_EQ(p.last.mouse.dx, expected_delta(0.56f));
  CHECK_EQ(p.button_polls, 21);
}

TEST(control_a_second_nudge_before_the_stick_is_back_at_rest_still_clicks) {
  Poller p;
  p.flick_right(0.95f);
  p.hold(0.95f, 0.0f, 20);
  const int first_click_polls = p.button_polls;
  p.poll(0.5f, 0.0f);
  p.hold(0.2f, 0.0f, 3); // most of the way back, not at rest
  CHECK(p.s.phase == oc::NudgePhase::SETTLING);
  // Second flick from 0.2.
  p.poll(0.5f, 0.0f);
  p.poll(0.9f, 0.0f);
  p.poll(0.9f, 0.0f);
  CHECK(p.s.nudge == NudgeDirection::RIGHT);
  CHECK_EQ(p.button_polls, first_click_polls + 1);
  CHECK_EQ(p.moved_polls, 0);
}

TEST(control_a_second_nudge_that_crosses_the_breakout_over_several_polls_still_clicks) {
  // The second rise goes 0.2 to 0.77 in 60 ms, more than the enter threshold
  // within the nudge time, but it takes three polls to get NUDGE_SETTLE_BREAKOUT
  // above the low point. It must be measured from where it started (0.2), not
  // from the poll before the breakout (0.39), or it never reaches the threshold.
  Poller p;
  int presses = 0;
  bool down = false;
  const auto poll = [&](float x) {
    p.poll(x, 0.0f);
    const bool now_down = p.last.mouse.buttons != 0;
    presses += (now_down && !down) ? 1 : 0;
    down = now_down;
  };
  for (int k = 0; k < 10; ++k) {
    poll(0.95f); // t = 10 .. 100: the first nudge
  }
  poll(0.8f);
  poll(0.6f);
  for (int k = 0; k < 8; ++k) {
    poll(0.2f); // t = 130 .. 200: most of the way back, not at rest
  }
  CHECK(p.s.phase == oc::NudgePhase::SETTLING);
  CHECK_EQ(presses, 1);
  for (float x : {0.30f, 0.39f, 0.48f, 0.57f, 0.67f, 0.77f}) {
    poll(x); // t = 210 .. 260
  }
  for (int k = 0; k < 7; ++k) {
    poll(0.77f); // t = 270 .. 330
  }
  CHECK_EQ(presses, 2);
  CHECK(p.s.nudge == NudgeDirection::RIGHT);
  CHECK_EQ(p.moved_polls, 0);
}

TEST(control_a_slow_push_out_while_settling_still_gives_the_cursor_back) {
  // Following a rise while settling must not turn a slow push into a gesture:
  // 0.02 a poll is under the nudge pace, so the breakout hands over to IDLE.
  Poller p;
  p.flick_right(0.95f);
  p.hold(0.95f, 0.0f, 20);
  p.poll(0.5f, 0.0f);
  p.hold(0.2f, 0.0f, 3);
  CHECK(p.s.phase == oc::NudgePhase::SETTLING);
  const int clicks = p.button_polls;
  for (int k = 1; k <= 20; ++k) {
    p.poll(0.2f + 0.02f * static_cast<float>(k), 0.0f);
  }
  CHECK(p.s.phase == oc::NudgePhase::IDLE);
  CHECK(p.moved_polls > 0);
  CHECK_EQ(p.button_polls, clicks);
}

TEST(control_a_10_ms_nudge_time_works_with_real_poll_intervals) {
  // The loop sleeps 10 ms after its sensor and HID work, so real intervals are
  // a little over 10 ms. With the nudge time at the console's smallest step
  // (10 ms), a jump over the threshold in one interval is still a nudge.
  const auto step = [](oc::MouseState &s, float x, int ms) {
    oc::StepInput in = input(x, 0.0f, ms);
    in.settings.nudge_hold_time = milliseconds(10);
    return oc::mouse_step(s, in);
  };
  {
    oc::MouseState s = fresh_mouse();
    const auto first = step(s, 0.9f, 11);
    CHECK_EQ(first.mouse.buttons, 0);
    CHECK_EQ(first.mouse.dx, 0);
    const auto second = step(s, 0.9f, 22);
    CHECK_EQ(second.mouse.buttons, 0x02);
    CHECK_EQ(second.mouse.dx, 0);
    CHECK(s.nudge == NudgeDirection::RIGHT);
  }
  {
    // Exactly 10 ms apart, as before.
    oc::MouseState s = fresh_mouse();
    step(s, 0.9f, 10);
    CHECK_EQ(step(s, 0.9f, 20).mouse.buttons, 0x02);
  }
  {
    // A rise that needs two intervals does not fit in 10 ms: no click, and the
    // movement is all sent.
    oc::MouseState s = fresh_mouse();
    int sum_dx = 0;
    std::uint8_t buttons = 0;
    const float xs[] = {0.45f, 0.9f, 0.9f, 0.9f};
    int expected = 0;
    for (int k = 0; k < 4; ++k) {
      const auto out = step(s, xs[k], 11 * (k + 1));
      sum_dx += out.mouse.dx;
      buttons |= out.mouse.buttons;
      expected += expected_delta(xs[k]);
    }
    CHECK_EQ(buttons, 0);
    CHECK_EQ(sum_dx, expected);
  }
  {
    // One long gap is not a short nudge: after 200 ms without a poll, a push
    // to 0.9 is slower than the nudge pace and moves the cursor at once.
    oc::MouseState s = fresh_mouse();
    const auto out = step(s, 0.9f, 200);
    CHECK_EQ(out.mouse.dx, expected_delta(0.9f));
    CHECK_EQ(step(s, 0.9f, 211).mouse.buttons, 0);
  }
}

TEST(control_nudge_time_is_clamped_inside_the_control_loop) {
  {
    // Zero: no division by zero, and no nudge can fit in it, so a hard push
    // is plain movement from the first poll.
    Poller p;
    p.settings.nudge_hold_time = milliseconds(0);
    for (int k = 0; k < 30; ++k) {
      p.poll(0.9f, 0.0f);
      CHECK_EQ(p.last.mouse.dx, expected_delta(0.9f));
    }
    CHECK_EQ(p.button_polls, 0);
  }
  {
    // An hour: movement is withheld for NUDGE_MAX_TIME (1 s) at most.
    Poller p;
    p.settings.nudge_hold_time = std::chrono::hours(1);
    int expected_sum = 0;
    for (int k = 0; k < 110; ++k) {
      p.poll(0.4f, 0.0f);
      expected_sum += expected_delta(0.4f);
    }
    CHECK(p.s.phase == oc::NudgePhase::IDLE);
    CHECK_EQ(p.button_polls, 0);
    CHECK_EQ(p.sum_dx, expected_sum);
  }
}

// ---- per-report output ------------------------------------------------------

TEST(control_forward_sets_button_1_right_sets_button_2_none_clears) {
  {
    oc::MouseState s = fresh_mouse();
    const auto out = enter_nudge(s, 0.0f, FORWARD_Y * 0.9f);
    CHECK_EQ(out.mouse.buttons, 0x01);
  }
  oc::MouseState s = fresh_mouse();
  auto out = enter_nudge(s, 0.9f, 0.0f);
  CHECK(s.nudge == NudgeDirection::RIGHT);
  CHECK_EQ(out.mouse.buttons, 0x02);
  // Released once the nudge time has passed: buttons clear.
  out = oc::mouse_step(s, input(0.0f, 0.0f, 200));
  CHECK(s.nudge == NudgeDirection::NONE);
  CHECK_EQ(out.mouse.buttons, 0);
}

TEST(control_no_cursor_motion_while_nudging) {
  oc::MouseState s = fresh_mouse();
  const auto out = enter_nudge(s, 0.9f, 0.0f);
  CHECK_EQ(out.mouse.dx, 0);
  CHECK_EQ(out.mouse.dy, 0);
  const auto later = oc::mouse_step(s, input(0.9f, 0.3f, 110));
  CHECK_EQ(later.mouse.dx, 0);
  CHECK_EQ(later.mouse.dy, 0);
}

TEST(control_none_state_motion_is_stick_times_sensitivity) {
  // The stick is already there on the first sample, so no gesture is pending.
  oc::MouseState s;
  oc::mouse_step(s, input(0.5f, -0.25f, 0));
  const auto out = oc::mouse_step(s, input(0.5f, -0.25f, 10));
  CHECK_EQ(out.mouse.dx, expected_delta(0.5f));
  CHECK_EQ(out.mouse.dy, expected_delta(-0.25f));
  CHECK_EQ(out.mouse.wheel, 0);
  CHECK_EQ(out.mouse.buttons, 0);
  CHECK(out.send_report);
}

TEST(control_none_state_motion_clamps_to_127) {
  oc::MouseState s;
  oc::mouse_step(s, input(10.0f, -10.0f, 0));
  const auto out = oc::mouse_step(s, input(10.0f, -10.0f, 10)); // 150 counts before clamping
  CHECK_EQ(out.mouse.dx, 127);
  CHECK_EQ(out.mouse.dy, -127);
}

TEST(control_scroll_left_and_back_tick_every_divider_poll_only) {
  for (const bool left : {true, false}) {
    oc::MouseState s = fresh_mouse();
    const float x = left ? -0.9f : 0.0f;
    const float y = left ? 0.0f : -FORWARD_Y * 0.9f;
    const std::int8_t expected = left ? oc::SCROLL_STEP : -oc::SCROLL_STEP;
    // The entry poll (at 100 ms) counts as poll 1.
    for (int poll = 1; poll <= 2 * oc::SCROLL_POLL_DIVIDER; ++poll) {
      const auto out =
          poll == 1 ? enter_nudge(s, x, y) : oc::mouse_step(s, input(x, y, 100 + (poll - 1) * 10));
      CHECK(s.nudge == (left ? NudgeDirection::LEFT : NudgeDirection::BACK));
      const bool tick = poll % oc::SCROLL_POLL_DIVIDER == 0;
      CHECK_EQ(out.mouse.wheel, tick ? expected : 0);
      CHECK_EQ(out.mouse.buttons, 0);
    }
  }
}

TEST(control_scroll_count_resets_on_nudge_entry) {
  oc::MouseState s = fresh_mouse();
  enter_nudge(s, -0.9f, 0.0f); // LEFT, poll 1
  oc::mouse_step(s, input(-0.9f, 0.0f, 110));
  oc::mouse_step(s, input(-0.9f, 0.0f, 120));
  CHECK_EQ(s.scroll_poll_count, 3);
  oc::mouse_step(s, input(0.0f, 0.0f, 200)); // released: NONE
  CHECK(s.nudge == NudgeDirection::NONE);
  // Nudge again; the count restarts from the entry poll.
  oc::mouse_step(s, input(-0.9f, 0.0f, 290));
  oc::mouse_step(s, input(-0.9f, 0.0f, 300));
  CHECK(s.nudge == NudgeDirection::LEFT);
  CHECK_EQ(s.scroll_poll_count, 1);
  for (int poll = 2; poll <= oc::SCROLL_POLL_DIVIDER; ++poll) {
    const auto out = oc::mouse_step(s, input(-0.9f, 0.0f, 300 + (poll - 1) * 10));
    CHECK_EQ(out.mouse.wheel, poll == oc::SCROLL_POLL_DIVIDER ? oc::SCROLL_STEP : 0);
  }
}

// ---- recalibration ----------------------------------------------------------

TEST(control_mouse_recalibration_while_nudge_forward_sends_neutral_around_the_sweep) {
  FakePorts ports;
  ports.clock = at(5000);
  oc::MouseState s;
  oc::mouse_tick(s, input(0.0f, 0.0f, 0), ports);
  enter_nudge_tick(s, ports, 0.0f, FORWARD_Y * 0.9f);
  CHECK(s.nudge == NudgeDirection::FORWARD);
  CHECK_EQ(ports.mouse.back().buttons, 0x01); // the button is held going in
  ports.calls.clear();
  ports.mouse.clear();

  oc::mouse_tick(s, input(0.0f, FORWARD_Y * 0.9f, 110, true), ports);

  CHECK(ports.calls == RECAL_SEQUENCE_MOUSE);
  CHECK_EQ(ports.mouse.size(), size_t{2});
  for (const auto &r : ports.mouse) {
    CHECK_EQ(r.buttons, 0);
    CHECK_EQ(r.dx, 0);
    CHECK_EQ(r.dy, 0);
    CHECK_EQ(r.wheel, 0);
  }
  CHECK(s.nudge == NudgeDirection::NONE);
}

TEST(control_mouse_recalibration_step_is_neutral_and_skips_nudge_and_drift) {
  oc::MouseState s = fresh_mouse();
  enter_nudge(s, 0.0f, FORWARD_Y * 0.9f);
  const auto out = oc::mouse_step(s, input(0.9f, 0.0f, 200, true));
  CHECK(out.send_report);
  CHECK(out.run_recalibration);
  CHECK(!out.drift_applied);
  CHECK(!out.save_calibration);
  CHECK_EQ(out.mouse.buttons, 0);
  CHECK(s.nudge == NudgeDirection::NONE);
  CHECK_EQ(s.scroll_poll_count, 0);
}

TEST(control_xac_recalibration_sends_neutral_around_the_sweep) {
  FakePorts ports;
  ports.clock = at(5000);
  oc::XacState s;
  oc::xac_tick(s, input(0.7f, -0.6f, 0), ports);
  CHECK_NEAR(ports.xac.back().x, 0.7f, 1e-6);
  CHECK_NEAR(ports.xac.back().y, -0.6f, 1e-6);
  ports.calls.clear();
  ports.xac.clear();

  oc::xac_tick(s, input(0.7f, -0.6f, 5, true), ports);

  CHECK(ports.calls == RECAL_SEQUENCE_XAC);
  CHECK_EQ(ports.xac.size(), size_t{2});
  for (const auto &r : ports.xac) {
    CHECK_NEAR(r.x, 0.0f, 0.0);
    CHECK_NEAR(r.y, 0.0f, 0.0);
  }
}

TEST(control_recalibration_restarts_the_rise_measurement_from_the_post_sweep_sample) {
  FakePorts ports;
  ports.clock = at(1000);
  ports.post_sweep = {0.0f, FORWARD_Y * 0.9f, 0.0f, 0.0f}; // stick still held after the sweep
  oc::MouseState s;
  oc::mouse_tick(s, input(0.0f, 0.0f, 0), ports);
  oc::mouse_tick(s, input(0.0f, 0.0f, 500, true), ports);
  CHECK(s.last_time == at(1000));
  CHECK_NEAR(s.last_mag, 0.9f, 1e-6);
  CHECK(s.phase == oc::NudgePhase::IDLE);

  // The stick has not moved since the post-sweep sample, so there is no rise:
  // no gesture, and the cursor follows the stick at once. (Measured against
  // the pre-sweep rest reading this would wrongly start a nudge.)
  for (int ms = 1010; ms <= 1200; ms += 10) {
    const auto out = oc::mouse_step(s, input(0.0f, FORWARD_Y * 0.9f, ms));
    CHECK(s.nudge == NudgeDirection::NONE);
    CHECK(s.phase == oc::NudgePhase::IDLE);
    CHECK_EQ(out.mouse.dy, expected_delta(FORWARD_Y * 0.9f));
  }
}

TEST(control_recalibration_resets_the_drift_compensator) {
  // Idle since t = 0; the sweep would have let a nudge through at t = 2000 if
  // the idle timer still spanned it.
  FakePorts ports;
  ports.clock = at(1950);
  oc::MouseState s;
  oc::mouse_tick(s, input(0.0f, 0.0f, 0, false, 5.0f, 5.0f), ports);
  oc::mouse_tick(s, input(0.0f, 0.0f, 1900, true, 5.0f, 5.0f), ports);
  ports.calls.clear();

  oc::mouse_tick(s, input(0.0f, 0.0f, 2000, false, 5.0f, 5.0f), ports); // idle restarts
  CHECK_EQ(ports.count("apply_drift"), 0);
  oc::mouse_tick(s, input(0.0f, 0.0f, 3999, false, 5.0f, 5.0f), ports);
  CHECK_EQ(ports.count("apply_drift"), 0);
  oc::mouse_tick(s, input(0.0f, 0.0f, 4000, false, 5.0f, 5.0f), ports);
  CHECK_EQ(ports.count("apply_drift"), 1);
}

TEST(control_recalibration_success_stores_the_new_calibration) {
  FakePorts ports;
  ports.clock = at(1000);
  ports.sweep_center.center_x = 12.5f;
  ports.sweep_center.deadzone = 0.07f;
  ports.sweep_range.usable_radius = 40.0f;
  oc::MouseState s;
  s.common.center.center_x = 1.0f;
  oc::mouse_tick(s, input(0.0f, 0.0f, 0), ports);
  oc::mouse_tick(s, input(0.0f, 0.0f, 10, true), ports);
  CHECK_NEAR(s.common.center.center_x, 12.5f, 0.0);
  CHECK_NEAR(s.common.center.deadzone, 0.07f, 1e-9);
  CHECK_NEAR(s.common.range.usable_radius, 40.0f, 0.0);
}

TEST(control_recalibration_failure_still_sends_neutral_and_keeps_the_old_calibration) {
  FakePorts ports;
  ports.sweep_ok = false;
  ports.sweep_center.center_x = 99.0f; // must not be adopted
  ports.clock = at(1000);
  oc::MouseState s;
  s.common.center.center_x = 1.0f;
  s.common.range.usable_radius = 30.0f;
  oc::mouse_tick(s, input(0.0f, FORWARD_Y * 0.9f, 0), ports);
  ports.calls.clear();
  ports.mouse.clear();

  oc::mouse_tick(s, input(0.0f, FORWARD_Y * 0.9f, 10, true), ports);

  CHECK(ports.calls == RECAL_SEQUENCE_MOUSE);
  CHECK_EQ(ports.mouse.front().buttons, 0);
  CHECK_EQ(ports.mouse.back().buttons, 0);
  CHECK_NEAR(s.common.center.center_x, 1.0f, 0.0);
  CHECK_NEAR(s.common.range.usable_radius, 30.0f, 0.0);
  CHECK(s.nudge == NudgeDirection::NONE);
}

TEST(control_xac_recalibration_failure_keeps_the_old_calibration) {
  FakePorts ports;
  ports.sweep_ok = false;
  ports.sweep_center.center_x = 99.0f;
  oc::XacState s;
  s.common.center.center_x = 1.0f;
  oc::xac_tick(s, input(0.0f, 0.0f, 0, true), ports);
  CHECK(ports.calls == RECAL_SEQUENCE_XAC);
  CHECK_NEAR(s.common.center.center_x, 1.0f, 0.0);
}

// ---- drift ------------------------------------------------------------------

TEST(control_drift_applies_after_the_dwell_and_pushes_the_new_center) {
  FakePorts ports;
  const oc::DriftCompensator::Config dc; // defaults: 2 s dwell, 2% blend
  oc::MouseState s;
  oc::mouse_tick(s, input(0.0f, 0.0f, 0, false, 5.0f, 5.0f), ports);
  oc::mouse_tick(s, input(0.0f, 0.0f, 1999, false, 5.0f, 5.0f), ports);
  CHECK_EQ(ports.count("apply_drift"), 0);
  ports.calls.clear();

  oc::mouse_tick(s, input(0.0f, 0.0f, 2000, false, 5.0f, 5.0f), ports);

  const std::vector<std::string> expected = {"send_mouse", "apply_drift"};
  CHECK(ports.calls == expected);
  CHECK_NEAR(ports.last_applied.center_x, 5.0f * dc.blend_rate, 1e-6);
  CHECK_NEAR(s.common.center.center_y, 5.0f * dc.blend_rate, 1e-6);
}

TEST(control_drift_uses_the_live_manual_offset_after_a_live_clear) {
  // Cached trim 0.4, then the console clears it. The stick rests at raw 0,
  // which is the new effective center, so drift must not move the center and
  // the output must stay neutral.
  FakePorts ports;
  ports.live_offset_x = 0.0f;
  ports.live_offset_y = 0.0f;

  oc::MouseState m;
  m.common.center.manual_offset_x = 0.4f;
  m.common.center.manual_offset_y = 0.4f;
  for (int t = 0; t <= 6000; t += 500) {
    oc::mouse_tick(m, input(0.0f, 0.0f, t, false, 0.0f, 0.0f), ports);
  }
  CHECK(ports.count("apply_drift") > 0);
  CHECK_NEAR(m.common.center.center_x, 0.0f, 0.0);
  CHECK_NEAR(m.common.center.center_y, 0.0f, 0.0);
  CHECK_NEAR(m.common.center.manual_offset_x, 0.0f, 0.0);
  for (const auto &r : ports.mouse) {
    CHECK_EQ(r.dx, 0);
    CHECK_EQ(r.dy, 0);
  }

  oc::XacState x;
  x.common.center.manual_offset_x = 0.4f;
  x.common.center.manual_offset_y = 0.4f;
  for (int t = 0; t <= 6000; t += 500) {
    oc::xac_tick(x, input(0.0f, 0.0f, t, false, 0.0f, 0.0f), ports);
  }
  CHECK_NEAR(x.common.center.center_x, 0.0f, 0.0);
  CHECK_NEAR(x.common.center.center_y, 0.0f, 0.0);
  for (const auto &r : ports.xac) {
    CHECK_NEAR(r.x, 0.0f, 0.0);
    CHECK_NEAR(r.y, 0.0f, 0.0);
  }
}

TEST(control_drift_respects_the_minimum_interval) {
  FakePorts ports;
  oc::MouseState s;
  oc::mouse_tick(s, input(0.0f, 0.0f, 0, false, 5.0f, 5.0f), ports);
  oc::mouse_tick(s, input(0.0f, 0.0f, 2000, false, 5.0f, 5.0f), ports);
  oc::mouse_tick(s, input(0.0f, 0.0f, 2499, false, 5.0f, 5.0f), ports);
  CHECK_EQ(ports.count("apply_drift"), 1);
  oc::mouse_tick(s, input(0.0f, 0.0f, 2500, false, 5.0f, 5.0f), ports);
  CHECK_EQ(ports.count("apply_drift"), 2);
}

TEST(control_drift_is_not_applied_while_the_stick_is_moving) {
  FakePorts ports;
  oc::MouseState s;
  // Magnitude 0.1 is above the 0.05 idle threshold but far below any nudge.
  for (int ms = 0; ms <= 6000; ms += 100) {
    oc::mouse_tick(s, input(0.1f, 0.0f, ms, false, 5.0f, 5.0f), ports);
  }
  CHECK_EQ(ports.count("apply_drift"), 0);
  CHECK_NEAR(s.common.center.center_x, 0.0f, 0.0);
}

TEST(control_mouse_saves_to_flash_on_every_nth_drift_nudge_only) {
  FakePorts ports;
  oc::MouseState s;
  oc::mouse_tick(s, input(0.0f, 0.0f, 0, false, 5.0f, 5.0f), ports);
  for (int k = 1; k <= 2 * oc::SAVE_EVERY_N_NUDGES; ++k) {
    ports.calls.clear();
    oc::mouse_tick(s, input(0.0f, 0.0f, 2000 + 500 * (k - 1), false, 5.0f, 5.0f), ports);
    CHECK_EQ(ports.count("apply_drift"), 1);
    CHECK_EQ(ports.count("save"), k % oc::SAVE_EVERY_N_NUDGES == 0 ? 1 : 0);
  }
  CHECK_EQ(s.common.drift_nudge_count, 2 * oc::SAVE_EVERY_N_NUDGES);
}

TEST(control_xac_saves_to_flash_on_every_nth_drift_nudge_only) {
  FakePorts ports;
  oc::XacState s;
  oc::xac_tick(s, input(0.0f, 0.0f, 0, false, 5.0f, 5.0f), ports);
  for (int k = 1; k <= 2 * oc::SAVE_EVERY_N_NUDGES; ++k) {
    ports.calls.clear();
    oc::xac_tick(s, input(0.0f, 0.0f, 2000 + 500 * (k - 1), false, 5.0f, 5.0f), ports);
    const std::vector<std::string> expected =
        k % oc::SAVE_EVERY_N_NUDGES == 0
            ? std::vector<std::string>{"send_xac", "apply_drift", "save"}
            : std::vector<std::string>{"send_xac", "apply_drift"};
    CHECK(ports.calls == expected);
  }
}

TEST(control_xac_report_mirrors_the_mapped_stick) {
  oc::XacState s;
  const auto out = oc::xac_step(s, input(0.25f, -0.75f, 0));
  CHECK(out.send_report);
  CHECK_NEAR(out.xac.x, 0.25f, 1e-6);
  CHECK_NEAR(out.xac.y, -0.75f, 1e-6);
}

TEST(control_xac_drift_is_not_applied_while_the_stick_is_moving) {
  FakePorts ports;
  oc::XacState s;
  for (int ms = 0; ms <= 6000; ms += 100) {
    oc::xac_tick(s, input(0.1f, 0.0f, ms, false, 5.0f, 5.0f), ports);
  }
  CHECK_EQ(ports.count("apply_drift"), 0);
}

// ---- nudge on/off switch (DeviceSettings::nudge_enabled) --------------------

namespace {

oc::StepInput nudge_off(oc::StepInput in) {
  in.settings.nudge_enabled = false;
  return in;
}

} // namespace

TEST(control_mouse_nudge_disabled_never_starts_a_nudge) {
  // Each push would nudge with the switch on...
  struct Push {
    float x, y;
    NudgeDirection when_on;
  };
  const Push pushes[] = {{0.9f, 0.0f, NudgeDirection::RIGHT},
                         {-0.9f, 0.0f, NudgeDirection::LEFT},
                         {0.0f, FORWARD_Y * 0.9f, NudgeDirection::FORWARD},
                         {0.0f, -FORWARD_Y * 0.9f, NudgeDirection::BACK}};
  for (const auto &p : pushes) {
    oc::MouseState on = fresh_mouse();
    enter_nudge(on, p.x, p.y);
    CHECK(on.nudge == p.when_on);

    // ...and with it off the same pushes only move the cursor, however long
    // they are held.
    FakePorts ports;
    oc::MouseState s = fresh_mouse();
    for (int ms = 100; ms <= 500; ms += 10) {
      oc::mouse_tick(s, nudge_off(input(p.x, p.y, ms)), ports);
      CHECK(s.nudge == NudgeDirection::NONE);
      CHECK_EQ(ports.mouse.back().buttons, 0);
      CHECK_EQ(ports.mouse.back().wheel, 0);
      CHECK_EQ(ports.mouse.back().dx, expected_delta(p.x));
      CHECK_EQ(ports.mouse.back().dy, expected_delta(p.y));
    }
  }
}

TEST(control_mouse_turning_nudge_off_mid_hold_releases_at_once) {
  FakePorts ports;
  oc::MouseState s = fresh_mouse();
  enter_nudge_tick(s, ports, 0.0f, FORWARD_Y * 0.9f);
  CHECK(s.nudge == NudgeDirection::FORWARD);
  CHECK_EQ(ports.mouse.back().buttons, 0x01);

  // Switched off before the nudge time has passed, with the stick still
  // pushed: the button comes up on this tick and the cursor follows the stick
  // again.
  oc::mouse_tick(s, nudge_off(input(0.0f, FORWARD_Y * 0.9f, 150)), ports);
  CHECK(s.nudge == NudgeDirection::NONE);
  CHECK_EQ(ports.mouse.back().buttons, 0);
  CHECK_EQ(ports.mouse.back().dy, expected_delta(FORWARD_Y * 0.9f));
}

TEST(control_mouse_turning_nudge_off_mid_scroll_stops_the_wheel) {
  oc::MouseState s = fresh_mouse();
  enter_nudge(s, -0.9f, 0.0f);
  CHECK(s.nudge == NudgeDirection::LEFT);
  for (int ms = 110; ms <= 300; ms += 10) {
    const auto out = oc::mouse_step(s, nudge_off(input(-0.9f, 0.0f, ms)));
    CHECK(s.nudge == NudgeDirection::NONE);
    CHECK_EQ(out.mouse.wheel, 0);
    CHECK_EQ(out.mouse.buttons, 0);
    CHECK_EQ(out.mouse.dx, expected_delta(-0.9f));
  }
}

TEST(control_mouse_turning_nudge_back_on_does_not_nudge_from_a_stale_reading) {
  oc::MouseState s = fresh_mouse();
  // Pushed far while off, across several windows.
  for (int ms = 100; ms <= 300; ms += 10) {
    oc::mouse_step(s, nudge_off(input(0.9f, 0.0f, ms)));
  }
  // Back on with the stick still there: no change in magnitude, no nudge.
  for (int ms = 310; ms <= 500; ms += 10) {
    oc::mouse_step(s, input(0.9f, 0.0f, ms));
    CHECK(s.nudge == NudgeDirection::NONE);
  }
  // A fresh push from rest nudges as usual.
  for (int ms = 510; ms <= 600; ms += 10) {
    oc::mouse_step(s, input(0.0f, 0.0f, ms));
  }
  oc::mouse_step(s, input(0.9f, 0.0f, 690));
  oc::mouse_step(s, input(0.9f, 0.0f, 700));
  CHECK(s.nudge == NudgeDirection::RIGHT);
}

TEST(control_mouse_re_enabling_mid_window_does_not_click_from_movement_made_while_off) {
  oc::MouseState s = fresh_mouse(); // rest baseline at t=0, 100 ms windows
  // Pushed far while off, entirely inside the first window.
  for (int ms = 10; ms <= 90; ms += 10) {
    oc::mouse_step(s, nudge_off(input(0.9f, 0.0f, ms)));
  }
  // Switched back on at the window boundary with the stick still there and
  // no new gesture: the movement made while off must not become a click.
  for (int ms = 100; ms <= 300; ms += 10) {
    const auto out = oc::mouse_step(s, input(0.9f, 0.0f, ms));
    CHECK(s.nudge == NudgeDirection::NONE);
    CHECK_EQ(out.mouse.buttons, 0);
  }
  // A fresh push from rest still nudges.
  for (int ms = 310; ms <= 450; ms += 10) {
    oc::mouse_step(s, input(0.0f, 0.0f, ms));
  }
  oc::mouse_step(s, input(0.9f, 0.0f, 550));
  oc::mouse_step(s, input(0.9f, 0.0f, 560));
  CHECK(s.nudge == NudgeDirection::RIGHT);
}

TEST(control_mouse_turning_nudge_off_sends_withheld_movement_and_ends_settling) {
  {
    // Off while a gesture is pending: what it withheld goes out at once.
    oc::MouseState s = fresh_mouse();
    auto out = oc::mouse_step(s, input(0.4f, 0.0f, 10));
    CHECK(s.phase == oc::NudgePhase::PENDING);
    CHECK_EQ(out.mouse.dx, 0);
    out = oc::mouse_step(s, nudge_off(input(0.4f, 0.0f, 20)));
    CHECK(s.phase == oc::NudgePhase::IDLE);
    CHECK_EQ(out.mouse.dx, 2 * expected_delta(0.4f));
  }
  {
    // Off while the cursor is kept still after a nudge: it moves again.
    Poller p;
    p.flick_right(0.6f);
    p.hold(0.6f, 0.0f, 30);
    CHECK(p.s.phase == oc::NudgePhase::SETTLING);
    const auto out = oc::mouse_step(p.s, nudge_off(input(0.6f, 0.0f, p.ms + 10)));
    CHECK(p.s.phase == oc::NudgePhase::IDLE);
    CHECK_EQ(out.mouse.dx, expected_delta(0.6f));
  }
}

TEST(control_xac_output_ignores_the_nudge_switch) {
  // XAC mode has no nudge clicks: the same inputs give the same reports.
  FakePorts on_ports;
  FakePorts off_ports;
  oc::XacState on;
  oc::XacState off;
  const float xs[] = {0.0f, 0.9f, 0.9f, -0.9f, 0.0f, 0.3f};
  int ms = 0;
  for (const float x : xs) {
    for (int k = 0; k < 15; ++k, ms += 10) {
      oc::xac_tick(on, input(x, -x, ms), on_ports);
      oc::xac_tick(off, nudge_off(input(x, -x, ms)), off_ports);
    }
  }
  CHECK_EQ(on_ports.xac.size(), off_ports.xac.size());
  for (size_t i = 0; i < on_ports.xac.size(); ++i) {
    CHECK_EQ(on_ports.xac[i].x, off_ports.xac[i].x);
    CHECK_EQ(on_ports.xac[i].y, off_ports.xac[i].y);
  }
  CHECK_EQ(off_ports.xac.back().x, 0.3f);
}

// ---- sensor fault (D21) -----------------------------------------------------

TEST(control_mouse_sensor_fault_sends_neutral_reports_after_three_failed_reads) {
  FakePorts ports;
  oc::MouseState s;
  oc::mouse_tick(s, input(0.3f, 0.0f, 0), ports);
  CHECK_EQ(ports.mouse.back().dx, expected_delta(0.3f));

  // Two failed reads are a bus glitch: the stale deflection still goes out.
  oc::mouse_tick(s, failed_read(0.3f, 0.0f, 10), ports);
  oc::mouse_tick(s, failed_read(0.3f, 0.0f, 20), ports);
  CHECK_EQ(ports.mouse.back().dx, expected_delta(0.3f));
  CHECK_EQ(ports.count("fault"), 0);

  // The third trips the monitor: neutral from here on, logged once.
  for (int ms = 30; ms <= 500; ms += 10) {
    oc::mouse_tick(s, failed_read(0.3f, 0.0f, ms), ports);
    const auto &r = ports.mouse.back();
    CHECK_EQ(r.buttons, 0);
    CHECK_EQ(r.dx, 0);
    CHECK_EQ(r.dy, 0);
    CHECK_EQ(r.wheel, 0);
  }
  CHECK_EQ(ports.count("fault"), 1);
  CHECK_EQ(ports.count("send_mouse"), 3 + 48);
}

// ---- sensor observed (D22) --------------------------------------------------

TEST(control_mouse_reports_the_sensor_observed_after_ten_good_reads) {
  FakePorts ports;
  oc::MouseState s;
  for (int i = 0; i < 9; i++) {
    oc::mouse_tick(s, input(0.0f, 0.0f, i * 10), ports);
  }
  CHECK_EQ(ports.observed, 0);
  oc::mouse_tick(s, input(0.0f, 0.0f, 90), ports);
  CHECK_EQ(ports.observed, 1);
  // Once per boot, however long it runs.
  for (int i = 10; i < 100; i++) {
    oc::mouse_tick(s, input(0.0f, 0.0f, i * 10), ports);
  }
  CHECK_EQ(ports.observed, 1);
}

TEST(control_xac_reports_the_sensor_observed_after_twenty_good_reads) {
  FakePorts ports;
  oc::XacState s;
  for (int i = 0; i < 19; i++) {
    oc::xac_tick(s, input(0.0f, 0.0f, i * 5), ports);
  }
  CHECK_EQ(ports.observed, 0);
  oc::xac_tick(s, input(0.0f, 0.0f, 95), ports);
  CHECK_EQ(ports.observed, 1);
}

TEST(control_mouse_a_failed_read_restarts_the_observation_count) {
  FakePorts ports;
  oc::MouseState s;
  for (int i = 0; i < 9; i++) {
    oc::mouse_tick(s, input(0.0f, 0.0f, i * 10), ports);
  }
  oc::mouse_tick(s, failed_read(0.0f, 0.0f, 90), ports); // a glitch, not yet a fault
  for (int i = 10; i < 19; i++) {
    oc::mouse_tick(s, input(0.0f, 0.0f, i * 10), ports);
  }
  CHECK_EQ(ports.observed, 0);
  oc::mouse_tick(s, input(0.0f, 0.0f, 190), ports);
  CHECK_EQ(ports.observed, 1);
}

// The startup order the console depends on: a sensor that never answers is
// never reported as observed, so a diagnostics request made before polling
// started and one made while the reads fail both see "not observed" / a fault.
TEST(control_mouse_a_sensor_that_never_answers_is_never_observed) {
  FakePorts ports;
  oc::MouseState s;
  for (int ms = 0; ms <= 2000; ms += 10) {
    oc::mouse_tick(s, failed_read(0.0f, 0.0f, ms), ports);
  }
  CHECK_EQ(ports.count("fault"), 1);
  CHECK_EQ(ports.observed, 0);
}

TEST(control_mouse_observed_follows_a_recovery_from_a_boot_time_fault) {
  FakePorts ports;
  oc::MouseState s;
  for (int ms = 0; ms < 100; ms += 10) {
    oc::mouse_tick(s, failed_read(0.0f, 0.0f, ms), ports);
  }
  CHECK_EQ(ports.count("fault"), 1);
  for (int ms = 100; ms < 300; ms += 10) {
    oc::mouse_tick(s, input(0.0f, 0.0f, ms), ports);
  }
  CHECK_EQ(ports.count("recovered"), 1);
  CHECK_EQ(ports.observed, 1);
}

TEST(control_mouse_sensor_fault_releases_a_held_nudge) {
  FakePorts ports;
  oc::MouseState s = fresh_mouse();
  enter_nudge_tick(s, ports, 0.9f, 0.0f);
  CHECK(s.nudge == NudgeDirection::RIGHT);
  CHECK_EQ(ports.mouse.back().buttons, 0x02);

  for (int k = 1; k <= 3; ++k) {
    oc::mouse_tick(s, failed_read(0.9f, 0.0f, 100 + 10 * k), ports);
  }
  CHECK(s.nudge == NudgeDirection::NONE);
  CHECK_EQ(ports.mouse.back().buttons, 0);
}

TEST(control_mouse_nudge_and_drift_are_skipped_while_faulted) {
  FakePorts ports;
  oc::MouseState s;
  oc::mouse_tick(s, input(0.0f, 0.0f, 0, false, 5.0f, 5.0f), ports);
  // The stale sample jumps to a big deflection; with the monitor tripped it
  // must neither start a nudge nor let the drift compensator run (the idle
  // dwell of 2 s would otherwise apply a correction).
  for (int ms = 10; ms <= 3000; ms += 10) {
    oc::mouse_tick(s, failed_read(0.9f, 0.0f, ms, 5.0f, 5.0f), ports);
  }
  CHECK(s.nudge == NudgeDirection::NONE);
  CHECK_EQ(ports.count("apply_drift"), 0);
  CHECK_EQ(ports.count("save"), 0);
  CHECK_EQ(s.common.drift_nudge_count, 0);
  for (const auto &r : ports.mouse) {
    CHECK_EQ(r.buttons, 0);
  }
}

TEST(control_mouse_recovery_resumes_output_without_a_bogus_nudge) {
  FakePorts ports;
  oc::MouseState s;
  oc::mouse_tick(s, input(0.0f, 0.0f, 0), ports);
  for (int ms = 10; ms <= 30; ms += 10) {
    oc::mouse_tick(s, failed_read(0.0f, 0.0f, ms), ports);
  }
  CHECK_EQ(ports.count("fault"), 1);

  // The stick is now held deflected. Ten good reads clear the fault; the
  // reports stay neutral until the tenth.
  int ms = 40;
  for (int k = 1; k < 10; ++k, ms += 10) {
    oc::mouse_tick(s, input(0.4f, 0.0f, ms, false, 1.0f + k, 0.0f), ports);
    CHECK_EQ(ports.mouse.back().dx, 0);
  }
  CHECK_EQ(ports.count("recovered"), 0);
  oc::mouse_tick(s, input(0.4f, 0.0f, ms, false, 11.0f, 0.0f), ports);
  CHECK_EQ(ports.count("recovered"), 1);
  CHECK_EQ(ports.mouse.back().dx, expected_delta(0.4f));
}

TEST(control_mouse_recovery_does_not_nudge_from_the_pre_fault_baseline) {
  FakePorts ports;
  oc::MouseState s;
  oc::mouse_tick(s, input(0.0f, 0.0f, 0), ports);
  for (int ms = 10; ms <= 30; ms += 10) {
    oc::mouse_tick(s, failed_read(0.0f, 0.0f, ms), ports);
  }
  // Held at 0.9 throughout recovery and after.
  for (int k = 0; k < 10; ++k) {
    oc::mouse_tick(s, input(0.9f, 0.0f, 40 + 10 * k, false, 1.0f + k, 0.0f), ports);
  }
  CHECK_EQ(ports.count("recovered"), 1);
  for (int k = 1; k <= 30; ++k) {
    oc::mouse_tick(s, input(0.9f, 0.0f, 130 + 10 * k, false, 20.0f + k, 0.0f), ports);
    CHECK(s.nudge == NudgeDirection::NONE);
    CHECK_EQ(ports.mouse.back().buttons, 0);
  }
}

TEST(control_xac_sensor_fault_centers_the_gamepad_after_six_failed_reads) {
  FakePorts ports;
  oc::XacState s;
  oc::xac_tick(s, input(0.5f, -0.5f, 0), ports);
  CHECK_NEAR(ports.xac.back().x, 0.5f, 1e-6);

  // The XAC loop ticks at 5 ms, so six failed reads (30 ms) trip it.
  for (int k = 1; k <= 5; ++k) {
    oc::xac_tick(s, failed_read(0.5f, -0.5f, 5 * k), ports);
    CHECK_NEAR(ports.xac.back().x, 0.5f, 1e-6);
  }
  CHECK_EQ(ports.count("fault"), 0);
  for (int k = 6; k <= 400; ++k) {
    oc::xac_tick(s, failed_read(0.5f, -0.5f, 5 * k), ports);
    CHECK_NEAR(ports.xac.back().x, 0.0f, 0.0);
    CHECK_NEAR(ports.xac.back().y, 0.0f, 0.0);
  }
  CHECK_EQ(ports.count("fault"), 1);
}

TEST(control_xac_drift_is_not_applied_while_faulted) {
  FakePorts ports;
  oc::XacState s;
  oc::xac_tick(s, input(0.0f, 0.0f, 0, false, 5.0f, 5.0f), ports);
  for (int ms = 5; ms <= 3000; ms += 5) {
    oc::xac_tick(s, failed_read(0.0f, 0.0f, ms, 5.0f, 5.0f), ports);
  }
  CHECK_EQ(ports.count("apply_drift"), 0);
  CHECK_EQ(s.common.drift_nudge_count, 0);
}

TEST(control_xac_recovery_resumes_normal_output_after_twenty_good_reads) {
  FakePorts ports;
  oc::XacState s;
  oc::xac_tick(s, input(0.0f, 0.0f, 0), ports);
  for (int k = 1; k <= 6; ++k) {
    oc::xac_tick(s, failed_read(0.0f, 0.0f, 5 * k), ports);
  }
  CHECK_EQ(ports.count("fault"), 1);
  for (int k = 1; k < 20; ++k) {
    oc::xac_tick(s, input(0.25f, 0.5f, 30 + 5 * k, false, 1.0f + k, 0.0f), ports);
    CHECK_NEAR(ports.xac.back().x, 0.0f, 0.0);
  }
  CHECK_EQ(ports.count("recovered"), 0);
  oc::xac_tick(s, input(0.25f, 0.5f, 130, false, 30.0f, 0.0f), ports);
  CHECK_EQ(ports.count("recovered"), 1);
  CHECK_NEAR(ports.xac.back().x, 0.25f, 1e-6);
  CHECK_NEAR(ports.xac.back().y, 0.5f, 1e-6);
}

TEST(control_recalibration_still_runs_while_the_sensor_is_faulted) {
  FakePorts ports;
  oc::MouseState s;
  oc::mouse_tick(s, input(0.0f, 0.0f, 0), ports);
  for (int ms = 10; ms <= 40; ms += 10) {
    oc::mouse_tick(s, failed_read(0.0f, 0.0f, ms), ports);
  }
  ports.calls.clear();
  oc::StepInput recal = failed_read(0.0f, 0.0f, 50);
  recal.recalibration_requested = true;
  oc::mouse_tick(s, recal, ports);
  CHECK(ports.calls == RECAL_SEQUENCE_MOUSE);
}

// ---- output hold (D22 rule 1: neutral during a firmware update) --------------

namespace {

oc::StepInput held(oc::StepInput in) {
  in.output_hold = true;
  return in;
}

} // namespace

TEST(control_mouse_output_hold_sends_neutral_and_releases_a_held_nudge) {
  FakePorts ports;
  oc::MouseState s = fresh_mouse();
  enter_nudge_tick(s, ports, 0.9f, 0.0f);
  CHECK(s.nudge == NudgeDirection::RIGHT);
  CHECK_EQ(ports.mouse.back().buttons, 0x02);

  // The very first held tick already reports neutral, and so does every later
  // one, however far the stick is pushed.
  for (int ms = 110; ms <= 200; ms += 10) {
    oc::mouse_tick(s, held(input(0.9f, 0.0f, ms)), ports);
    CHECK(s.nudge == NudgeDirection::NONE);
    CHECK_EQ(ports.mouse.back().buttons, 0);
    CHECK_EQ(ports.mouse.back().dx, 0);
    CHECK_EQ(ports.mouse.back().dy, 0);
    CHECK_EQ(ports.mouse.back().wheel, 0);
  }
  CHECK_EQ(ports.count("run_sweep"), 0);
  CHECK_EQ(ports.count("apply_drift"), 0);
}

TEST(control_mouse_output_hold_pre_empts_a_recalibration_request) {
  FakePorts ports;
  oc::MouseState s = fresh_mouse();
  oc::mouse_tick(s, held(input(0.0f, 0.0f, 10, /*recal=*/true)), ports);
  CHECK_EQ(ports.count("run_sweep"), 0);
  CHECK_EQ(ports.calls.size(), size_t{1});
  CHECK_EQ(ports.mouse.back().buttons, 0);
}

TEST(control_mouse_output_hold_drops_movement_a_pending_gesture_withheld) {
  FakePorts ports;
  oc::MouseState s = fresh_mouse();
  oc::mouse_tick(s, input(0.4f, 0.0f, 10), ports);
  CHECK(s.phase == oc::NudgePhase::PENDING);
  CHECK_EQ(ports.mouse.back().dx, 0);
  oc::mouse_tick(s, held(input(0.4f, 0.0f, 20)), ports);
  CHECK_EQ(ports.mouse.back().dx, 0);
  // Released: the cursor follows the stick, with no burst from before the hold.
  oc::mouse_tick(s, input(0.4f, 0.0f, 30), ports);
  CHECK(s.phase == oc::NudgePhase::IDLE);
  CHECK_EQ(ports.mouse.back().dx, expected_delta(0.4f));
}

TEST(control_mouse_output_hold_release_resumes_without_a_bogus_nudge) {
  FakePorts ports;
  oc::MouseState s = fresh_mouse();
  // The stick is pushed over while held; the first free tick must move the
  // cursor rather than see a jump from the pre-hold reading as a nudge.
  oc::mouse_tick(s, held(input(0.4f, 0.0f, 50)), ports);
  oc::mouse_tick(s, input(0.4f, 0.0f, 60), ports);
  CHECK(s.nudge == NudgeDirection::NONE);
  CHECK_EQ(ports.mouse.back().dx, expected_delta(0.4f));
}

TEST(control_xac_output_hold_centers_the_gamepad_until_released) {
  FakePorts ports;
  oc::XacState s;
  oc::xac_tick(s, input(0.7f, -0.5f, 0), ports);
  CHECK_EQ(ports.xac.back().x, 0.7f);

  oc::xac_tick(s, held(input(0.7f, -0.5f, 5)), ports);
  CHECK_EQ(ports.xac.back().x, 0.0f);
  CHECK_EQ(ports.xac.back().y, 0.0f);
  oc::xac_tick(s, held(input(0.7f, -0.5f, 10, /*recal=*/true)), ports);
  CHECK_EQ(ports.xac.back().x, 0.0f);
  CHECK_EQ(ports.count("run_sweep"), 0);

  oc::xac_tick(s, input(0.7f, -0.5f, 15), ports);
  CHECK_EQ(ports.xac.back().x, 0.7f);
  CHECK_EQ(ports.xac.back().y, -0.5f);
}

// ---- needs_calibration (D26) ------------------------------------------------

namespace {

oc::StepInput uncalibrated(oc::StepInput in) {
  in.needs_calibration = true;
  return in;
}

} // namespace

TEST(control_holds_output_covers_updates_and_a_missing_calibration) {
  oc::StepInput in = input(0.0f, 0.0f, 0);
  CHECK(!oc::holds_output(in));
  CHECK(oc::holds_output(held(in)));
  CHECK(oc::holds_output(uncalibrated(in)));
  // A recalibration ends a needs-calibration hold but waits out an update.
  CHECK(!oc::holds_output(uncalibrated(input(0.0f, 0.0f, 0, /*recal=*/true))));
  CHECK(oc::holds_output(held(input(0.0f, 0.0f, 0, /*recal=*/true))));
}

TEST(control_mouse_needs_calibration_sends_neutral_however_far_the_stick_is) {
  FakePorts ports;
  oc::MouseState s = fresh_mouse();
  // Noise or a push: with no usable calibration nothing reaches the host, not
  // a movement, a nudge click, or a drift correction.
  for (int ms = 10; ms <= 3000; ms += 10) {
    const float x = (ms / 10) % 2 ? 0.9f : -0.9f;
    oc::mouse_tick(s, uncalibrated(input(x, 0.3f, ms)), ports);
    CHECK_EQ(ports.mouse.back().buttons, 0);
    CHECK_EQ(ports.mouse.back().dx, 0);
    CHECK_EQ(ports.mouse.back().dy, 0);
    CHECK_EQ(ports.mouse.back().wheel, 0);
  }
  CHECK(s.nudge == NudgeDirection::NONE);
  CHECK_EQ(ports.count("run_sweep"), 0);
  CHECK_EQ(ports.count("apply_drift"), 0);
  CHECK_EQ(ports.count("save"), 0);
}

TEST(control_mouse_needs_calibration_keeps_the_sensor_monitor_running) {
  // The update confirm checks read the sensor state, so a board waiting for
  // calibration must still report its sensor as observed and healthy.
  FakePorts ports;
  oc::MouseState s = fresh_mouse();
  for (int ms = 10; ms <= 500; ms += 10) {
    oc::mouse_tick(s, uncalibrated(input(0.0f, 0.0f, ms, false, 1.0f + ms * 1e-3f, 2.0f)), ports);
  }
  CHECK_EQ(ports.observed, 1);
  CHECK_EQ(ports.count("fault"), 0);
}

TEST(control_mouse_needs_calibration_lets_a_recalibration_run) {
  FakePorts ports;
  ports.sweep_range.usable_radius = 40.0f;
  oc::MouseState s = fresh_mouse();
  oc::mouse_tick(s, uncalibrated(input(0.0f, 0.0f, 10, /*recal=*/true)), ports);
  CHECK(ports.calls == RECAL_SEQUENCE_MOUSE);
  CHECK_NEAR(s.common.range.usable_radius, 40.0f, 0.0);
}

TEST(control_mouse_resumes_once_the_needs_calibration_flag_clears) {
  FakePorts ports;
  oc::MouseState s = fresh_mouse();
  oc::mouse_tick(s, uncalibrated(input(0.4f, 0.0f, 50)), ports);
  CHECK_EQ(ports.mouse.back().dx, 0);
  // The caller clears the flag after a successful sweep: the next tick moves
  // the cursor, with no nudge from the reading taken during the hold.
  oc::mouse_tick(s, input(0.4f, 0.0f, 60), ports);
  CHECK(s.nudge == NudgeDirection::NONE);
  CHECK_EQ(ports.mouse.back().dx, expected_delta(0.4f));
}

TEST(control_mouse_failed_recalibration_leaves_the_hold_to_the_caller) {
  // A failed (or unusable) sweep changes nothing; the caller keeps
  // needs_calibration set, so the following ticks stay neutral.
  FakePorts ports;
  ports.sweep_ok = false;
  oc::MouseState s = fresh_mouse();
  s.common.range.usable_radius = 0.055f;
  oc::mouse_tick(s, uncalibrated(input(0.0f, 0.0f, 10, /*recal=*/true)), ports);
  CHECK_EQ(ports.count("run_sweep"), 1);
  CHECK_NEAR(s.common.range.usable_radius, 0.055f, 0.0);
  oc::mouse_tick(s, uncalibrated(input(0.9f, 0.0f, 20)), ports);
  CHECK_EQ(ports.mouse.back().dx, 0);
}

TEST(control_xac_needs_calibration_centers_the_gamepad) {
  FakePorts ports;
  oc::XacState s;
  oc::xac_tick(s, uncalibrated(input(0.7f, -0.5f, 0)), ports);
  CHECK_EQ(ports.xac.back().x, 0.0f);
  CHECK_EQ(ports.xac.back().y, 0.0f);
  oc::xac_tick(s, uncalibrated(input(0.7f, -0.5f, 5, /*recal=*/true)), ports);
  CHECK_EQ(ports.count("run_sweep"), 1);
  oc::xac_tick(s, input(0.7f, -0.5f, 10), ports);
  CHECK_EQ(ports.xac.back().x, 0.7f);
}

TEST(recalibration_gate_refuses_a_second_request_until_the_sweep_finishes) {
  oc::RecalibrationGate gate;
  std::error_code ec;
  CHECK(!gate.take()); // nothing requested yet
  CHECK(gate.request(ec));
  CHECK(!ec);

  // Pending, not yet taken: refused.
  CHECK(!gate.request(ec));
  CHECK(ec == std::errc::device_or_resource_busy);

  // The loop takes it once; the sweep is now running and still busy.
  CHECK(gate.take());
  CHECK(!gate.take());
  ec.clear();
  CHECK(!gate.request(ec));
  CHECK(ec == std::errc::device_or_resource_busy);
  CHECK(!gate.take()); // the refused request did not queue a second sweep

  gate.finish();
  ec.clear();
  CHECK(gate.request(ec));
  CHECK(!ec);
  CHECK(gate.take());
}

TEST(recalibration_gate_accepts_a_finish_only_while_the_range_stage_samples) {
  using Stage = Cal::Stage;
  oc::RecalibrationGate gate;
  std::error_code ec;
  CHECK(!gate.request_finish()); // idle
  CHECK(gate.request(ec));
  CHECK(!gate.request_finish()); // requested, not running yet
  CHECK(gate.take());
  CHECK(!gate.request_finish()); // running, but the window is closed

  // The center stages keep the window closed.
  for (Stage s : {Stage::CENTER_SETTLE, Stage::CENTER_MEASURE, Stage::NOISE_SETTLE,
                  Stage::NOISE_MEASURE, Stage::RANGE_PREPARE}) {
    gate.sweep_stage(s);
    CHECK(!gate.request_finish());
  }
  CHECK(!gate.take_finish());

  gate.sweep_stage(Stage::RANGE_SWEEP);
  CHECK(!gate.take_finish()); // nothing asked yet
  CHECK(gate.request_finish());
  // A later report of the same stage keeps the request (only edges reset it).
  gate.sweep_stage(Stage::RANGE_SWEEP);
  CHECK(gate.take_finish());
  CHECK(!gate.take_finish()); // consumed once

  // Leaving the stage closes the window and drops an unconsumed request.
  CHECK(gate.request_finish());
  gate.sweep_stage(Stage::FINISHING);
  CHECK(!gate.take_finish());
  CHECK(!gate.request_finish());
}

TEST(recalibration_gate_finish_never_leaks_into_the_next_sweep) {
  oc::RecalibrationGate gate;
  std::error_code ec;
  CHECK(gate.request(ec));
  CHECK(gate.take());
  gate.set_finish_window(true);
  CHECK(gate.request_finish());
  gate.finish(); // the sweep ended (say it failed) before polling the request
  CHECK(!gate.take_finish());
  CHECK(!gate.request_finish()); // idle again

  CHECK(gate.request(ec));
  CHECK(gate.take());
  CHECK(!gate.request_finish()); // a new sweep starts with its window closed
  gate.sweep_stage(Cal::Stage::RANGE_SWEEP);
  CHECK(!gate.take_finish());
}

// ---- nudge calibration ------------------------------------------------------

namespace {

using Report = Cal::NudgeCalibrationReport;
using Status = Report::Status;

// The stick direction (unit vector) for a cardinal nudge.
void unit(NudgeDirection d, float &x, float &y) {
  x = d == NudgeDirection::RIGHT ? 1.0f : d == NudgeDirection::LEFT ? -1.0f : 0.0f;
  y = d == NudgeDirection::FORWARD ? FORWARD_Y : d == NudgeDirection::BACK ? -FORWARD_Y : 0.0f;
}

/// One push: rest, a linear rise to `peak`, a hold, a linear fall, rest again.
struct Push {
  NudgeDirection dir{NudgeDirection::FORWARD};
  float peak{0.8f};
  int rise_ms{60};
  int hold_ms{150};
  int fall_ms{60};
};

/// The stick position `t` ms after the push began (0 before and after it).
void push_at(const Push &p, int t, float &x, float &y) {
  float m = 0.0f;
  if (t <= 0) {
    m = 0.0f;
  } else if (t < p.rise_ms) {
    m = p.peak * static_cast<float>(t) / static_cast<float>(p.rise_ms);
  } else if (t < p.rise_ms + p.hold_ms) {
    m = p.peak;
  } else if (t < p.rise_ms + p.hold_ms + p.fall_ms) {
    const int into = t - p.rise_ms - p.hold_ms;
    m = p.peak * (1.0f - static_cast<float>(into) / static_cast<float>(p.fall_ms));
  }
  unit(p.dir, x, y);
  x *= m;
  y *= m;
}

int push_length(const Push &p) { return p.rise_ms + p.hold_ms + p.fall_ms + 10; }

// Raw readings carry a little noise, as a real sensor's do, so the stuck-sensor
// check (D21) does not trip during a long calibration.
oc::StepInput cal_input(float x, float y, int ms) {
  const float noise = 0.01f * static_cast<float>((ms / 10) % 7);
  oc::StepInput in = input(x, y, ms, false, 40.0f * x + noise, 40.0f * y - noise);
  in.settings.nudge_enabled = false; // the calibration does not depend on the switch
  return in;
}

/// Feeds `rest_ms` of rest and then the push through mouse_tick, 10 ms a tick,
/// from `t`. Returns the time after the push.
int drive_push(oc::MouseState &s, FakePorts &ports, int t, const Push &p, int rest_ms = 400) {
  for (int end = t + rest_ms; t < end; t += 10) {
    oc::mouse_tick(s, cal_input(0.0f, 0.0f, t), ports);
  }
  const int start = t;
  for (; t <= start + push_length(p); t += 10) {
    float x, y;
    push_at(p, t - start, x, y);
    oc::mouse_tick(s, cal_input(x, y, t), ports);
  }
  return t;
}

/// Starts a calibration at `t` with the stick at rest.
void start_calibration(oc::MouseState &s, FakePorts &ports, int t) {
  oc::StepInput in = cal_input(0.0f, 0.0f, t);
  in.nudge_calibration_start = true;
  oc::mouse_tick(s, in, ports);
}

std::vector<Report> final_reports(const FakePorts &ports) {
  std::vector<Report> out;
  for (const auto &r : ports.nudge_reports) {
    if (r.status != Status::RUNNING) {
      out.push_back(r);
    }
  }
  return out;
}

/// NUDGE_CAL_REPEATS pushes of each kind, in the order the calibration asks for them.
std::vector<Push> twelve(const std::array<Push, 4> &kinds) {
  std::vector<Push> out;
  for (const NudgeDirection d : oc::NUDGE_CAL_ORDER) {
    for (const auto &k : kinds) {
      if (k.dir == d) {
        for (int i = 0; i < oc::NUDGE_CAL_REPEATS; ++i) {
          out.push_back(k);
        }
      }
    }
  }
  return out;
}

// Different in each direction, as a real hand would be: back is the weakest
// and slowest.
const std::array<Push, 4> VARIED{{
    {NudgeDirection::FORWARD, 0.9f, 40, 150, 50},
    {NudgeDirection::RIGHT, 0.7f, 80, 150, 60},
    {NudgeDirection::BACK, 0.5f, 120, 150, 80},
    {NudgeDirection::LEFT, 0.8f, 60, 150, 60},
}};

} // namespace

TEST(control_window_rise_of_a_step_is_the_whole_step) {
  std::vector<oc::NudgeSample> trace{{0, 0.0f}};
  for (int t = 10; t <= 300; t += 10) {
    trace.push_back({t, 0.8f});
  }
  CHECK_NEAR(oc::window_rise(trace, milliseconds(100)), 0.8f, 1e-6);
}

TEST(control_window_rise_of_a_ramp_is_what_the_window_spans) {
  // 0.2 per 10 ms up to 0.8, then held: a 50 ms window spans the whole 40 ms
  // ramp, a 20 ms one two steps of it.
  std::vector<oc::NudgeSample> trace{{0, 0.0f}, {10, 0.2f}, {20, 0.4f}, {30, 0.6f}, {40, 0.8f}};
  for (int t = 50; t <= 300; t += 10) {
    trace.push_back({t, 0.8f});
  }
  CHECK_NEAR(oc::window_rise(trace, milliseconds(50)), 0.8f, 1e-6);
  CHECK_NEAR(oc::window_rise(trace, milliseconds(20)), 0.4f, 1e-6);
}

TEST(control_nudge_calibration_is_not_pulled_down_by_one_gentle_push) {
  // Eleven full pushes and one gentle one: the threshold follows the typical push.
  FakePorts ports;
  oc::MouseState s;
  start_calibration(s, ports, 0);
  int t = 10;
  for (int i = 0; i < oc::NUDGE_CAL_TOTAL; ++i) {
    const NudgeDirection d = oc::NUDGE_CAL_ORDER[i / oc::NUDGE_CAL_REPEATS];
    t = drive_push(s, ports, t, {d, i == 7 ? 0.4f : 0.95f, 50, 150, 60});
  }
  const auto finals = final_reports(ports);
  CHECK_EQ(finals.size(), size_t{1});
  CHECK(finals.front().status == Status::SUCCEEDED);
  CHECK_NEAR(finals.front().enter_threshold, oc::NUDGE_CAL_ENTER_MARGIN * 0.95f, 0.02);
}

TEST(control_nudge_calibration_median_of_an_even_count_is_the_middle_pair) {
  std::vector<float> v{0.9f, 0.5f, 0.7f, 0.8f};
  CHECK_NEAR(oc::median_of(v), 0.75f, 1e-6);
  std::vector<float> odd{0.3f, 0.9f, 0.6f};
  CHECK_NEAR(oc::median_of(odd), 0.6f, 1e-6);
}

TEST(control_nudge_calibration_of_full_nudges_sets_a_high_enter_threshold) {
  // Full pushes (peak 1.0, 50 ms rise) in every direction: the threshold lands
  // near the push, NUDGE_CAL_ENTER_MARGIN of it, not half of it.
  FakePorts ports;
  oc::MouseState s;
  start_calibration(s, ports, 0);
  int t = 10;
  for (const NudgeDirection d : oc::NUDGE_CAL_ORDER) {
    for (int i = 0; i < oc::NUDGE_CAL_REPEATS; ++i) {
      t = drive_push(s, ports, t, {d, 1.0f, 50, 150, 60});
    }
  }
  const auto finals = final_reports(ports);
  CHECK_EQ(finals.size(), size_t{1});
  CHECK(finals.front().status == Status::SUCCEEDED);
  CHECK(finals.front().enter_threshold >= 0.7f);
  CHECK(finals.front().enter_threshold <= oc::NUDGE_CAL_ENTER_MARGIN + 1e-6f);
}

TEST(control_nudge_calibration_full_run_succeeds_and_every_nudge_clicks_with_the_result) {
  FakePorts ports;
  oc::MouseState s;
  start_calibration(s, ports, 0);
  CHECK(s.nudge_calibration.running());
  CHECK(ports.nudge_reports.front().status == Status::RUNNING);
  CHECK_EQ(ports.nudge_reports.front().total, oc::NUDGE_CAL_TOTAL);
  CHECK_EQ(ports.nudge_reports.front().expected_direction,
           static_cast<std::uint8_t>(NudgeDirection::FORWARD));

  int t = 10;
  for (const auto &p : twelve(VARIED)) {
    t = drive_push(s, ports, t, p);
  }
  CHECK(!s.nudge_calibration.running());
  const auto finals = final_reports(ports);
  CHECK_EQ(finals.size(), size_t{1});
  const Report &r = finals.front();
  CHECK(r.status == Status::SUCCEEDED);
  CHECK_EQ(r.accepted, oc::NUDGE_CAL_TOTAL);
  // The median push rises 0.75 (between the 0.7 and 0.8 ones): the threshold
  // is NUDGE_CAL_ENTER_MARGIN of it, above the weak back push.
  CHECK_NEAR(r.enter_threshold, oc::NUDGE_CAL_ENTER_MARGIN * 0.75f, 0.02);
  CHECK_NEAR(r.exit_threshold, oc::NUDGE_CAL_EXIT_FRACTION * 0.5f, 1e-6);
  CHECK(r.hold_time_ms >= static_cast<std::uint32_t>(oc::NUDGE_CAL_MIN_WINDOW.count()));
  CHECK(r.hold_time_ms <= static_cast<std::uint32_t>(oc::NUDGE_CAL_MAX_WINDOW.count()));
  CHECK_EQ(r.hold_time_ms % 10, 0u);

  // Every report sent while it ran was neutral: the nudges did not click.
  for (const auto &m : ports.mouse) {
    CHECK_EQ(m.buttons, 0);
    CHECK_EQ(m.dx, 0);
    CHECK_EQ(m.dy, 0);
    CHECK_EQ(m.wheel, 0);
  }

  // Replayed through the real detector with the derived settings, every kind
  // of push at least as big as the threshold enters the right nudge whatever
  // the phase, and lets go; the weak back push is deliberately left out.
  oc::DeviceSettings tuned;
  tuned.nudge_enabled = true;
  tuned.nudge_distance_threshold = r.enter_threshold;
  tuned.nudge_exit_threshold = r.exit_threshold;
  tuned.nudge_hold_time = milliseconds(r.hold_time_ms);
  for (const auto &p : VARIED) {
    for (int phase = 0; phase < static_cast<int>(r.hold_time_ms); phase += 10) {
      oc::MouseState m;
      int now = 0;
      auto step = [&](float x, float y) {
        oc::StepInput in = input(x, y, now);
        in.settings = tuned;
        oc::mouse_step(m, in);
        now += 10;
      };
      for (int i = 0; i < 50 + phase / 10; ++i) {
        step(0.0f, 0.0f);
      }
      bool entered = false;
      bool wrong = false;
      for (int into = 0; into <= push_length(p); into += 10) {
        float x, y;
        push_at(p, into, x, y);
        step(x, y);
        entered = entered || m.nudge == p.dir;
        wrong = wrong || (m.nudge != NudgeDirection::NONE && m.nudge != p.dir);
      }
      for (int i = 0; i < 2 * static_cast<int>(r.hold_time_ms) / 10 + 2; ++i) {
        step(0.0f, 0.0f);
      }
      CHECK_EQ(entered, p.peak >= r.enter_threshold);
      CHECK(!wrong);
      CHECK(m.nudge == NudgeDirection::NONE);
    }
  }
}

TEST(control_nudge_calibration_counts_only_the_direction_asked_for_and_big_enough_pushes) {
  FakePorts ports;
  oc::MouseState s;
  start_calibration(s, ports, 0);
  int t = drive_push(s, ports, 10, {NudgeDirection::RIGHT, 0.8f}); // FORWARD is asked for
  auto last = ports.nudge_reports.back();
  CHECK(last.last_attempt == Report::Attempt::WRONG_DIRECTION);
  CHECK_EQ(last.last_direction, static_cast<std::uint8_t>(NudgeDirection::RIGHT));
  CHECK_EQ(last.accepted, 0);

  t = drive_push(s, ports, t, {NudgeDirection::FORWARD, 0.2f}); // under NUDGE_CAL_MIN_PEAK
  last = ports.nudge_reports.back();
  CHECK(last.last_attempt == Report::Attempt::TOO_SMALL);
  CHECK_EQ(last.accepted, 0);

  drive_push(s, ports, t, {NudgeDirection::FORWARD, 0.8f});
  last = ports.nudge_reports.back();
  CHECK(last.last_attempt == Report::Attempt::ACCEPTED);
  CHECK_EQ(last.accepted, 1);
  CHECK(s.nudge_calibration.running());
}

TEST(control_nudge_calibration_ignores_a_push_made_before_the_stick_settled) {
  FakePorts ports;
  oc::MouseState s;
  start_calibration(s, ports, 0);
  // Only 100 ms of rest before the push: shorter than NUDGE_CAL_REST_HOLD.
  int t = drive_push(s, ports, 10, {NudgeDirection::FORWARD, 0.8f}, 100);
  CHECK(ports.nudge_reports.back().last_attempt == Report::Attempt::NONE);
  CHECK_EQ(ports.nudge_reports.back().accepted, 0);
  // The ready flag goes up once it has rested long enough.
  for (int end = t + 400; t < end; t += 10) {
    oc::mouse_tick(s, cal_input(0.0f, 0.0f, t), ports);
  }
  CHECK(ports.nudge_reports.back().ready);
}

TEST(control_nudge_calibration_cancel_changes_nothing_and_the_cursor_moves_again) {
  FakePorts ports;
  oc::MouseState s;
  start_calibration(s, ports, 0);
  int t = drive_push(s, ports, 10, {NudgeDirection::FORWARD, 0.8f});
  oc::StepInput in = cal_input(0.0f, 0.0f, t);
  in.nudge_calibration_cancel = true;
  oc::mouse_tick(s, in, ports);
  CHECK(!s.nudge_calibration.running());
  const auto finals = final_reports(ports);
  CHECK_EQ(finals.size(), size_t{1});
  CHECK(finals.front().status == Status::CANCELLED);
  CHECK(!finals.front().message.empty());

  // The detector starts fresh, so this push is followed like any other: it is
  // not a nudge, and all of its movement reaches the cursor.
  ports.mouse.clear();
  int sum_dx = 0;
  for (int i = 1; i <= 20; ++i) {
    oc::mouse_tick(s, input(0.4f, 0.0f, t + 10 * i), ports);
    CHECK_EQ(ports.mouse.back().buttons, 0);
    sum_dx += ports.mouse.back().dx;
  }
  CHECK_EQ(sum_dx, 20 * expected_delta(0.4f));
}

TEST(control_nudge_calibration_start_and_cancel_in_one_tick_end_cancelled) {
  FakePorts ports;
  oc::MouseState s;
  oc::StepInput in = cal_input(0.0f, 0.0f, 0);
  in.nudge_calibration_start = true;
  in.nudge_calibration_cancel = true;
  oc::mouse_tick(s, in, ports);
  CHECK(!s.nudge_calibration.running());
  CHECK_EQ(ports.nudge_reports.size(), size_t{2});
  CHECK(ports.nudge_reports[0].status == Status::RUNNING);
  CHECK(ports.nudge_reports[1].status == Status::CANCELLED);
}

TEST(control_nudge_calibration_cancel_without_one_running_reports_nothing) {
  FakePorts ports;
  oc::MouseState s;
  oc::StepInput in = cal_input(0.0f, 0.0f, 0);
  in.nudge_calibration_cancel = true;
  oc::mouse_tick(s, in, ports);
  CHECK(ports.nudge_reports.empty());
}

TEST(control_nudge_calibration_times_out_without_attempts) {
  FakePorts ports;
  oc::MouseState s;
  start_calibration(s, ports, 0);
  oc::mouse_tick(s, cal_input(0.0f, 0.0f, 29990), ports);
  CHECK(s.nudge_calibration.running());
  oc::mouse_tick(s, cal_input(0.0f, 0.0f, 30000), ports);
  CHECK(!s.nudge_calibration.running());
  const auto finals = final_reports(ports);
  CHECK_EQ(finals.size(), size_t{1});
  CHECK(finals.front().status == Status::FAILED);
}

TEST(control_nudge_calibration_fails_for_pushes_too_slow_to_tell_from_cursor_motion) {
  FakePorts ports;
  oc::MouseState s;
  start_calibration(s, ports, 0);
  int t = 10;
  // 0.6 over 4 s: even the longest window sees a rise of only about 0.075.
  const Push slow{NudgeDirection::FORWARD, 0.6f, 4000, 100, 100};
  for (const NudgeDirection d : oc::NUDGE_CAL_ORDER) {
    for (int i = 0; i < oc::NUDGE_CAL_REPEATS; ++i) {
      Push p = slow;
      p.dir = d;
      t = drive_push(s, ports, t, p);
    }
  }
  const auto finals = final_reports(ports);
  CHECK_EQ(finals.size(), size_t{1});
  CHECK(finals.front().status == Status::FAILED);
  CHECK(finals.front().message.find("too slow") != std::string::npos);
  CHECK_EQ(finals.front().enter_threshold, 0.0f);
}

TEST(control_nudge_calibration_is_stopped_by_a_recalibration_an_update_or_a_sensor_fault) {
  {
    FakePorts ports;
    oc::MouseState s;
    start_calibration(s, ports, 0);
    oc::mouse_tick(s, input(0.0f, 0.0f, 10, true), ports);
    CHECK(!s.nudge_calibration.running());
    CHECK(final_reports(ports).front().status == Status::CANCELLED);
    CHECK_EQ(ports.count("run_sweep"), 1);
  }
  {
    FakePorts ports;
    oc::MouseState s;
    start_calibration(s, ports, 0);
    oc::StepInput in = cal_input(0.0f, 0.0f, 10);
    in.output_hold = true;
    oc::mouse_tick(s, in, ports);
    CHECK(!s.nudge_calibration.running());
    CHECK(final_reports(ports).front().status == Status::FAILED);
  }
  {
    FakePorts ports;
    oc::MouseState s;
    start_calibration(s, ports, 0);
    for (int i = 1; i <= oc::MOUSE_SENSOR_FAULT_CONFIG.trip_after_failed_reads; ++i) {
      oc::mouse_tick(s, failed_read(0.0f, 0.0f, i * 10), ports);
    }
    CHECK(!s.nudge_calibration.running());
    CHECK_EQ(final_reports(ports).size(), size_t{1});
    CHECK(final_reports(ports).front().status == Status::FAILED);
  }
}

TEST(control_nudge_calibration_start_is_refused_without_a_usable_calibration) {
  FakePorts ports;
  oc::MouseState s;
  oc::StepInput in = cal_input(0.0f, 0.0f, 0);
  in.needs_calibration = true;
  in.nudge_calibration_start = true;
  oc::mouse_tick(s, in, ports);
  CHECK(!s.nudge_calibration.running());
  CHECK_EQ(ports.nudge_reports.size(), size_t{1});
  CHECK(ports.nudge_reports.front().status == Status::FAILED);
}

TEST(control_nudge_calibration_start_is_refused_in_xac_mode) {
  FakePorts ports;
  oc::XacState s;
  oc::StepInput in = cal_input(0.0f, 0.0f, 0);
  in.nudge_calibration_start = true;
  oc::xac_tick(s, in, ports);
  CHECK_EQ(ports.nudge_reports.size(), size_t{1});
  CHECK(ports.nudge_reports.front().status == Status::FAILED);
}

TEST(nudge_calibration_gate_refuses_a_second_start_until_finish) {
  oc::NudgeCalibrationGate gate;
  std::error_code ec;
  CHECK(!gate.busy());
  CHECK(!gate.request_cancel()); // nothing to cancel
  CHECK(gate.request_start(ec));
  CHECK(gate.busy());
  CHECK(!gate.request_start(ec));
  CHECK(ec == std::errc::device_or_resource_busy);
  CHECK(gate.take_start());
  CHECK(!gate.take_start()); // once
  CHECK(gate.request_cancel());
  CHECK(gate.take_cancel());
  CHECK(!gate.take_cancel()); // once
  gate.finish();
  CHECK(!gate.busy());
  ec.clear();
  CHECK(gate.request_start(ec));
}

TEST(nudge_calibration_gate_finish_drops_an_untaken_cancel) {
  oc::NudgeCalibrationGate gate;
  std::error_code ec;
  CHECK(gate.request_start(ec));
  CHECK(gate.take_start());
  CHECK(gate.request_cancel());
  gate.finish();
  CHECK(!gate.take_cancel());
}

// ---- left-click drag --------------------------------------------------------

TEST(control_left_click_does_not_move_the_cursor_before_it_settles) {
  oc::MouseState s = fresh_mouse();
  enter_nudge(s, 0.0f, FORWARD_Y * 0.8f); // left click down at t = 100
  // Push forward and keep going a little further: the anchor follows.
  for (int t = 110; t < 200; t += 10) {
    const auto out = oc::mouse_step(s, input(0.0f, FORWARD_Y * (0.8f + 0.001f * (t - 100)), t));
    CHECK(s.nudge == NudgeDirection::FORWARD);
    CHECK_EQ(out.mouse.buttons, 0x01);
    CHECK_EQ(out.mouse.dx, 0);
    CHECK_EQ(out.mouse.dy, 0);
  }
}

TEST(control_held_left_click_drags_relative_to_where_it_settled) {
  oc::MouseState s = fresh_mouse();
  enter_nudge(s, 0.0f, FORWARD_Y * 0.9f); // left click down at t = 100
  oc::mouse_step(s, input(0.0f, FORWARD_Y * 0.9f, 150));
  // Settled at t = 200 with the stick still held: no creep while it stays put.
  auto out = oc::mouse_step(s, input(0.05f, FORWARD_Y * 0.9f, 200));
  CHECK_EQ(out.mouse.buttons, 0x01);
  CHECK_EQ(out.mouse.dx, 0);
  CHECK_EQ(out.mouse.dy, 0);
  // Steering right while still pushed drags right with the button held.
  out = oc::mouse_step(s, input(0.5f, FORWARD_Y * 0.9f, 210));
  CHECK_EQ(out.mouse.buttons, 0x01);
  CHECK(out.mouse.dx > 0);
  CHECK_EQ(out.mouse.dy, 0);
  // Back at the anchor and eased a little toward center (0.85, still above the
  // 0.8 exit): the button stays down and the cursor does not move.
  out = oc::mouse_step(s, input(0.0f, FORWARD_Y * 0.85f, 220));
  CHECK_EQ(out.mouse.buttons, 0x01);
  CHECK_EQ(out.mouse.dx, 0);
  CHECK_EQ(out.mouse.dy, 0);
  // Further back, past the exit threshold, lets go.
  out = oc::mouse_step(s, input(0.0f, FORWARD_Y * 0.3f, 230));
  CHECK(s.nudge == NudgeDirection::NONE);
  CHECK_EQ(out.mouse.buttons, 0);
}

TEST(control_held_right_click_and_scroll_still_do_not_move_the_cursor) {
  for (const float x : {0.9f, -0.9f}) {
    oc::MouseState s = fresh_mouse();
    enter_nudge(s, x, 0.0f);
    const auto out = oc::mouse_step(s, input(x, 0.5f, 300));
    CHECK(s.nudge != NudgeDirection::NONE);
    CHECK_EQ(out.mouse.dx, 0);
    CHECK_EQ(out.mouse.dy, 0);
  }
}

// ---- left click: no drag on the way back ------------------------------------

namespace {

oc::StepInput calibrated_input(float x, float y, int ms) {
  oc::StepInput in = input(x, y, ms);
  in.settings.nudge_distance_threshold = 0.5f;
  in.settings.nudge_exit_threshold = 0.45f;
  in.settings.nudge_hold_time = milliseconds(100);
  return in;
}

// Moves the stick in a straight line from (x0, y0) at t0 to (x1, y1) at t1, 10 ms
// a poll, appending every report. Returns the next free time.
int move_stick(oc::MouseState &s, std::vector<oc::MouseReport> &reports, float x0, float y0,
               float x1, float y1, int t0, int t1) {
  for (int t = t0 + 10; t <= t1; t += 10) {
    const float f = static_cast<float>(t - t0) / static_cast<float>(t1 - t0);
    reports.push_back(
        oc::mouse_step(s, calibrated_input(x0 + (x1 - x0) * f, y0 + (y1 - y0) * f, t)).mouse);
  }
  return t1 + 10;
}

} // namespace

TEST(control_left_click_does_not_drag_while_the_stick_returns_to_center) {
  oc::MouseState s;
  oc::mouse_step(s, calibrated_input(0.0f, 0.0f, 0));
  std::vector<oc::MouseReport> reports;
  move_stick(s, reports, 0.0f, 0.0f, 0.0f, FORWARD_Y * 0.9f, 0, 30);
  CHECK(s.nudge == NudgeDirection::FORWARD);
  // Held past nudge_hold_time, then eased back to center over 200 ms.
  for (int t = 40; t <= 200; t += 10) {
    reports.push_back(oc::mouse_step(s, calibrated_input(0.0f, FORWARD_Y * 0.9f, t)).mouse);
  }
  const std::size_t before_return = reports.size();
  move_stick(s, reports, 0.0f, FORWARD_Y * 0.9f, 0.0f, 0.0f, 200, 400);
  bool released = false;
  for (std::size_t i = 0; i < reports.size(); ++i) {
    if (reports[i].buttons == 0x01) {
      CHECK_EQ(reports[i].dx, 0);
      CHECK_EQ(reports[i].dy, 0);
    } else if (i >= before_return) {
      released = true;
    }
  }
  CHECK(released);
  CHECK(s.nudge == NudgeDirection::NONE);
}

TEST(control_left_click_still_drags_when_steered_sideways_or_further_out) {
  oc::MouseState s;
  oc::mouse_step(s, calibrated_input(0.0f, 0.0f, 0));
  std::vector<oc::MouseReport> reports;
  move_stick(s, reports, 0.0f, 0.0f, 0.0f, FORWARD_Y * 0.9f, 0, 30);
  for (int t = 40; t <= 200; t += 10) {
    oc::mouse_step(s, calibrated_input(0.0f, FORWARD_Y * 0.9f, t));
  }
  auto out = oc::mouse_step(s, calibrated_input(0.5f, FORWARD_Y * 0.9f, 210));
  CHECK_EQ(out.mouse.buttons, 0x01);
  CHECK(out.mouse.dx > 0);
  // Eased back short of the push: no drag. Pushed out again: drags again.
  out = oc::mouse_step(s, calibrated_input(0.0f, FORWARD_Y * 0.6f, 220));
  CHECK_EQ(out.mouse.buttons, 0x01);
  CHECK_EQ(out.mouse.dy, 0);
  out = oc::mouse_step(s, calibrated_input(0.0f, FORWARD_Y * 1.3f, 230));
  CHECK_EQ(out.mouse.buttons, 0x01);
  CHECK(out.mouse.dy != 0);
}

// ---- fast reversals do not click --------------------------------------------

namespace {

// Eases the stick from rest to (x, y) over `ms`, slowly enough not to nudge.
int ease_to(oc::MouseState &s, float x, float y, int t0, int ms = 400) {
  std::vector<oc::MouseReport> r;
  return move_stick(s, r, 0.0f, 0.0f, x, y, t0, t0 + ms);
}

bool any_click_or_wheel(const std::vector<oc::MouseReport> &reports) {
  for (const auto &r : reports) {
    if (r.buttons != 0 || r.wheel != 0) {
      return true;
    }
  }
  return false;
}

// Holds the stick at (x, y) for `ms` from t, appending the reports.
int hold_stick(oc::MouseState &s, std::vector<oc::MouseReport> &reports, float x, float y, int t,
               int ms) {
  for (const int end = t + ms; t < end; t += 10) {
    reports.push_back(oc::mouse_step(s, calibrated_input(x, y, t)).mouse);
  }
  return t;
}

} // namespace

TEST(control_nudge_ignores_a_fast_left_to_right_reversal) {
  oc::MouseState s;
  oc::mouse_step(s, calibrated_input(0.0f, 0.0f, 0));
  int t = ease_to(s, -0.6f, 0.0f, 0);
  std::vector<oc::MouseReport> reports;
  t = hold_stick(s, reports, -0.6f, 0.0f, t, 100);
  t = move_stick(s, reports, -0.6f, 0.0f, 0.6f, 0.0f, t - 10, t + 50);
  hold_stick(s, reports, 0.6f, 0.0f, t, 300);
  CHECK(!any_click_or_wheel(reports));
  CHECK(s.nudge == NudgeDirection::NONE);
}

TEST(control_nudge_ignores_a_fast_forward_to_back_reversal) {
  oc::MouseState s;
  oc::mouse_step(s, calibrated_input(0.0f, 0.0f, 0));
  int t = ease_to(s, 0.0f, FORWARD_Y * 0.6f, 0);
  std::vector<oc::MouseReport> reports;
  t = hold_stick(s, reports, 0.0f, FORWARD_Y * 0.6f, t, 100);
  t = move_stick(s, reports, 0.0f, FORWARD_Y * 0.6f, 0.0f, -FORWARD_Y * 0.6f, t - 10, t + 50);
  hold_stick(s, reports, 0.0f, -FORWARD_Y * 0.6f, t, 300);
  CHECK(!any_click_or_wheel(reports));
}

TEST(control_nudge_ignores_the_spring_overshoot_after_a_release) {
  oc::MouseState s;
  oc::mouse_step(s, calibrated_input(0.0f, 0.0f, 0));
  std::vector<oc::MouseReport> reports;
  move_stick(s, reports, 0.0f, 0.0f, 0.9f, 0.0f, 0, 30); // right click
  CHECK(s.nudge == NudgeDirection::RIGHT);
  for (int t = 40; t <= 200; t += 10) {
    oc::mouse_step(s, calibrated_input(0.9f, 0.0f, t));
  }
  // Released, and the spring throws it 0.7 to the other side before it settles.
  reports.clear();
  int t = move_stick(s, reports, 0.9f, 0.0f, -0.7f, 0.0f, 200, 240);
  hold_stick(s, reports, -0.7f, 0.0f, t, 200);
  for (const auto &r : reports) {
    CHECK_EQ(r.wheel, 0);
  }
  CHECK(s.nudge == NudgeDirection::NONE);
}

TEST(control_nudge_from_rest_still_clicks_and_a_diagonal_push_survives_boundary_jitter) {
  {
    oc::MouseState s;
    oc::mouse_step(s, calibrated_input(0.0f, 0.0f, 0));
    oc::mouse_step(s, calibrated_input(0.9f, 0.0f, 30));
    oc::mouse_step(s, calibrated_input(0.9f, 0.0f, 40));
    CHECK(s.nudge == NudgeDirection::RIGHT);
  }
  // Toward (0.55, forward 0.55), wobbling a few degrees across the RIGHT/FORWARD boundary.
  oc::MouseState s;
  oc::mouse_step(s, calibrated_input(0.0f, 0.0f, 0));
  const float xs[] = {0.2f, 0.45f, 0.58f, 0.52f};
  const float ys[] = {0.2f, 0.45f, 0.52f, 0.58f};
  bool clicked = false;
  for (int i = 0; i < 4; ++i) {
    const auto out = oc::mouse_step(s, calibrated_input(xs[i], FORWARD_Y * ys[i], 10 * (i + 1)));
    clicked = clicked || out.mouse.buttons != 0;
  }
  CHECK(clicked);
}

TEST(control_nudge_works_again_once_the_reversal_window_has_passed) {
  oc::MouseState s;
  oc::mouse_step(s, calibrated_input(0.0f, 0.0f, 0));
  int t = ease_to(s, -0.6f, 0.0f, 0);
  std::vector<oc::MouseReport> reports;
  t = move_stick(s, reports, -0.6f, 0.0f, 0.0f, 0.0f, t - 10, t + 50);
  t = hold_stick(s, reports, 0.0f, 0.0f, t, 300); // rest longer than nudge_hold_time
  CHECK(s.nudge == NudgeDirection::NONE);
  oc::mouse_step(s, calibrated_input(0.9f, 0.0f, t));
  const auto out = oc::mouse_step(s, calibrated_input(0.9f, 0.0f, t + 10));
  CHECK(s.nudge == NudgeDirection::RIGHT);
  CHECK_EQ(out.mouse.buttons, 0x02);
}

// ---- nudge calibration end resets the drift compensator ---------------------

TEST(control_cancelled_nudge_calibration_restarts_the_drift_idle_timer) {
  FakePorts ports;
  oc::MouseState s;
  ports.clock = at(0);
  oc::mouse_tick(s, input(0.0f, 0.0f, 0, false, 5.0f, 5.0f), ports); // idle since t = 0
  oc::StepInput in = input(0.0f, 0.0f, 100, false, 5.0f, 5.0f);
  in.nudge_calibration_start = true;
  oc::mouse_tick(s, in, ports);
  CHECK(s.nudge_calibration.running());
  oc::mouse_tick(s, input(0.0f, 0.0f, 1500, false, 5.0f, 5.0f), ports);
  ports.calls.clear();
  // Cancelled more than the drift dwell (2 s) after the first tick.
  in = input(0.0f, 0.0f, 2500, false, 5.0f, 5.0f);
  in.nudge_calibration_cancel = true;
  oc::mouse_tick(s, in, ports);
  CHECK(!s.nudge_calibration.running());
  CHECK_EQ(ports.count("apply_drift"), 0);
  oc::mouse_tick(s, input(0.0f, 0.0f, 2510, false, 5.0f, 5.0f), ports);
  CHECK_EQ(ports.count("apply_drift"), 0);
}

// ---- nudge calibration gate: cancel is part of the state --------------------

TEST(nudge_calibration_gate_cancel_after_finish_does_not_kill_the_next_start) {
  oc::NudgeCalibrationGate gate;
  std::error_code ec;
  CHECK(gate.request_start(ec));
  CHECK(gate.take_start());
  gate.finish();
  // Sequential behaviour only: the race (a finish() between request_cancel()'s
  // load and store in the old gate) cannot be reproduced in a unit test.
  CHECK(!gate.request_cancel()); // too late: nothing to cancel
  CHECK(gate.request_start(ec));
  CHECK(gate.take_start());
  CHECK(!gate.take_cancel());
  CHECK(gate.busy());
}

TEST(nudge_calibration_gate_cancel_while_requested_is_taken_after_the_start) {
  oc::NudgeCalibrationGate gate;
  std::error_code ec;
  CHECK(gate.request_start(ec));
  CHECK(gate.request_cancel());
  CHECK(gate.request_cancel()); // already pending
  CHECK(!gate.take_cancel());   // not started yet
  CHECK(gate.take_start());
  CHECK(gate.take_cancel());
  CHECK(!gate.take_cancel());
  CHECK(gate.busy()); // until finish()
  gate.finish();
  CHECK(!gate.busy());
}

// ---- reversal veto: only samples before the rise, clearly farther out --------

TEST(control_nudge_clicks_a_curved_push_whose_path_leans_sideways_first) {
  oc::MouseState s;
  const float pts[][2] = {{0, 0},
                          {0, 0},
                          {0.15f, 0},
                          {0.1f, FORWARD_Y * 0.4f},
                          {0, FORWARD_Y * 0.7f},
                          {0, FORWARD_Y * 0.9f}};
  int t = 0;
  for (const float *p : pts) {
    oc::mouse_step(s, input(p[0], p[1], t));
    t += 10;
  }
  CHECK(s.nudge == NudgeDirection::FORWARD);
}

TEST(control_nudge_clicks_from_a_resting_offset_at_a_wide_angle_to_it) {
  oc::MouseState s;
  for (int t = 0; t <= 200; t += 10) {
    oc::mouse_step(s, input(0.12f, 0.0f, t));
  }
  oc::mouse_step(s, input(0.12f, FORWARD_Y * 0.4f, 210));
  oc::mouse_step(s, input(0.12f, FORWARD_Y * 0.8f, 220));
  oc::mouse_step(s, input(0.12f, FORWARD_Y * 0.8f, 230));
  CHECK(s.nudge == NudgeDirection::FORWARD);
}

TEST(control_nudge_ignores_a_fast_reversal_that_skips_center) {
  oc::MouseState s;
  oc::mouse_step(s, calibrated_input(0.0f, 0.0f, 0));
  int t = ease_to(s, -0.6f, 0.0f, 0);
  std::vector<oc::MouseReport> reports;
  t = hold_stick(s, reports, -0.6f, 0.0f, t, 100);
  const float xs[] = {-0.1f, 0.4f, 0.7f, 0.7f, 0.7f};
  for (const float x : xs) {
    reports.push_back(oc::mouse_step(s, calibrated_input(x, 0.0f, t)).mouse);
    t += 10;
  }
  CHECK(!any_click_or_wheel(reports));
}

TEST(control_nudge_ignores_a_smooth_swing_through_center_of_any_duration) {
  for (int swing = 60; swing <= 400; swing += 20) {
    oc::MouseState s;
    int t = 0;
    for (; t <= 500; t += 10) {
      oc::mouse_step(s, input(-0.6f * static_cast<float>(t) / 500.0f, 0.0f, t));
    }
    for (int k = 0; k < 20; ++k, t += 10) {
      oc::mouse_step(s, input(-0.6f, 0.0f, t));
    }
    const int t0 = t;
    bool clicked = false;
    for (; t <= t0 + swing + 200; t += 10) {
      const float u = std::fmin(1.0f, static_cast<float>(t - t0) / static_cast<float>(swing));
      const auto out = oc::mouse_step(s, input(-0.6f * std::cos(3.14159265f * u), 0.0f, t));
      clicked = clicked || out.mouse.buttons != 0 || out.mouse.wheel != 0;
    }
    CHECK(!clicked);
  }
}

// ---- double click -----------------------------------------------------------

namespace {

// The polls on which the left button went down.
std::vector<std::size_t> left_presses(const std::vector<oc::MouseReport> &reports) {
  std::vector<std::size_t> out;
  for (std::size_t i = 0; i < reports.size(); ++i) {
    if ((reports[i].buttons & 0x01) != 0 && (i == 0 || (reports[i - 1].buttons & 0x01) == 0)) {
      out.push_back(i);
    }
  }
  return out;
}

// A left click from rest at t = 0: pushed forward over 30 ms and held until
// t = 130, past the nudge time. Returns the next free time.
int first_click(oc::MouseState &s, std::vector<oc::MouseReport> &reports) {
  oc::mouse_step(s, calibrated_input(0.0f, 0.0f, 0));
  move_stick(s, reports, 0.0f, 0.0f, 0.0f, FORWARD_Y * 0.9f, 0, 30);
  return hold_stick(s, reports, 0.0f, FORWARD_Y * 0.9f, 40, 100);
}

} // namespace

TEST(control_double_click_gives_two_presses_and_never_moves_the_cursor) {
  oc::MouseState s;
  std::vector<oc::MouseReport> reports;
  int t = first_click(s, reports);
  // Back toward center, and out again before the stick has come to rest.
  t = move_stick(s, reports, 0.0f, FORWARD_Y * 0.9f, 0.0f, FORWARD_Y * 0.1f, t - 10, t + 30);
  t = move_stick(s, reports, 0.0f, FORWARD_Y * 0.1f, 0.0f, FORWARD_Y * 0.9f, t - 10, t + 20);
  t = hold_stick(s, reports, 0.0f, FORWARD_Y * 0.9f, t, 100);
  t = move_stick(s, reports, 0.0f, FORWARD_Y * 0.9f, 0.0f, 0.0f, t - 10, t + 30);
  hold_stick(s, reports, 0.0f, 0.0f, t, 200);

  const auto presses = left_presses(reports);
  CHECK_EQ(presses.size(), size_t{2});
  if (presses.size() == 2) {
    // Well inside the 500 ms a host allows between the clicks of a double-click.
    CHECK((presses[1] - presses[0]) * 10 <= 300);
  }
  for (const auto &r : reports) {
    CHECK_EQ(r.dx, 0);
    CHECK_EQ(r.dy, 0);
    CHECK_EQ(r.wheel, 0);
    CHECK_EQ(r.buttons & 0x02, 0);
  }
  CHECK(s.nudge == NudgeDirection::NONE);
}

TEST(control_double_click_survives_the_overshoot_between_the_clicks) {
  // The stick springs back through center to 0.25 on the other side, and the
  // second push starts from there. The overshoot is within the reversal
  // look-back of the second push, which must still click (REPEAT_NUDGE_WINDOW).
  oc::MouseState s;
  std::vector<oc::MouseReport> reports;
  int t = first_click(s, reports);
  t = move_stick(s, reports, 0.0f, FORWARD_Y * 0.9f, 0.0f, -FORWARD_Y * 0.25f, t - 10, t + 40);
  t = move_stick(s, reports, 0.0f, -FORWARD_Y * 0.25f, 0.0f, FORWARD_Y * 0.9f, t - 10, t + 40);
  t = hold_stick(s, reports, 0.0f, FORWARD_Y * 0.9f, t, 100);
  t = move_stick(s, reports, 0.0f, FORWARD_Y * 0.9f, 0.0f, 0.0f, t - 10, t + 30);
  hold_stick(s, reports, 0.0f, 0.0f, t, 200);

  const auto presses = left_presses(reports);
  CHECK_EQ(presses.size(), size_t{2});
  for (const auto &r : reports) {
    CHECK_EQ(r.wheel, 0); // the overshoot itself is not a scroll nudge
    CHECK_EQ(r.buttons & 0x02, 0);
  }
  // Known limit: the overshoot crosses center, where the stick reads as at
  // rest, so the cursor is given back and the overshoot moves it a few counts
  // between the two presses (its rise is withheld, then sent when it turns out
  // not to be a nudge). Whether such movement should be sent or dropped is
  // issue #108. This only pins how much it is today.
  if (presses.size() == 2) {
    int net_dy = 0;
    for (std::size_t i = presses[0]; i < presses[1]; ++i) {
      CHECK_EQ(reports[i].dx, 0);
      net_dy += reports[i].dy;
    }
    CHECK(std::abs(net_dy) <= 3);
  }
}

namespace {

// As calibrated_input(), with the low enter threshold a calibration can set
// for someone whose nudges are small.
oc::StepInput low_threshold_input(float x, float y, int ms) {
  oc::StepInput in = calibrated_input(x, y, ms);
  in.settings.nudge_distance_threshold = 0.15f;
  return in;
}

// Feeds forward deflections (negative is back), one per poll from `t`, with
// the low threshold. Returns the next free time.
int play_forward(oc::MouseState &s, std::vector<oc::MouseReport> &reports,
                 std::initializer_list<float> deflections, int t) {
  for (const float f : deflections) {
    reports.push_back(oc::mouse_step(s, low_threshold_input(0.0f, FORWARD_Y * f, t)).mouse);
    t += 10;
  }
  return t;
}

// A left click with the low threshold, released at t = 150 into an overshoot
// of 0.32 on the other side that then comes back to center.
int low_threshold_click_and_overshoot(oc::MouseState &s, std::vector<oc::MouseReport> &reports) {
  oc::mouse_step(s, low_threshold_input(0.0f, 0.0f, 0));
  int t = play_forward(s, reports, {0.3f, 0.6f, 0.9f}, 10);
  for (; t <= 130; t += 10) {
    reports.push_back(oc::mouse_step(s, low_threshold_input(0.0f, FORWARD_Y * 0.9f, t)).mouse);
  }
  return play_forward(s, reports, {0.5f, 0.1f, -0.32f, -0.15f, 0.0f}, t);
}

} // namespace

TEST(control_spring_bounce_after_a_click_is_not_a_second_click_with_a_low_threshold) {
  // The spring's second bounce comes back to the side of the click and rises
  // by more than the enter threshold, but stays smaller than the overshoot
  // before it: not a repeat of the click.
  oc::MouseState s;
  std::vector<oc::MouseReport> reports;
  int t = low_threshold_click_and_overshoot(s, reports);
  t = play_forward(s, reports, {0.12f, 0.2f, 0.17f, 0.05f}, t);
  play_forward(s, reports, {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f}, t);
  CHECK_EQ(left_presses(reports).size(), size_t{1});
  for (const auto &r : reports) {
    CHECK_EQ(r.wheel, 0);
    CHECK_EQ(r.buttons & 0x02, 0);
  }
}

TEST(control_second_push_past_the_overshoot_clicks_with_a_low_threshold) {
  // Same click and overshoot, then a real second push: it crosses the enter
  // threshold while still short of the overshoot, waits, and clicks once past it.
  oc::MouseState s;
  std::vector<oc::MouseReport> reports;
  int t = low_threshold_click_and_overshoot(s, reports);
  t = play_forward(s, reports, {0.2f, 0.5f, 0.8f, 0.9f}, t);
  for (int i = 0; i < 10; ++i, t += 10) {
    reports.push_back(oc::mouse_step(s, low_threshold_input(0.0f, FORWARD_Y * 0.9f, t)).mouse);
  }
  CHECK_EQ(left_presses(reports).size(), size_t{2});
  for (const auto &r : reports) {
    CHECK_EQ(r.wheel, 0);
  }
}

TEST(control_nudge_ignores_a_steady_swing_with_a_low_threshold) {
  // A swing from one side to the other crosses a low enter threshold several
  // times over. Once its first part is refused as a reversal, the rest of the
  // same rise is refused too.
  oc::MouseState s;
  auto in = [](float x, int t) {
    oc::StepInput i = calibrated_input(x, 0.0f, t);
    i.settings.nudge_distance_threshold = 0.25f;
    return i;
  };
  int t = 0;
  for (; t <= 600; t += 10) { // out to the left, slowly
    oc::mouse_step(s, in(-0.9f * static_cast<float>(t) / 600.0f, t));
  }
  for (int k = 0; k < 20; ++k, t += 10) {
    oc::mouse_step(s, in(-0.9f, t));
  }
  bool clicked = false;
  for (int k = 1; k <= 50; ++k, t += 10) { // 0.09 a poll to the right, then held
    const float x = std::fmin(0.9f, -0.9f + 0.09f * static_cast<float>(k));
    const auto out = oc::mouse_step(s, in(x, t));
    clicked = clicked || out.mouse.buttons != 0 || out.mouse.wheel != 0;
  }
  CHECK(!clicked);
}

TEST(control_nudge_clicks_after_a_dip_in_the_same_direction) {
  // Held part way out, eased in and pushed on along the same line: the samples
  // from before the dip are farther out than where the rise starts, but they
  // point the same way (REVERSAL_MIN_ANGLE_COS), so this is not a reversal.
  oc::MouseState s;
  oc::mouse_step(s, calibrated_input(0.0f, 0.0f, 0));
  int t = ease_to(s, 0.3f, FORWARD_Y * 0.3f, 0);
  std::vector<oc::MouseReport> reports;
  t = hold_stick(s, reports, 0.3f, FORWARD_Y * 0.3f, t, 100);
  const float pts[][2] = {{0.1f, 0.1f}, {0.35f, 0.4f}, {0.55f, 0.6f}, {0.55f, 0.6f}};
  for (const float *p : pts) {
    reports.push_back(oc::mouse_step(s, calibrated_input(p[0], FORWARD_Y * p[1], t)).mouse);
    t += 10;
  }
  CHECK_EQ(left_presses(reports).size(), size_t{1});
}

TEST(control_reversal_into_the_last_click_direction_is_refused_after_the_repeat_window) {
  oc::MouseState s;
  std::vector<oc::MouseReport> reports;
  int t = first_click(s, reports);
  t = move_stick(s, reports, 0.0f, FORWARD_Y * 0.9f, 0.0f, 0.0f, t - 10, t + 30);
  const int rest_ms = static_cast<int>(oc::REPEAT_NUDGE_WINDOW.count()) + 100;
  t = hold_stick(s, reports, 0.0f, 0.0f, t, rest_ms);
  CHECK_EQ(left_presses(reports).size(), size_t{1});
  // Moving the cursor down, then a quick change to up: a reversal, not a click.
  reports.clear();
  t = move_stick(s, reports, 0.0f, 0.0f, 0.0f, -FORWARD_Y * 0.6f, t - 10, t + 390);
  t = hold_stick(s, reports, 0.0f, -FORWARD_Y * 0.6f, t, 100);
  t = move_stick(s, reports, 0.0f, -FORWARD_Y * 0.6f, 0.0f, FORWARD_Y * 0.6f, t - 10, t + 50);
  hold_stick(s, reports, 0.0f, FORWARD_Y * 0.6f, t, 300);
  CHECK(!any_click_or_wheel(reports));
}

// ---- left-click drag in the direction of the push ---------------------------

TEST(control_held_left_click_moves_in_the_push_direction_after_the_delay) {
  oc::MouseState s = fresh_mouse();
  enter_nudge(s, 0.0f, FORWARD_Y * 1.0f); // left click down at t = 100, settled at t = 200
  const int delay = static_cast<int>(oc::DRAG_PUSH_DELAY.count());
  int first_move = 0;
  for (int t = 110; t <= 400 + delay; t += 10) {
    const auto out = oc::mouse_step(s, input(0.0f, FORWARD_Y * 1.0f, t));
    CHECK_EQ(out.mouse.buttons, 0x01);
    CHECK_EQ(out.mouse.dx, 0);
    if (first_move == 0 && out.mouse.dy != 0) {
      first_move = t;
    }
    CHECK_EQ(out.mouse.dy, first_move == 0 ? 0 : static_cast<int>(FORWARD_Y * oc::DRAG_PUSH_SPEED));
  }
  // The delay runs from the last poll on which the anchor still followed the stick.
  CHECK_EQ(first_move, 190 + delay);
}

TEST(control_left_click_held_short_of_the_end_of_travel_never_moves_by_itself) {
  // Anchored at 0.9, under DRAG_PUSH_MIN_ANCHOR: there is room to push further
  // out to drag, so however long the hold, a still stick is a still cursor.
  oc::MouseState s = fresh_mouse();
  enter_nudge(s, 0.0f, FORWARD_Y * 0.9f);
  for (int t = 110; t <= 3000; t += 10) {
    const auto out = oc::mouse_step(s, input(0.0f, FORWARD_Y * 0.9f, t));
    CHECK_EQ(out.mouse.buttons, 0x01);
    CHECK_EQ(out.mouse.dx, 0);
    CHECK_EQ(out.mouse.dy, 0);
  }
}

TEST(control_a_click_shorter_than_the_push_delay_never_moves_the_cursor) {
  oc::MouseState s = fresh_mouse();
  enter_nudge(s, 0.0f, FORWARD_Y * 1.0f);
  const int delay = static_cast<int>(oc::DRAG_PUSH_DELAY.count());
  int t = 110;
  for (; t < 190 + delay; t += 10) {
    const auto out = oc::mouse_step(s, input(0.0f, FORWARD_Y * 1.0f, t));
    CHECK_EQ(out.mouse.buttons, 0x01);
    CHECK_EQ(out.mouse.dx, 0);
    CHECK_EQ(out.mouse.dy, 0);
  }
  for (const float m : {0.5f, 0.0f, 0.0f}) {
    const auto out = oc::mouse_step(s, input(0.0f, FORWARD_Y * m, t));
    CHECK_EQ(out.mouse.buttons, 0);
    CHECK_EQ(out.mouse.dx, 0);
    CHECK_EQ(out.mouse.dy, 0);
    t += 10;
  }
}

TEST(control_push_drag_stops_when_steered_or_eased_back_and_waits_again) {
  oc::MouseState s = fresh_mouse();
  enter_nudge(s, 0.0f, FORWARD_Y * 1.0f);
  const int delay = static_cast<int>(oc::DRAG_PUSH_DELAY.count());
  const int push_dy = static_cast<int>(FORWARD_Y * oc::DRAG_PUSH_SPEED);
  int t = 110;
  oc::StepOutput out;
  for (; t <= 300 + delay; t += 10) {
    out = oc::mouse_step(s, input(0.0f, FORWARD_Y * 1.0f, t));
  }
  CHECK_EQ(out.mouse.dy, push_dy);
  // Steered sideways: the drag follows the stick's offset from the anchor.
  out = oc::mouse_step(s, input(0.5f, FORWARD_Y * 1.0f, t));
  CHECK_EQ(out.mouse.buttons, 0x01);
  CHECK(out.mouse.dx > 0);
  CHECK_EQ(out.mouse.dy, 0);
  const int steered_at = t;
  // Back at the anchor: still, until the delay has passed again.
  for (t += 10; t < steered_at + delay; t += 10) {
    out = oc::mouse_step(s, input(0.0f, FORWARD_Y * 1.0f, t));
    CHECK_EQ(out.mouse.dx, 0);
    CHECK_EQ(out.mouse.dy, 0);
  }
  out = oc::mouse_step(s, input(0.0f, FORWARD_Y * 1.0f, t));
  CHECK_EQ(out.mouse.dy, push_dy);
  // Eased back short of the push: the button stays down, the cursor stops,
  // and going back out waits for the delay again.
  out = oc::mouse_step(s, input(0.0f, FORWARD_Y * 0.85f, t + 10));
  CHECK_EQ(out.mouse.buttons, 0x01);
  CHECK_EQ(out.mouse.dy, 0);
  out = oc::mouse_step(s, input(0.0f, FORWARD_Y * 1.0f, t + 20));
  CHECK_EQ(out.mouse.buttons, 0x01);
  CHECK_EQ(out.mouse.dy, 0);
}

TEST(control_push_drag_follows_a_diagonal_push) {
  oc::MouseState s = fresh_mouse();
  enter_nudge(s, 0.6f, FORWARD_Y * 0.8f); // forward of the diagonal: a left click
  CHECK(s.nudge == NudgeDirection::FORWARD);
  const int delay = static_cast<int>(oc::DRAG_PUSH_DELAY.count());
  int sum_dx = 0, sum_dy = 0;
  for (int t = 110; t < 190 + delay + 200; t += 10) {
    const auto out = oc::mouse_step(s, input(0.6f, FORWARD_Y * 0.8f, t));
    sum_dx += out.mouse.dx;
    sum_dy += out.mouse.dy;
  }
  // 20 reports at DRAG_PUSH_SPEED along (0.6, 0.8): fractions of a count carry over.
  const float n = 20.0f * oc::DRAG_PUSH_SPEED;
  CHECK(std::abs(sum_dx - static_cast<int>(std::lround(0.6f * n))) <= 1);
  CHECK(std::abs(sum_dy - static_cast<int>(std::lround(FORWARD_Y * 0.8f * n))) <= 1);
}
