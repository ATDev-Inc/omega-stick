// XacInputReport: the bytes get_report() hands to write_hid_report() must be
// laid out in the order the report descriptor declares them.
//
// Built against the real espp hid-rp headers at the version pinned in
// dependencies.lock, never managed_components/, so a local patch there cannot
// make these pass.

#include <cstdint>
#include <cstring>
#include <new>
#include <vector>

#include "test_harness.hpp"
#include "xac.hpp"

using Report = espp::XacGamepadInputReport;

namespace {

// Descriptor order (hid-rp-gamepad.hpp get_descriptor): X, Y, Z, RZ, brake,
// accelerator, hat (low nibble), 12 buttons (2 bytes), consumer record (bit 0).
constexpr std::size_t X = 0, Y = 1, Z = 2, RZ = 3, BRAKE = 4, ACCEL = 5, HAT = 6, BUTTONS_LO = 7,
                      BUTTONS_HI = 8, CONSUMER = 9;

} // namespace

TEST(xac_report_size_matches_descriptor) {
  Report r;
  CHECK_EQ(Report::num_data_bytes, std::size_t{10});
  CHECK_EQ(r.get_report().size(), Report::num_data_bytes);
}

// espp hid-rp's GamepadInputReport::get_report() skips a fixed 2 bytes: the report
// ID plus alignment padding for the default uint16_t sticks. With uint8_t sticks
// there is no padding, so X would be dropped and every field shift down one.
// XacGamepadInputReport overrides get_report() to skip only the report ID; these
// tests guard that override.
TEST(xac_report_bytes_follow_descriptor_order) {
  Report r;
  r.set_joystick(std::uint8_t{0xA1}, std::uint8_t{0xA2});
  r.set_joystick_axis(2, std::uint8_t{0xA3});
  r.set_joystick_axis(3, std::uint8_t{0xA4});
  r.set_trigger_axis(0, std::uint8_t{0xB1});
  r.set_trigger_axis(1, std::uint8_t{0xB2});
  r.set_hat(Report::Hat::UP_RIGHT);
  r.set_button(1, true);
  r.set_button(12, true);
  r.set_consumer_record(true);

  const auto bytes = r.get_report();
  CHECK_EQ(bytes.size(), Report::num_data_bytes);
  CHECK_EQ(int(bytes[X]), 0xA1);
  CHECK_EQ(int(bytes[Y]), 0xA2);
  CHECK_EQ(int(bytes[Z]), 0xA3);
  CHECK_EQ(int(bytes[RZ]), 0xA4);
  CHECK_EQ(int(bytes[BRAKE]), 0xB1);
  CHECK_EQ(int(bytes[ACCEL]), 0xB2);
  CHECK_EQ(int(bytes[HAT] & 0x0f), int(Report::Hat::UP_RIGHT));
  CHECK_EQ(int(bytes[BUTTONS_LO]), 0x01);
  CHECK_EQ(int(bytes[BUTTONS_HI]), 0x08);
  CHECK_EQ(int(bytes[CONSUMER] & 0x01), 1);
}

// With the offset bug, a centered stick reported RZ = 0, pinning the unused right
// stick to one edge (the 'drifts up' seen on the XAC).
TEST(xac_centered_report_is_neutral) {
  Report r;
  r.set_joystick(0.0f, 0.0f);

  const auto bytes = r.get_report();
  CHECK_EQ(bytes.size(), Report::num_data_bytes);
  const int center = Report::joystick_center;
  CHECK_EQ(int(bytes[X]), center);
  CHECK_EQ(int(bytes[Y]), center);
  CHECK_EQ(int(bytes[Z]), center);
  CHECK_EQ(int(bytes[RZ]), center);
  CHECK_EQ(int(bytes[BRAKE]), 0);
  CHECK_EQ(int(bytes[ACCEL]), 0);
  // No D-pad direction: HAT_NULL (0), outside the hat's 1..8 logical range.
  CHECK_EQ(int(bytes[HAT]), int(Report::HAT_NULL));
  CHECK_EQ(int(bytes[BUTTONS_LO]), 0);
  CHECK_EQ(int(bytes[BUTTONS_HI] & 0x0f), 0);
}

// With the offset bug, stick X never reached the host and stick Y landed on the X
// axis (the 'only moves in X' seen on the XAC).
TEST(xac_stick_x_moves_report_x) {
  Report centered;
  centered.set_joystick(0.0f, 0.0f);
  Report right;
  right.set_joystick(1.0f, 0.0f);
  Report up;
  up.set_joystick(0.0f, -1.0f);

  const auto c = centered.get_report();
  const auto rx = right.get_report();
  const auto uy = up.get_report();
  // hid-rp maps [-1, 1] to center +/- range, so full right is center + range (254
  // for 8-bit axes), one short of joystick_max.
  CHECK_EQ(int(rx[X]), int(Report::joystick_center + Report::joystick_range));
  CHECK_EQ(int(rx[Y]), int(c[Y]));
  CHECK_EQ(int(uy[Y]), int(Report::joystick_min));
  CHECK_EQ(int(uy[X]), int(c[X]));
}

TEST(xac_stick_leaves_z_and_rz_centered) {
  Report r;
  r.set_joystick(1.0f, -1.0f);
  r.set_joystick(-0.5f, 0.75f);

  const auto bytes = r.get_report();
  const int center = Report::joystick_center;
  CHECK(int(bytes[X]) != center);
  CHECK(int(bytes[Y]) != center);
  CHECK_EQ(int(bytes[Z]), center);
  CHECK_EQ(int(bytes[RZ]), center);

  // The raw 8-bit setters write X/Y too.
  Report raw;
  raw.set_x(std::uint8_t{0x20});
  raw.set_y(std::uint8_t{0xE0});
  const auto rb = raw.get_report();
  CHECK_EQ(int(rb[X]), 0x20);
  CHECK_EQ(int(rb[Y]), 0xE0);
  CHECK_EQ(int(rb[Z]), center);
  CHECK_EQ(int(rb[RZ]), center);
}

// send_xac() builds a fresh report on the stack every tick. Every byte it sends
// must come from reset(), not from whatever that stack slot held before:
// garbage in the button or padding bits reads as presses that come and go.
TEST(xac_report_does_not_leak_stale_memory) {
  alignas(Report) unsigned char storage[sizeof(Report)];
  std::memset(storage, 0xFF, sizeof(storage));
  auto *r = new (storage) Report;
  r->reset();
  r->set_joystick(0.0f, 0.0f);

  const auto bytes = r->get_report();
  CHECK_EQ(int(bytes[HAT]), int(Report::HAT_NULL));
  CHECK_EQ(int(bytes[BUTTONS_LO]), 0);
  CHECK_EQ(int(bytes[BUTTONS_HI]), 0);
  CHECK_EQ(int(bytes[CONSUMER]), 0);
  r->~Report();
}

// hid-rp writes 0x0f for "no direction"; on an XAC that showed up as four held
// buttons, so every way of centering the hat sends HAT_NULL instead.
TEST(xac_centered_hat_sends_hat_null) {
  CHECK_EQ(int(Report::HAT_NULL), 0);

  Report r;
  r.set_hat(Report::Hat::UP);
  CHECK_EQ(int(r.get_report()[HAT]), int(Report::Hat::UP));
  r.set_hat(Report::Hat::CENTERED);
  CHECK_EQ(int(r.get_report()[HAT]), int(Report::HAT_NULL));

  r.set_hat(false, true, false, false);
  CHECK_EQ(int(r.get_report()[HAT]), int(Report::Hat::DOWN));
  r.set_hat(false, false, false, false);
  CHECK_EQ(int(r.get_report()[HAT]), int(Report::HAT_NULL));
}
