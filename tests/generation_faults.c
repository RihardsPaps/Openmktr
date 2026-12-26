// Copyright 2026 Openmktr contributors
// SPDX-License-Identifier: MPL-2.0
// Linux-only test interposition. Never linked into the project executable.
#define _POSIX_C_SOURCE 200809L
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int Fail(const char* phase) {
  const char* requested = getenv("OMKTR_TEST_GENERATION_FAULT");
  if (!requested || strcmp(requested, phase))
    return 0;
  const char* marker = getenv("OMKTR_TEST_FAULT_MARKER");
  if (marker) {
    int fd = open(marker, O_WRONLY | O_CREAT | O_APPEND, 0600);
    if (fd >= 0) {
      write(fd, phase, strlen(phase));
      close(fd);
    }
  }
  errno = EIO;
  return 1;
}

int rename(const char* from, const char* to) {
  const char* name = strrchr(to, '/');
  if (name && strstr(to, ".omktr-generations/")) {
    if ((!strcmp(name, "/manifest") && Fail("manifest-rename")) ||
        (!strcmp(name, "/.omktr-shard-manifest") &&
         Fail("emission-manifest-rename")))
      return -1;
    if (!strcmp(name, "/current") && Fail("current-rename"))
      return -1;
  }
  int (*real_rename)(const char*, const char*) = dlsym(RTLD_NEXT, "rename");
  const int result = real_rename(from, to);
  if (result == 0 && name && !strcmp(name, "/current") &&
      strstr(to, ".omktr-generations/") && Fail("post-current-rename"))
    _exit(91);
  return result;
}

int link(const char* from, const char* to) {
  if (strstr(to, ".omktr-generations/") && strstr(to, "/.omktr-emission-") &&
      Fail("emission-link"))
    return -1;
  const char* source = getenv("OMKTR_TEST_EMISSION_SOURCE");
  const char* replacement = getenv("OMKTR_TEST_EMISSION_REPLACEMENT");
  if (source && replacement && !strcmp(source, from) &&
      Fail("emission-replace-after-read") && rename(replacement, from) != 0)
    _exit(92);
  int (*real_link)(const char*, const char*) = dlsym(RTLD_NEXT, "link");
  return real_link(from, to);
}

static int DescriptorNames(int fd, const char* source) {
  char proc[64], path[PATH_MAX];
  snprintf(proc, sizeof(proc), "/proc/self/fd/%d", fd);
  const ssize_t length = readlink(proc, path, sizeof(path));
  return length > 0 && (size_t)length == strlen(source) &&
         !memcmp(path, source, length);
}

ssize_t read(int fd, void* buffer, size_t size) {
  ssize_t (*real_read)(int, void*, size_t) = dlsym(RTLD_NEXT, "read");
  const ssize_t result = real_read(fd, buffer, size);
  const char* source = getenv("OMKTR_TEST_EMISSION_SOURCE");
  const char* alias = getenv("OMKTR_TEST_EMISSION_ALIAS");
  static int churned;
  if (result <= 0 || !source || !alias || churned)
    return result;
  if (DescriptorNames(fd, source) && Fail("emission-link-during-read")) {
    churned = 1;
    if (link(source, alias) != 0 || unlink(alias) != 0)
      _exit(93);
  }
  return result;
}

ssize_t pread(int fd, void* buffer, size_t size, off_t offset) {
  ssize_t (*real_pread)(int, void*, size_t, off_t) = dlsym(RTLD_NEXT, "pread");
  const ssize_t result = real_pread(fd, buffer, size, offset);
  const char* source = getenv("OMKTR_TEST_EMISSION_SOURCE");
  const char* replacement = getenv("OMKTR_TEST_EMISSION_REPLACEMENT");
  const char* replace_offset = getenv("OMKTR_TEST_EMISSION_REPLACE_OFFSET");
  static int replaced;
  const char* authority = getenv("OMKTR_RECIPE_AUTHORITY_PATH");
  const char* descriptor = getenv("OMKTR_TEST_DESCRIPTOR_SOURCE");
  const char* descriptor_replacement =
      getenv("OMKTR_TEST_DESCRIPTOR_REPLACEMENT");
  static int descriptor_changed;
  if (result > 0 && authority && descriptor && !descriptor_changed &&
      DescriptorNames(fd, authority) &&
      Fail("recipe-descriptor-change-at-helper")) {
    descriptor_changed = 1;
    if ((descriptor_replacement &&
         rename(descriptor_replacement, descriptor) != 0) ||
        (!descriptor_replacement && unlink(descriptor) != 0))
      _exit(96);
  }
  if (result > 0 && source && replacement && replace_offset && !replaced &&
      offset == strtol(replace_offset, NULL, 10) &&
      DescriptorNames(fd, source) && Fail("recipe-pack-replace-after-read")) {
    replaced = 1;
    if (rename(replacement, source) != 0)
      _exit(94);
  }
  return result;
}

int fsync(int fd) {
  char proc[64], path[PATH_MAX];
  snprintf(proc, sizeof(proc), "/proc/self/fd/%d", fd);
  ssize_t size = readlink(proc, path, sizeof(path) - 1);
  if (size >= 0) {
    path[size] = 0;
    if (strstr(path, "/.kati_script-") && Fail("script-sync"))
      return -1;
    const char* descriptor = getenv("OMKTR_TEST_DESCRIPTOR_SOURCE");
    const char* replacement = getenv("OMKTR_TEST_DESCRIPTOR_REPLACEMENT");
    const char* slash = descriptor ? strrchr(descriptor, '/') : NULL;
    static int changed;
    if (!changed && slash && (size_t)size == (size_t)(slash - descriptor) &&
        !memcmp(path, descriptor, size) &&
        Fail("recipe-descriptor-change-after-read")) {
      changed = 1;
      if ((replacement && rename(replacement, descriptor) != 0) ||
          (!replacement && unlink(descriptor) != 0))
        _exit(95);
    }
    if (strstr(path, ".omktr-generations/")) {
      if ((strstr(path, "/manifest") && Fail("manifest-sync")) ||
          (strstr(path, ".kati_resolved.chunk-") && Fail("chunk-sync")) ||
          (strstr(path, "/.omktr-emission-leaf-") &&
           Fail("emission-leaf-sync")) ||
          (strstr(path, "/.omktr-emission-index-") &&
           Fail("emission-index-sync")))
        return -1;
    }
  }
  int (*real_fsync)(int) = dlsym(RTLD_NEXT, "fsync");
  return real_fsync(fd);
}
