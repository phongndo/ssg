// The daemon needs macOS. Other builds have the client alone, so the core,
// the protocol and the tests build and run anywhere.

#include <cstdio>
#include <print>

#include "daemon/daemon.hpp"

namespace ssg {

int run_daemon(const DaemonOptions&) {
  std::println(stderr, "ssg daemon runs only on macOS; this build has the client alone");
  return 2;
}

}  // namespace ssg
