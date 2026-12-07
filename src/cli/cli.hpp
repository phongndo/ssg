#pragma once

// What the ssg command line's commands share: exit codes and talking to the
// daemon.

#include <cstdint>
#include <expected>
#include <glaze/glaze.hpp>
#include <span>
#include <string>
#include <string_view>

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
std::expected<ipc::Client, int> connect();

// Sends one request and reads its reply, or prints why not and returns kFailed.
std::expected<proto::ClientReply, int> call(ipc::Client& client, std::string_view method, std::string_view params);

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

}  // namespace ssg::cli
