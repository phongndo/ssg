// libFuzzer target: anything a client can send must produce a reply line that
// is strict, clean JSON, and parsed commands must survive a round trip.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <glaze/glaze.hpp>
#include <string>
#include <string_view>

#include "core/keys.hpp"
#include "core/text.hpp"
#include "proto/proto.hpp"

using namespace ssg;

static void require(bool ok, const char* what, std::string_view detail) {
  if (ok) return;
  std::fprintf(stderr, "invariant failed: %s: %.*s\n", what, static_cast<int>(detail.size()), detail.data());
  std::abort();
}

static void check_line(const std::string& line) {
  for (unsigned char c : line) require(c >= 0x20, "raw control byte in reply", line);
  require(valid_utf8(line) == line, "reply is not UTF-8", line);
  // Strict JSON, checked by glaze's validator rather than the lenient reader.
  require(!glz::validate_json(line), "reply is not strict JSON", line);
  require(proto::parse_reply(line).has_value(), "client cannot read reply", line);
}

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  std::string_view in(reinterpret_cast<const char*>(data), size);

  if (auto r = proto::parse_request(in)) {
    if (!r->id.empty()) check_line(proto::reply_line(r->id, Pong{"x"}));
    std::string params = proto::params_json(r->command);
    auto again = proto::parse_params(method_name(r->command), params);
    require(again.has_value(), "params_json not readable", params);
    require(proto::params_json(*again) == params, "params round trip changed", params);
    check_line(proto::reply_line("1", Failure{"x", std::string(in)}));
  } else {
    check_line(proto::error_line(r.error().id, r.error().code, r.error().message));
  }

  (void)proto::parse_reply(in);
  (void)proto::pretty(in);

  if (auto chord = parse_chord(in)) {
    std::string text = format_chord(*chord);
    auto back = parse_chord(text);
    require(back && *back == *chord, "chord round trip", text);
  }

  std::string fixed = valid_utf8(in);
  require(valid_utf8(fixed) == fixed, "valid_utf8 not idempotent", fixed);
  return 0;
}
