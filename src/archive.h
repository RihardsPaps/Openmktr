// Copyright 2026 Openmktr contributors
// SPDX-License-Identifier: MPL-2.0
#ifndef ARCHIVE_H_
#define ARCHIVE_H_

#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "freshness.h"

struct ArchiveMember {
  std::string_view archive;
  std::string_view member;

  explicit operator bool() const { return !archive.empty(); }
  static ArchiveMember Parse(std::string_view path) {
    if (path.empty() || path.back() != ')')
      return {};
    const auto pos = path.find('(');
    if (!pos || pos == path.npos || pos + 2 >= path.size())
      return {};
    return {path.substr(0, pos), path.substr(pos + 1, path.size() - pos - 2)};
  }
};

// Keep one archive index for adjacent member queries. Revalidate the file
// between queries, since a recipe can replace it or update it in place.
class ArchiveIndex {
 public:
  FileStamp Timestamp(ArchiveMember name);
  std::vector<std::string> Glob(ArchiveMember pattern);
  bool Touch(ArchiveMember name);

 private:
  struct Entry {
    FileStamp stamp;
    off_t date_offset;
  };
  bool Load(const std::string& path);
  bool Read(int fd, off_t size);
  std::map<std::string, Entry, std::less<>> entries_;
  struct stat metadata_{};
  bool valid_ = false;
};

#endif
