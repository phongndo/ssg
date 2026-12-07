#pragma once

#include <chrono>
#include <vector>

#include "core/model.hpp"

namespace ssg {

// How long each summon phase may take before the next one.
inline constexpr std::chrono::milliseconds kActivateTimeout{150};
inline constexpr std::chrono::milliseconds kForceTimeout{500};
inline constexpr std::chrono::milliseconds kLaunchTimeout{10000};

struct Step {
  State state;
  std::vector<Effect> effects;
};

// The whole of ssg's behaviour: a new state and the effects to perform.
// Pure: the same state and event always give the same step. Take the state by
// value and move it in, so the common case copies nothing.
[[nodiscard]] Step reduce(State state, const Event& event);

// The binding a chord triggers, if any. Pure and allocation-free, so the event
// tap can call it to decide whether to swallow a key before any work happens.
[[nodiscard]] const Binding* find_binding(const State& state, Chord chord);

}  // namespace ssg
