#pragma once

// What the ssg command line's commands share: exit codes and talking to the
// daemon.

#include <cstdint>
#include <cstdio>
#include <expected>
#include <glaze/glaze.hpp>
#include <span>
#include <string>
#include <string_view>

#include "daemon/daemon.hpp"
#include "ipc/ipc.hpp"
#include "proto/proto.hpp"

namespace ssg::cli {

// Exit codes.
inline constexpr int kOk = 0;
inline constexpr int kFailed = 1;
inline constexpr int kUsage = 2;
inline constexpr int kNotRunning = 3;

std::string json_string(std::string_view text);

// Connects to the daemon, or prints why not and returns kNotRunning.
std::expected<ipc::Client, int> connect(const std::string& socket = ipc::default_socket_path(),
                                        std::FILE* json_output = nullptr);

// Sends one request and reads its reply, or prints why not and returns kFailed.
std::expected<proto::ClientReply, int> call(ipc::Client& client, std::string_view method, std::string_view params,
                                            std::FILE* json_output = nullptr);

// A member of a JSON object, or 0 or "" when it is missing.
double number(const glz::generic& v, std::string_view key);
std::string text(const glz::generic& v, std::string_view key);

// output.cpp: prints a method's result for people.
void print_result(std::string_view method, const std::string& result);

// bench.cpp: ssg bench.
int run_bench(std::span<char*> args);
// ssg replay <file> [--trace]: runs a recording (ssg daemon --record) through
// the reducer and checks its invariants after every event.
int run_replay(std::span<char*> args);

// The options of `ssg daemon`, which `ssg service start` takes too, or prints
// what is wrong with them as `command`'s and returns kUsage.
std::expected<DaemonOptions, int> daemon_options(std::string_view command, std::span<char*> args);

// service.cpp: ssg service start | stop | restart | status | log.
int run_service(std::span<char*> args);
int run_skill(std::span<char*> args);
// The launchd job that runs `program` as the daemon with `options`, as a
// property list, or why one cannot be written.
std::expected<std::string, std::string> service_plist(const std::string& program, const DaemonOptions& options,
                                                      const std::string& log);

}  // namespace ssg::cli
