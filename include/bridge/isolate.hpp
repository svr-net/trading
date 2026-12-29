// A job's IBKR work in a process of its own: a crash or a hang there costs that job only, never the bridge.
// (8 Dec 2026: the trading bridge crashed twice in an afternoon's 5-minute checks; each crash took every market's
// checks with it until the bridge was started again.)
//
// isolated() forks; the child runs the work and sends its JSON back through a pipe, then ends without the parent's
// exit handlers. The work takes no lock of the parent's (the bridge's maps): only its own IBKR connection and files, and
// the store, which no thread uses while a process forks (include/eod/git.hpp). A crash in the child (and the crash
// report on stderr, crashReport()) or a child past its deadline (killed) is an exception in the parent, as any failed job.
#pragma once

#if __has_include(<execinfo.h>)  // glibc (the gateway image); musl (the pages' tools) has none: no stack then
#include <execinfo.h>
#define BRIDGE_STACK 1
#endif
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <functional>
#include <iostream>
#include <stdexcept>
#include <string>

#include <nlohmann/json.hpp>

namespace bridge {

// On a crash (SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGABRT): the stack to stderr (the container's log), then the signal's
// default (the process ends as it would have). Async-signal-safe calls only.
inline void crashReport() {
  static const auto handler = +[](int sig) {
    const char* head = "bridge: crashed (signal ";
    (void)!write(2, head, std::strlen(head));
    char n[4] = {char('0' + sig / 10 % 10), char('0' + sig % 10), ')', '\n'};
    (void)!write(2, n, 4);
#ifdef BRIDGE_STACK
    void* frames[64];
    backtrace_symbols_fd(frames, backtrace(frames, 64), 2);
#endif
    signal(sig, SIG_DFL);
    raise(sig);
  };
#ifdef BRIDGE_STACK
  void* warm[1];
  backtrace(warm, 1);  // libgcc loaded now, not first in the handler
#endif
  for (int s : {SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGABRT}) signal(s, handler);
}

// Runs `work` in a child process; its JSON back, or an exception: the work's own, a crash (the signal), or no answer
// within `seconds` (the child killed). `what`: the job, for the messages.
inline nlohmann::ordered_json isolated(const std::string& what, double seconds, const std::function<nlohmann::ordered_json()>& work) {
  int fd[2];
  if (pipe(fd) != 0) throw std::runtime_error(what + ": no pipe for its process (" + std::strerror(errno) + ")");
  std::cout.flush();
  std::fflush(nullptr);
  const pid_t pid = fork();
  if (pid < 0) {
    ::close(fd[0]);
    ::close(fd[1]);
    throw std::runtime_error(what + ": no process for it (" + std::strerror(errno) + ")");
  }
  if (pid == 0) {
    ::close(fd[0]);
    std::string out;
    try {
      out = nlohmann::ordered_json{{"value", work()}}.dump();
    } catch (const std::exception& e) {
      out = nlohmann::ordered_json{{"error", e.what()}}.dump();
    } catch (...) {
      out = nlohmann::ordered_json{{"error", "failed"}}.dump();
    }
    for (std::size_t k = 0; k < out.size();) {
      const ssize_t w = write(fd[1], out.data() + k, out.size() - k);
      if (w <= 0) break;
      k += std::size_t(w);
    }
    std::cout.flush();
    std::fflush(nullptr);
    _exit(0);
  }
  ::close(fd[1]);
  std::string got;
  bool late = false;
  const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(long(seconds * 1000));
  for (char buf[65536];;) {
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(end - std::chrono::steady_clock::now()).count();
    if (left <= 0) {
      late = true;
      kill(pid, SIGKILL);
      break;
    }
    pollfd p{fd[0], POLLIN, 0};
    const int r = poll(&p, 1, int(std::min<long long>(left, 1000)));
    if (r < 0 && errno == EINTR) continue;
    if (r <= 0) continue;
    const ssize_t n = read(fd[0], buf, sizeof buf);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) break;  // the child's end closed: done (or crashed)
    got.append(buf, std::size_t(n));
  }
  ::close(fd[0]);
  int status = 0;
  while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
  }
  if (late) throw std::runtime_error(what + ": no answer within " + std::to_string(long(seconds)) + " seconds (stopped)");
  if (WIFSIGNALED(status))
    throw std::runtime_error(what + ": crashed (" + std::string(strsignal(WTERMSIG(status))) + "); the bridge carries on");
  nlohmann::ordered_json j;
  try {
    j = nlohmann::ordered_json::parse(got);
  } catch (...) {
    throw std::runtime_error(what + ": ended without an answer");
  }
  if (j.contains("error")) throw std::runtime_error(j["error"].get<std::string>());
  return j.contains("value") ? j["value"] : nlohmann::ordered_json();
}

}  // namespace bridge
