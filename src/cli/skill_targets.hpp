#pragma once

#include <filesystem>
#include <string_view>
#include <vector>

namespace ssg::cli {

// A selection is a set of directories. Several harnesses can discover
// the same SKILL.md, so toggling one always affects the other readers.
struct SkillTarget {
  std::string_view name;
  std::filesystem::path base;
  std::vector<std::string_view> harnesses = {};
  std::vector<std::string_view> detected = {};
  bool selected = false;
};

std::vector<SkillTarget> skill_targets(const std::filesystem::path& root, bool project);
void show_harnesses(std::string_view label, const std::vector<std::string_view>& harnesses);
bool select_harness(std::vector<SkillTarget>& targets, std::string_view name);
bool pick_skills(std::vector<SkillTarget>& targets, bool project, bool dry_run);

}  // namespace ssg::cli
