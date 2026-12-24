#pragma once

// The simulated sensor: a field model (stick position -> mT at the TMAG5273) and a
// fake I2C bus that presents it through the chip's register map, so the real
// espp::TMAG5273 driver reads it exactly as it reads the part.
//
// Axes: the stick is x right, y up, both -1..1. The firmware's own mapping makes a
// NEGATIVE joystick y mean "forward"/"up" (negative mouse dy), so the model puts
// physical up on the negative field-y direction: pushing the stick up moves the
// cursor up.

#include <array>
#include <cmath>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

#include "tmag5273.hpp"

namespace sim {

enum class Fault { Ok, NoResponse, StuckCounter, WeakMagnet };

const char *fault_name(Fault f);
std::optional<Fault> parse_fault(const std::string &name);

struct StickPos {
  double x{0}, y{0};
};

struct Field {
  double bx{0}, by{0}, bz{0}; ///< mT
};

class SensorModel {
public:
  /// Field produced by a full-deflection stick, in mT.
  static constexpr double kMagnetMT = 40.0;
  /// Resting field offsets (the "true center"), in mT.
  static constexpr double kCenterXmT = 2.4;
  static constexpr double kCenterYmT = -1.9;
  /// Field along Z (the magnet sits over the sensor), in mT. A field value, not
  /// the sensor's range: the fake part is a TMAG5273x2 on HIGH (+-266 mT, see
  /// kLsbMT in sensor.cpp), and every field here stays well inside it. It scales
  /// with the magnet's strength like the rest of its field. With kMagnetMT it
  /// puts a full deflection at about 27 degrees of field tilt, the unit the
  /// firmware works in.
  static constexpr double kZmT = 80.0;
  static constexpr double kGainX = 1.0;
  static constexpr double kGainY = 0.92;
  static constexpr double kWeakFactor = 0.15;

  void set_fault(Fault f);
  Fault fault() const;
  /// Center drift in stick units per minute, from time t_ns on.
  void set_drift(double rate_per_min, int64_t t_ns);
  void set_noise(double sigma);
  double noise() const;

  /// The field for a stick position at time t_ns (one new conversion).
  Field field(const StickPos &pos, int64_t t_ns);

  /// The resting field at time t_ns (includes drift), in mT.
  std::pair<double, double> true_center_mT(int64_t t_ns) const;
  /// mT per unit of stick travel on each axis.
  static double mT_per_unit_x() { return kMagnetMT * kGainX; }
  static double mT_per_unit_y() { return kMagnetMT * kGainY; }

  /// The resting position as the firmware sees it, in degrees of field tilt
  /// (OmegaCalibration::tilt_angles()): what the calibration should find.
  std::pair<double, double> true_center_deg(int64_t t_ns) const;
  /// Degrees of field tilt at full deflection on each axis, from a centered
  /// field: the scale for comparing a calibrated center against the true one.
  static double deg_per_unit_x() { return deg(std::atan2(mT_per_unit_x(), kZmT)); }
  static double deg_per_unit_y() { return deg(std::atan2(mT_per_unit_y(), kZmT)); }
  static double deg(double rad) { return rad * 57.29577951308232; }

private:
  double drift_units_locked(int64_t t_ns) const;
  double uniform_locked(); ///< [0, 1)
  double gaussian_locked();

  mutable std::mutex mu_;
  Fault fault_{Fault::Ok};
  double drift_rate_{0};
  double drift_base_{0};
  int64_t drift_t0_{0};
  double sigma_{0.002};
  uint64_t rng_{0x9E3779B97F4A7C15ull};
};

/// A TMAG5273 on a fake I2C bus. Not movable: the callbacks capture `this`.
class FakeTmagBus {
public:
  using Provider = std::function<std::pair<StickPos, int64_t>()>; ///< stick position, time (ns)

  using FieldHook = std::function<void(const Field &)>;
  /// `on_field` (optional) is told each new field as the conversion happens.
  FakeTmagBus(SensorModel &model, Provider provider, FieldHook on_field = nullptr);
  FakeTmagBus(const FakeTmagBus &) = delete;
  FakeTmagBus &operator=(const FakeTmagBus &) = delete;

  /// Driver configuration wired to this bus, the same as main.cpp's.
  espp::TMAG5273::Config config(uint8_t address);

  /// The last field a read produced (for telemetry), in mT.
  Field last_field() const;

private:
  bool read(uint8_t reg, uint8_t *data, size_t len);
  void convert();

  SensorModel &model_;
  Provider provider_;
  FieldHook on_field_;
  std::array<uint8_t, 256> regs_{};
  uint8_t counter_{0};
  mutable std::mutex mu_;
  Field last_{};
};

} // namespace sim
