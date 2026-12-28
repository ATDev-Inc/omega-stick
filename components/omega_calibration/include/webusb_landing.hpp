#pragma once

#include <string_view>

namespace espp {

/// WebUSB landing pages: the page Chrome offers to open when the stick is
/// plugged in. No scheme: https comes from the descriptor's url_scheme (1).
///
/// A release build opens the console of the latest release. A development
/// build (its version carries build metadata, `X.Y.Z+<sha>` with an optional
/// `.dirty`, see docs/firmware-updates.md, "Firmware versioning") opens the
/// development console built from the newest main, which is more likely to
/// match it than the released one (issue #144).
inline constexpr std::string_view OMEGA_WEBUSB_LANDING_PAGE_RELEASE =
    "atdev-inc.github.io/omega-stick/console/";
inline constexpr std::string_view OMEGA_WEBUSB_LANDING_PAGE_DEVELOPMENT =
    "atdev-inc.github.io/omega-stick/next/";

/// The landing page for a firmware version string (the app description's
/// version). Anything with a '+' is a development build; everything else,
/// including an empty or unexpected string, gets the release console.
inline constexpr std::string_view webusb_landing_page(std::string_view version) {
  return version.find('+') != std::string_view::npos ? OMEGA_WEBUSB_LANDING_PAGE_DEVELOPMENT
                                                     : OMEGA_WEBUSB_LANDING_PAGE_RELEASE;
}

} // namespace espp
