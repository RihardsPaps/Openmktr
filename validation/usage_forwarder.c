/* Copyright 2026 Openmktr contributors
 * SPDX-License-Identifier: MPL-2.0
 *
 * Experimental Linux/musl sidecar measurement helper, not a campaign gate.
 * Based on the fork/exec/wait4 mechanism in native-probe.c, source SHA-256
 * c0e0cc390f57378b92c4cf94bf409df335c554aa79aa48f1814a7c5bab9f7fc8.
 * No ptrace, target instrumentation, signal/session setup or environment edits.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef __linux__
#error "This prototype requires Linux wait4 and CLOCK_MONOTONIC_RAW."
#endif

extern char **environ;

static int failure(const char *operation) {
  int saved = errno;
  fprintf(stderr, "usage-forwarder: %s: %s\n", operation, strerror(saved));
  return 125; /* Infrastructure failure, never a successful measurement. */
}

/* Byte-preserving JSON: non-ASCII bytes map reversibly to U+00xx. */
static void json_bytes(FILE *out, const char *text) {
  const unsigned char *p = (const unsigned char *)text;
  fputc('"', out);
  for (; *p; ++p) {
    if (*p == '"' || *p == '\\') {
      fputc('\\', out);
      fputc(*p, out);
    } else if (*p < 32 || *p >= 127) {
      fprintf(out, "\\u%04x", (unsigned)*p);
    } else {
      fputc(*p, out);
    }
  }
  fputc('"', out);
}

static void json_vector(FILE *out, char *const values[]) {
  fputc('[', out);
  for (size_t n = 0; values[n]; ++n) {
    if (n) fputc(',', out);
    json_bytes(out, values[n]);
  }
  fputc(']', out);
}

static void json_usage(FILE *out, const struct rusage *usage) {
  fprintf(out,
          "{\"user_seconds\":%.9f,\"system_seconds\":%.9f,"
          "\"maxrss_kib\":%ld}",
          (double)usage->ru_utime.tv_sec + usage->ru_utime.tv_usec / 1e6,
          (double)usage->ru_stime.tv_sec + usage->ru_stime.tv_usec / 1e6,
          usage->ru_maxrss);
}

static long resident_kib(void) {
  FILE *input = fopen("/proc/self/status", "r");
  if (!input) return -1;
  char line[256];
  long value = -1;
  while (fgets(line, sizeof(line), input))
    if (sscanf(line, "VmRSS: %ld kB", &value) == 1) break;
  fclose(input);
  return value;
}

static int close_on_exec(int fd) {
  int flags = fcntl(fd, F_GETFD);
  return flags < 0 ? -1 : fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
}

static int receipt(int fd, char **target, const char *cwd, pid_t child,
                   int status, int exec_error, const struct rusage *usage,
                   const struct rusage *self_before,
                   const struct rusage *self_after, long pre_fork_rss,
                   const struct timespec *start, const struct timespec *end) {
  /* Only this newly reserved file is rewritten, never an existing receipt. */
  if (lseek(fd, 0, SEEK_SET) < 0 || ftruncate(fd, 0) != 0) return -1;
  FILE *out = fdopen(fd, "w");
  if (!out) return -1;
  double elapsed = (double)(end->tv_sec - start->tv_sec) +
                   (end->tv_nsec - start->tv_nsec) / 1e9;
  fprintf(out,
          "{\"schema\":1,\"prototype\":true,\"qualification_accepted\":false,"
          "\"supervisor_pid\":%ld,\"target_pid\":%ld,\"process_group\":%ld,"
          "\"session\":%ld,\"raw_wait_status\":%d,\"exec_errno\":%d,"
          "\"exit_code\":",
          (long)getpid(), (long)child, (long)getpgrp(), (long)getsid(0),
          status, exec_error);
  if (WIFEXITED(status)) fprintf(out, "%d", WEXITSTATUS(status));
  else fputs("null", out);
  fputs(",\"term_signal\":", out);
  if (WIFSIGNALED(status)) fprintf(out, "%d", WTERMSIG(status));
  else fputs("null", out);
  fprintf(out, ",\"core_dumped\":%s,\"inner_wall_seconds\":%.9f,"
               "\"inner_clock\":\"CLOCK_MONOTONIC_RAW\","
               "\"inner_wait4_target\":",
          WIFSIGNALED(status) && WCOREDUMP(status) ? "true" : "false", elapsed);
  json_usage(out, usage);
  fputs(",\"supervisor_self_before_fork\":", out);
  json_usage(out, self_before);
  fputs(",\"supervisor_self_after_wait\":", out);
  json_usage(out, self_after);
  fputs(",\"supervisor_resident_before_fork_kib\":", out);
  if (pre_fork_rss >= 0) fprintf(out, "%ld", pre_fork_rss);
  else fputs("null", out);
  fputs(",\"argv_bytes\":", out);
  json_vector(out, target);
  fputs(",\"environment_bytes\":", out);
  json_vector(out, environ);
  fputs(",\"cwd_bytes\":", out);
  json_bytes(out, cwd);
  fputs(",\"byte_encoding\":\"JSON U+0001..U+00ff map to original bytes\","
        "\"descendants_complete\":null,\"require_outer_runner_completion\":true,"
        "\"rss_scope\":\"raw wait4(target), not simultaneous tree sum; "
        "collected-descendant coverage requires validation\","
        "\"wall_scope\":\"fork through wait4; excludes supervisor startup "
        "and receipt publication; retain original Runner whole wall\","
        "\"exec_errno_scope\":\"reported execve failure only; zero does not "
        "prove exec completed before a pre-exec signal\","
        "\"status\":", out);
  json_bytes(out, exec_error ? "exec-failed" :
             WIFSIGNALED(status) ? "target-signaled" :
             WIFEXITED(status) && WEXITSTATUS(status) == 0 ?
                 "target-exited-zero" : "target-failed");
  fputs("}\n", out);
  int failed = ferror(out);
  if (fclose(out) != 0) failed = 1;
  if (failed) errno = EIO;
  return failed ? -1 : 0;
}

int main(int argc, char **argv) {
  if (argc < 5 || strcmp(argv[1], "--receipt") || argv[2][0] != '/' ||
      strcmp(argv[3], "--") || argv[4][0] != '/') {
    fputs("usage: usage-forwarder --receipt /new/receipt.json -- "
          "/absolute/executable [args...]\n", stderr);
    return 125;
  }
  int output = open(argv[2], O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
  if (output < 0) return failure("reserve receipt");
  /* A killed/failed supervisor leaves an explicit incomplete sidecar. */
  static const char started[] = "{\"schema\":1,\"status\":\"started\"}\n";
  if (write(output, started, sizeof(started) - 1) != (ssize_t)(sizeof(started) - 1))
    return failure("write started receipt");
  char cwd[4096];
  if (!getcwd(cwd, sizeof(cwd))) return failure("getcwd");
  int errors[2];
  if (pipe(errors) != 0) return failure("create exec-error pipe");
  if (close_on_exec(errors[0]) != 0 || close_on_exec(errors[1]) != 0)
    return failure("mark exec-error pipe");
  struct rusage self_before, self_after, usage;
  struct timespec start, end;
  long pre_fork_rss = resident_kib();
  if (getrusage(RUSAGE_SELF, &self_before) != 0)
    return failure("supervisor usage before fork");
  if (clock_gettime(CLOCK_MONOTONIC_RAW, &start) != 0)
    return failure("start clock");
  pid_t child = fork();
  if (child < 0) return failure("fork");
  if (child == 0) {
    close(errors[0]);
    close(output);
    execve(argv[4], argv + 4, environ);
    int saved = errno;
    while (write(errors[1], &saved, sizeof(saved)) < 0 && errno == EINTR) {}
    _exit(127);
  }
  close(errors[1]);
  int status;
  pid_t waited;
  do { waited = wait4(child, &status, 0, &usage); }
  while (waited < 0 && errno == EINTR);
  if (waited != child) return failure("wait4");
  if (clock_gettime(CLOCK_MONOTONIC_RAW, &end) != 0)
    return failure("stop clock");
  if (getrusage(RUSAGE_SELF, &self_after) != 0)
    return failure("supervisor usage after wait");
  int exec_error = 0;
  ssize_t count;
  do { count = read(errors[0], &exec_error, sizeof(exec_error)); }
  while (count < 0 && errno == EINTR);
  close(errors[0]);
  if (count != 0 && count != (ssize_t)sizeof(exec_error)) {
    errno = EIO;
    return failure("exec-error protocol");
  }
  if (receipt(output, argv + 4, cwd, child, status, exec_error, &usage,
              &self_before, &self_after, pre_fork_rss, &start, &end) != 0)
    return failure("complete receipt");
  if (WIFEXITED(status)) return WEXITSTATUS(status);
  if (WIFSIGNALED(status)) {
    int signal_number = WTERMSIG(status);
    /* Mirror termination after recording it; do not dump a second core file.
       This changes only the finished supervisor, not the target's core policy. */
    struct rlimit core;
    if (getrlimit(RLIMIT_CORE, &core) != 0)
      return failure("read supervisor core limit");
    core.rlim_cur = 0;
    if (setrlimit(RLIMIT_CORE, &core) != 0)
      return failure("disable supervisor core");
    if (signal_number != SIGKILL) {
      struct sigaction action;
      memset(&action, 0, sizeof(action));
      action.sa_handler = SIG_DFL;
      if (sigemptyset(&action.sa_mask) != 0 ||
          sigaction(signal_number, &action, NULL) != 0)
        return failure("restore supervisor signal disposition");
      sigset_t unblock;
      if (sigemptyset(&unblock) != 0 ||
          sigaddset(&unblock, signal_number) != 0 ||
          sigprocmask(SIG_UNBLOCK, &unblock, NULL) != 0)
        return failure("unblock supervisor signal");
    }
    if (kill(getpid(), signal_number) != 0)
      return failure("mirror target signal");
    errno = EIO;
    return failure("signal did not terminate supervisor");
  }
  return 125; /* Unexpected wait state or failed signal mirroring. */
}
