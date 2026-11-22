// Console drive file sync (D27): keep one file byte-identical to the embedded
// console page. Runs against a temporary directory, no ESP and no USB.

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "console_drive.hpp"
#include "test_harness.hpp"
#include "test_support.hpp"

using espp::console_drive::compare_file;
using espp::console_drive::FileState;
using espp::console_drive::sync_file;
using support::TempDir;

namespace {

// Longer than one compare chunk and not a multiple of it, so the chunk loop,
// its remainder and the end-of-file check are all exercised.
std::vector<std::uint8_t> sample_page() {
  std::vector<std::uint8_t> page(espp::console_drive::CHUNK_SIZE * 2 + 123);
  for (std::size_t i = 0; i < page.size(); ++i) {
    page[i] = static_cast<std::uint8_t>((i * 31 + 7) & 0xFF);
  }
  return page;
}

void write_raw(const std::filesystem::path &path, const std::vector<std::uint8_t> &bytes) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out.write(reinterpret_cast<const char *>(bytes.data()),
            static_cast<std::streamsize>(bytes.size()));
}

std::vector<std::uint8_t> read_raw(const std::filesystem::path &path) {
  std::ifstream in(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

} // namespace

TEST(console_drive_missing_file_is_written) {
  TempDir dir("console_drive_missing");
  const auto path = dir.file("omega_stick_console.html");
  const auto page = sample_page();
  std::error_code ec;
  CHECK(compare_file(path, page, ec) == FileState::Missing);
  CHECK(!ec);
  bool rewritten = false;
  CHECK(sync_file(path, page, rewritten, ec));
  CHECK(!ec);
  CHECK(rewritten);
  CHECK(read_raw(path) == page);
}

TEST(console_drive_identical_file_is_left_alone) {
  TempDir dir("console_drive_identical");
  const auto path = dir.file("omega_stick_console.html");
  const auto page = sample_page();
  write_raw(path, page);
  const auto before = std::filesystem::last_write_time(path);
  std::error_code ec;
  CHECK(compare_file(path, page, ec) == FileState::Identical);
  bool rewritten = true;
  CHECK(sync_file(path, page, rewritten, ec));
  CHECK(!ec);
  CHECK(!rewritten);
  CHECK(std::filesystem::last_write_time(path) == before);
}

TEST(console_drive_different_content_is_rewritten) {
  TempDir dir("console_drive_different");
  const auto path = dir.file("omega_stick_console.html");
  const auto page = sample_page();
  write_raw(path, {'o', 'l', 'd'});
  std::error_code ec;
  CHECK(compare_file(path, page, ec) == FileState::Different);
  bool rewritten = false;
  CHECK(sync_file(path, page, rewritten, ec));
  CHECK(rewritten);
  CHECK(read_raw(path) == page);
}

TEST(console_drive_same_size_different_bytes_is_rewritten) {
  TempDir dir("console_drive_same_size");
  const auto path = dir.file("omega_stick_console.html");
  const auto page = sample_page();
  // One byte wrong in the last chunk, one in the first: both must be caught.
  for (const std::size_t flip : {page.size() - 1, std::size_t{0}}) {
    auto stale = page;
    stale[flip] = static_cast<std::uint8_t>(stale[flip] ^ 0x01);
    write_raw(path, stale);
    std::error_code ec;
    CHECK(compare_file(path, page, ec) == FileState::Different);
    bool rewritten = false;
    CHECK(sync_file(path, page, rewritten, ec));
    CHECK(rewritten);
    CHECK(read_raw(path) == page);
  }
}

TEST(console_drive_longer_and_shorter_files_are_rewritten) {
  TempDir dir("console_drive_length");
  const auto path = dir.file("omega_stick_console.html");
  const auto page = sample_page();
  auto longer = page;
  longer.push_back(0);
  auto shorter = page;
  shorter.pop_back();
  for (const auto &stale : {longer, shorter}) {
    write_raw(path, stale);
    std::error_code ec;
    CHECK(compare_file(path, page, ec) == FileState::Different);
    bool rewritten = false;
    CHECK(sync_file(path, page, rewritten, ec));
    CHECK(rewritten);
    CHECK(read_raw(path) == page);
  }
}

TEST(console_drive_unwritable_path_fails_with_an_error) {
  TempDir dir("console_drive_unwritable");
  // The parent directory does not exist, so the file can be neither read nor created.
  const auto path = dir.file("no_such_dir/omega_stick_console.html");
  const auto page = sample_page();
  std::error_code ec;
  bool rewritten = false;
  CHECK(!sync_file(path, page, rewritten, ec));
  CHECK(static_cast<bool>(ec));
  CHECK(rewritten);
}

TEST(console_drive_empty_content_round_trips) {
  TempDir dir("console_drive_empty");
  const auto path = dir.file("omega_stick_console.html");
  write_raw(path, {'x'});
  std::error_code ec;
  bool rewritten = false;
  CHECK(sync_file(path, {}, rewritten, ec));
  CHECK(rewritten);
  CHECK(read_raw(path).empty());
}
