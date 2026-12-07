#pragma once

#include <string>

namespace ssg {

struct DaemonOptions {
  std::string config_path;
  std::string socket_path;
  bool prompt = true;        // ask macOS for Accessibility if it is missing
  bool listen_only = false;  // report bound keys but never swallow them
};

// Runs until SIGINT or SIGTERM. Returns the process exit code.
int run_daemon(const DaemonOptions& options);

}  // namespace ssg
