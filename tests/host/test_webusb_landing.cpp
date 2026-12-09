// webusb_landing_page: release builds open the released console, development
// builds the console from main (issue #144).

#include <string>
#include <string_view>

#include "test_harness.hpp"
#include "webusb_landing.hpp"

using espp::webusb_landing_page;

namespace {
const std::string RELEASE{espp::OMEGA_WEBUSB_LANDING_PAGE_RELEASE};
const std::string DEVELOPMENT{espp::OMEGA_WEBUSB_LANDING_PAGE_DEVELOPMENT};
} // namespace

TEST(webusb_landing_release_builds_open_the_released_console) {
  CHECK_EQ(std::string(webusb_landing_page("0.2.0")), RELEASE);
  CHECK_EQ(std::string(webusb_landing_page("1.10.3")), RELEASE);
  CHECK_EQ(RELEASE, std::string("atdev-inc.github.io/omega-stick/console/"));
}

TEST(webusb_landing_development_builds_open_the_development_console) {
  CHECK_EQ(std::string(webusb_landing_page("0.2.0+c846376")), DEVELOPMENT);
  CHECK_EQ(std::string(webusb_landing_page("0.2.0+c846376.dirty")), DEVELOPMENT);
  CHECK_EQ(std::string(webusb_landing_page("0.2.0+sim")), DEVELOPMENT);
  CHECK_EQ(DEVELOPMENT, std::string("atdev-inc.github.io/omega-stick/next/"));
}

TEST(webusb_landing_unexpected_versions_open_the_released_console) {
  CHECK_EQ(std::string(webusb_landing_page("")), RELEASE);
  CHECK_EQ(std::string(webusb_landing_page("unknown")), RELEASE);
}

TEST(webusb_landing_pages_have_no_scheme_and_fit_the_descriptor) {
  // url_scheme supplies https; the BOS URL descriptor holds at most 252 bytes.
  for (const std::string &url : {RELEASE, DEVELOPMENT}) {
    CHECK(url.find("://") == std::string::npos);
    CHECK(url.size() <= 0xFF - 3);
  }
}
