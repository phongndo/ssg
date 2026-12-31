#pragma once

#include <expected>

#include "core/model.hpp"

namespace ssg {

inline constexpr std::size_t kMaxPendingPlans = 64;
std::optional<std::string> plan_violation(const State& state);

// An opaque, JSON-safe version of the geometry and eligibility of the desktop.
// Focus and title changes do not invalidate an arrangement.
std::uint64_t layout_revision(std::span<const Window>, std::span<const Screen>, std::span<const RunningApp>);
std::uint64_t layout_revision(const State& state);
std::expected<Applied, Failure> prepare_plan(const State& state, const Apply& request, Time now);
std::optional<Reply> settle_plan(State& state, const ReplyTo& slot, const Response& outcome);

}  // namespace ssg
