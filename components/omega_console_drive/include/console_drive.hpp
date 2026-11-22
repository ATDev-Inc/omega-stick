#pragma once

// File logic for the console drive (D27): keep one file on the stick's USB
// drive byte-identical to the console page embedded in the firmware.
//
// This is plain stdio with no ESP dependency, so it is host-tested against a
// temporary directory. The ESP-specific part (finding the partition, mounting
// FAT, the volume label, unmounting) is a thin adapter in main.cpp.
//
// The sync runs at boot, before USB starts. It compares in chunks and writes
// only when the file is missing or differs, so a normal boot costs reads and
// no flash wear. Every failure is reported through the error_code out-parameter
// and never throws: the caller then starts USB without the drive.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <span>
#include <system_error>
#include <vector>

namespace espp::console_drive {

/// Bytes compared per read. One flash sector on the drive (4096-byte
/// wear-levelling sectors), so a compare never reads a sector twice.
inline constexpr std::size_t CHUNK_SIZE = 4096;

enum class FileState : std::uint8_t {
  Identical, ///< The file exists and holds exactly the expected bytes.
  Different, ///< The file exists but its content differs (any byte, or its length).
  Missing,   ///< There is no file at the path.
};

/// Compare the file at `path` with `expected`, reading in CHUNK_SIZE pieces.
/// Returns Missing when there is no such file; any other open or read failure
/// sets `ec` (and the return value is then Different, so a caller that ignores
/// `ec` rewrites rather than trusts).
inline FileState compare_file(const std::filesystem::path &path,
                              std::span<const std::uint8_t> expected, std::error_code &ec) {
  ec.clear();
  std::error_code exists_ec;
  const bool exists = std::filesystem::exists(path, exists_ec);
  if (!exists_ec && !exists) {
    return FileState::Missing;
  }
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    ec = std::make_error_code(std::errc::io_error);
    return FileState::Different;
  }
  std::vector<char> buf(CHUNK_SIZE);
  std::size_t offset = 0;
  while (offset < expected.size()) {
    const std::size_t want = std::min(CHUNK_SIZE, expected.size() - offset);
    in.read(buf.data(), static_cast<std::streamsize>(want));
    if (static_cast<std::size_t>(in.gcount()) != want) {
      if (in.bad()) {
        ec = std::make_error_code(std::errc::io_error);
      }
      return FileState::Different; // shorter than expected, or unreadable
    }
    if (std::memcmp(buf.data(), expected.data() + offset, want) != 0) {
      return FileState::Different;
    }
    offset += want;
  }
  // The expected bytes all matched: the file must end here.
  in.read(buf.data(), 1);
  if (in.gcount() != 0) {
    return FileState::Different; // longer than expected
  }
  if (in.bad()) {
    ec = std::make_error_code(std::errc::io_error);
    return FileState::Different;
  }
  return FileState::Identical;
}

/// Replace the file at `path` with `content`. Writes in CHUNK_SIZE pieces and
/// flushes and closes before returning. Not atomic: a power cut mid-write
/// leaves a partial file, which the next boot's sync repairs.
inline bool write_file(const std::filesystem::path &path, std::span<const std::uint8_t> content,
                       std::error_code &ec) {
  ec.clear();
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out) {
    ec = std::make_error_code(std::errc::io_error);
    return false;
  }
  std::size_t offset = 0;
  while (offset < content.size()) {
    const std::size_t n = std::min(CHUNK_SIZE, content.size() - offset);
    out.write(reinterpret_cast<const char *>(content.data() + offset),
              static_cast<std::streamsize>(n));
    if (!out) {
      ec = std::make_error_code(std::errc::no_space_on_device);
      return false;
    }
    offset += n;
  }
  // close() flushes and can report a deferred write error, so check it.
  out.close();
  if (out.fail()) {
    ec = std::make_error_code(std::errc::io_error);
    return false;
  }
  return true;
}

/// Make the file at `path` byte-identical to `content`: compare, rewrite only
/// when it is missing or differs, then compare again. Returns true when the
/// file verifiably matches on return; `rewritten` says whether a write was
/// needed. On failure `ec` says why and the file's content is unspecified.
inline bool sync_file(const std::filesystem::path &path, std::span<const std::uint8_t> content,
                      bool &rewritten, std::error_code &ec) {
  rewritten = false;
  ec.clear();
  std::error_code compare_ec;
  if (compare_file(path, content, compare_ec) == FileState::Identical) {
    return true;
  }
  // A failed first compare is not fatal: rewriting is the repair for it.
  rewritten = true;
  if (!write_file(path, content, ec)) {
    return false;
  }
  if (compare_file(path, content, ec) != FileState::Identical) {
    if (!ec) {
      ec = std::make_error_code(std::errc::io_error); // wrote it, but it does not read back
    }
    return false;
  }
  return true;
}

} // namespace espp::console_drive
