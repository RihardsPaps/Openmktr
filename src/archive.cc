// Copyright 2026 Openmktr contributors
// SPDX-License-Identifier: MPL-2.0
#include "archive.h"

#include <fcntl.h>
#include <fnmatch.h>
#include <limits.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <charconv>

#include "strutil.h"

namespace {
bool ReadAt(int fd, off_t offset, char* buffer, size_t bytes) {
  while (bytes) {
    ssize_t n = pread(fd, buffer, bytes, offset);
    if (n < 0 && errno == EINTR)
      continue;
    if (n <= 0)
      return false;
    bytes -= n;
    buffer += n;
    offset += n;
  }
  return true;
}

bool Decimal(std::string_view field, int64_t* value) {
  field = TrimSpace(field);
  const char* end = field.data() + field.size();
  auto result = std::from_chars(field.data(), end, *value);
  return result.ec == std::errc{} && result.ptr == end;
}

bool SameArchive(const struct stat& a, const struct stat& b) {
  return a.st_dev == b.st_dev && a.st_ino == b.st_ino &&
         a.st_size == b.st_size &&
         FileStamp::FromStat(a) == FileStamp::FromStat(b) &&
         a.st_ctim.tv_sec == b.st_ctim.tv_sec &&
         a.st_ctim.tv_nsec == b.st_ctim.tv_nsec;
}
}  // namespace

bool ArchiveIndex::Read(int fd, off_t size) {
  char magic[8];
  if (!ReadAt(fd, 0, magic, sizeof(magic)) ||
      std::string_view(magic, 8) != "!<arch>\n")
    return false;
  off_t names = 0, names_size = 0;
  for (off_t offset = 8; offset < size;) {
    // The portable ar header uses padded ASCII fields. Validate sizes
    // against the open file before doing arithmetic or following offsets.
    char bytes[60];
    if (size - offset < 60 || !ReadAt(fd, offset, bytes, 60))
      return false;
    std::string_view header(bytes, 60);
    int64_t length;
    const off_t payload = offset + 60;
    if (header.substr(58) != "`\n" ||
        !Decimal(header.substr(48, 10), &length) || length < 0 ||
        length > size - payload)
      return false;
    auto name = TrimRightSpace(header.substr(0, 16));
    const off_t date = offset + 16;
    offset = payload + length;
    if (offset < size && (length & 1))
      ++offset;
    if (name == "//") {
      names = payload;
      names_size = length;
      continue;
    }
    if (name == "/" || name == "/SYM64/")
      continue;
    char extended[PATH_MAX];
    int64_t n;
    if (HasPrefix(name, "#1/")) {
      // BSD stores the name (including optional NUL padding) inline.
      if (!Decimal(name.substr(3), &n) || n <= 0 || n > length ||
          n > PATH_MAX || !ReadAt(fd, payload, extended, n))
        return false;
      name = std::string_view(extended, n);
      name = name.substr(0, name.find('\0'));
    } else if (HasPrefix(name, "/")) {
      // System V uses a byte offset into the archive's // string table.
      if (!Decimal(name.substr(1), &n) || n < 0 || n >= names_size)
        return false;
      const auto count = std::min<off_t>(PATH_MAX, names_size - n);
      if (!ReadAt(fd, names + n, extended, count))
        return false;
      name = std::string_view(extended, count);
      const auto end = name.find('\n');
      if (end == name.npos)
        return false;
      name = name.substr(0, end);
    }
    if (!name.empty() && name.back() == '/')
      name.remove_suffix(1);
    if (name.empty() || name.find('\0') != name.npos)
      return false;
    if (HasPrefix(name, "__.SYMDEF"))
      continue;
    int64_t seconds;
    if (!Decimal(header.substr(16, 12), &seconds))
      return false;
    entries_.try_emplace(std::string(name),
                         Entry{FileStamp::At(seconds, 0), date});
  }
  return true;
}

bool ArchiveIndex::Load(const std::string& path) {
  struct stat st;
  if (stat(path.c_str(), &st) || !S_ISREG(st.st_mode))
    return false;
  if (valid_ && SameArchive(st, metadata_))
    return true;
  valid_ = false;
  entries_.clear();
  int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
  if (fd < 0)
    return false;
  valid_ = !fstat(fd, &metadata_) && S_ISREG(metadata_.st_mode) &&
           Read(fd, metadata_.st_size) && !fstat(fd, &st) &&
           SameArchive(st, metadata_);
  close(fd);
  return valid_;
}

FileStamp ArchiveIndex::Timestamp(ArchiveMember name) {
  if (Load(std::string(name.archive))) {
    auto it = entries_.find(Basename(name.member));
    if (it != entries_.end())
      return it->second.stamp;
  }
  return FileStamp::Missing();
}

std::vector<std::string> ArchiveIndex::Glob(ArchiveMember pattern) {
  std::vector<std::string> matches;
  std::string path(pattern.archive), glob(pattern.member);
  if (Load(path)) {
    for (const auto& entry : entries_)
      if (!fnmatch(glob.c_str(), entry.first.c_str(),
                   FNM_PATHNAME | FNM_PERIOD))
        matches.push_back(path + "(" + entry.first + ")");
  }
  return matches;
}

bool ArchiveIndex::Touch(ArchiveMember name) {
  std::string path(name.archive);
  if (!Load(path))
    return false;
  auto entry = entries_.find(Basename(name.member));
  if (entry == entries_.end())
    return false;
  std::string date = std::to_string(time(nullptr));
  if (date.size() > 12)
    return false;
  date.resize(12, ' ');
  int fd = open(path.c_str(), O_WRONLY | O_CLOEXEC | O_NONBLOCK);
  if (fd < 0)
    return false;
  struct stat st;
  bool ok = !fstat(fd, &st) && SameArchive(st, metadata_) &&
            pwrite(fd, date.data(), 12, entry->second.date_offset) == 12;
  valid_ = false;
  return !close(fd) && ok;
}
