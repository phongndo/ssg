#pragma once

#include <string>

namespace ssg {

struct DaemonOptions {
  std::string config_path;
  std::string socket_path;
  bool prompt = true;        // show setup when the login service needs Accessibility
  bool listen_only = false;  // report bound keys but never swallow them
  // If set, every event the reducer sees is written here, one JSON line each,
  // for `ssg replay` (titles left out). The file is readable only by its
  // owner; one already there moves to FILE.prev, so a restart after a crash
  // keeps the crash's events. Recording stops at kMaxRecording bytes.
  std::string record_path;
  bool menu = true;  // show the menu bar item outside listen-only mode
};

inline constexpr std::size_t kMaxRecording = std::size_t{256} << 20;

// Runs until SIGINT or SIGTERM. Returns the process exit code.
int run_daemon(const DaemonOptions& options);

}  // namespace ssg
