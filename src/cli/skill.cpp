// Only the short entry point is installed. The CLI carries the current guide,
// including when it runs through a package manager's symlink.
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <print>
#include <vector>

#include "cli/automation.hpp"
#include "cli/skill_targets.hpp"

namespace ssg::cli {
extern const std::string_view kSkill;
extern const std::string_view kLegacySkill;
extern const std::string_view kGuide;

namespace {
namespace fs = std::filesystem;

constexpr std::string_view kHelp = R"(Teach an agent when to use SSG for macOS windows.

  ssg skill show                         read the current guide
  ssg skill status [options]             inspect installed skills
  ssg skill install [options]            choose harnesses and install or upgrade
  ssg skill remove [options] [--dry-run] remove only an unmodified entry point

Options
  --auto         select detected harnesses
  --all          include every supported harness, even ones not installed
  --agent NAME   select a harness by name, repeat to select several
  --project      use the current directory instead of your home directory
  --dry-run      preview an install or removal
  --json         print a machine-readable report

Run ssg skill install for the picker. Press Enter for detected harnesses,
type all, or choose names or numbers. Scripts can specify --auto, --all
or one or more names. Codex, OpenCode, Pi and others share .agents/skills.
Custom edits are preserved. No hooks or settings are changed.

  ssg skill status --all --json        list supported harnesses and paths
  ssg skill install --auto             use detected harnesses without prompting
  ssg skill install codex claude       choose by name
  ssg skill install --all --dry-run    preview every destination)";

struct Options {
  std::string_view command;
  bool project = false;
  bool dry_run = false;
};

// Inspect each directory before descending. In particular, a checkout's
// .agents symlink must never redirect a project operation to the user's skill.
std::string inspect(const fs::path& root, const fs::path& base) {
  // Honor an explicit config directory outside the install root, but do not
  // follow a link in a project or inside a harness's directory.
  const auto relative = base.lexically_relative(root);
  auto dir = !relative.empty() && *relative.begin() != ".." ? root : base.parent_path();
  for (const auto& component : (base / "skills/ssg").lexically_relative(dir)) {
    dir /= component;
    const auto status = fs::symlink_status(dir);
    if (!fs::exists(status)) return "missing";
    if (!fs::is_directory(status)) return "conflict";
  }
  auto file = base / "skills/ssg/SKILL.md";
  const auto status = fs::symlink_status(file);
  if (!fs::exists(status)) return "missing";
  if (!fs::is_regular_file(status)) return "conflict";
  const auto size = fs::file_size(file);
  if (size != kSkill.size() && size != kLegacySkill.size()) return "conflict";
  std::ifstream in(file, std::ios::binary);
  std::string contents(size, '\0');
  in.read(contents.data(), static_cast<std::streamsize>(contents.size()));
  if (!in || in.peek() != std::ifstream::traits_type::eof()) return "conflict";
  if (contents == kSkill) return "current";
  return contents == kLegacySkill ? "outdated" : "conflict";
}

// Never truncate the installed file. For an upgrade, finish writing its
// replacement next to it before swapping it in.
void install(const fs::path& file, bool upgrade) {
  fs::create_directories(file.parent_path());
  fs::path destination = file;
  if (upgrade) destination += ".new." + std::to_string(getpid());
  std::FILE* out = std::fopen(destination.c_str(), "wx");
  if (!out) throw fs::filesystem_error("create", destination, std::error_code(errno, std::generic_category()));
  const auto written = std::fwrite(kSkill.data(), 1, kSkill.size(), out);
  if (std::fclose(out) != 0 || written != kSkill.size()) {
    fs::remove(destination);
    throw fs::filesystem_error("write", destination, std::make_error_code(std::errc::io_error));
  }
  if (upgrade) {
    std::error_code error;
    fs::rename(destination, file, error);
    if (error) {
      fs::remove(destination);
      throw fs::filesystem_error("upgrade", file, error);
    }
  }
}

bool update(const fs::path& root, const fs::path& base, const Options& options, Json& item) {
  const auto file = base / "skills/ssg/SKILL.md";
  item["path"] = file.string();
  item["action"] = "none";
  try {
    const auto state = inspect(root, base);
    item["state"] = state;
    if (state == "conflict") {
      item["message"] = "Path is linked, blocked or contains a different skill. Left untouched.";
      return options.command == "status";
    }
    if (options.command == "install" && state != "current") {
      item["action"] = state == "outdated" ? "upgrade" : "install";
      if (options.dry_run) return true;
      install(file, state == "outdated");
      item["state"] = "current";
    } else if (options.command == "remove" && (state == "current" || state == "outdated")) {
      item["action"] = "remove";
      if (options.dry_run) return true;
      fs::remove(file);
      // rmdir only succeeds if the skill directory is empty.
      std::error_code ignored;
      fs::remove(file.parent_path(), ignored);
      item["state"] = "missing";
    }
    return true;
  } catch (const fs::filesystem_error& error) {
    item["state"] = "error";
    item["message"] = error.what();
    return false;
  }
}

}  // namespace

int run_skill(std::span<char*> args) {
  if (args.empty() || std::ranges::contains(args, std::string_view("--help")) ||
      std::ranges::contains(args, std::string_view("-h"))) {
    std::println("{}", kHelp);
    return kOk;
  }
  const bool json = std::ranges::contains(args, std::string_view("--json"));
  auto invalid = [&](std::string message) {
    return report_error(json ? stdout : nullptr, {std::move(message), "invalid_params", kUsage, proto::kInvalidParams});
  };
  Options options{args.front()};
  if (options.command == "show" && args.size() == 1)
    return std::fwrite(kGuide.data(), 1, kGuide.size(), stdout) == kGuide.size() ? kOk : kFailed;
  const bool legacy_setup = options.command == "setup";
  if (legacy_setup) options.command = "install";
  if (options.command != "install" && options.command != "status" && options.command != "remove")
    return invalid("usage: ssg skill show | install|status|remove [options] (see ssg skill --help)");

  bool all = false;
  bool automatic = false;
  std::vector<std::string_view> names;
  for (std::size_t i = 1; i < args.size(); ++i) {
    std::string_view arg = args[i];
    if (arg == "--json") continue;
    if (arg == "--project")
      options.project = true;
    else if (arg == "--dry-run" && options.command != "status")
      options.dry_run = true;
    else if (arg == "--all")
      all = true;
    else if (arg == "--auto")
      automatic = true;
    else if (arg == "--agent" || arg == "--harness") {
      if (++i >= args.size()) return invalid("expected a harness name");
      names.emplace_back(args[i]);
    } else if (!arg.starts_with('-'))
      names.push_back(arg);
    else
      return invalid(std::format("unexpected skill option '{}' (see ssg skill --help)", arg));
  }
  if ((all && automatic) || ((all || automatic) && !names.empty()))
    return invalid("choose --all, --auto or named harnesses");

  std::error_code error;
  const auto* home = std::getenv("HOME");
  const auto root = options.project ? fs::current_path(error) : fs::path(home ? home : "").lexically_normal();
  if (error || !root.is_absolute())
    return invalid(options.project ? "cannot resolve current directory" : "need absolute HOME");
  auto choices = skill_targets(root, options.project);
  for (auto name : names) {
    if (!select_harness(choices, name))
      return invalid(std::format("unknown harness '{}', see ssg skill status --all", name));
  }
  if (names.empty() && !all && !automatic && options.command == "install" && !legacy_setup) {
    if (!json && isatty(STDIN_FILENO) && isatty(STDOUT_FILENO)) {
      if (!pick_skills(choices, options.project, options.dry_run)) {
        std::println("  Cancelled. No files changed.");
        return kOk;
      }
    } else if (options.dry_run) {
      automatic = true;
    } else {
      return invalid("choose --auto, --all or --agent NAME for a noninteractive install");
    }
  }
  if (all || automatic) {
    for (auto& choice : choices) choice.selected = all || !choice.detected.empty();
  } else if (names.empty() && (legacy_setup || options.command != "install")) {
    for (auto& choice : choices) {
      const bool present = fs::is_directory(fs::symlink_status(choice.base, error));
      if (legacy_setup)
        choice.selected = choice.name == "shared" || (choice.name == "claude" && present);
      else
        choice.selected = choice.name == "shared" ||
                          (present && (!choice.detected.empty() || fs::exists(choice.base / "skills/ssg", error)));
    }
  }
  for (const auto& choice : choices) {
    if (choice.selected && !choice.base.is_absolute()) return invalid("need an absolute harness configuration path");
  }
  bool ok = true;
  Json::array_t targets;
  for (const auto& choice : choices) {
    if (!choice.selected) continue;
    Json::array_t readers, detected;
    for (auto id : choice.harnesses) readers.emplace_back(std::string(id));
    for (auto id : choice.detected) detected.emplace_back(std::string(id));
    Json item{{"target", choice.name}, {"harnesses", std::move(readers)}, {"detected", std::move(detected)}};
    if (!update(root, choice.base, options, item)) ok = false;
    if (!json) {
      std::string_view status = item["state"].get_string();
      if (!item.contains("message")) {
        const auto& action = item["action"].get_string();
        if (action == "install") status = options.dry_run ? "would install" : "installed";
        if (action == "upgrade") status = options.dry_run ? "would upgrade" : "upgraded";
        if (action == "remove") status = options.dry_run ? "would remove" : "removed";
      }
      std::println("{:<14} {:<16} {}", status, choice.name, item["path"].get_string());
      if (item.contains("message")) std::println("               {}", item["message"].get_string());
      if (options.command == "status" && all && choice.harnesses.size() > 1)
        show_harnesses("Readers", choice.harnesses);
    }
    targets.push_back(std::move(item));
  }
  if (!json && targets.empty()) std::println("No harnesses detected. Use --all or --agent NAME.");
  if (json) {
    Json result{{"scope", options.project ? "project" : "user"},
                {"dry_run", options.dry_run},
                {"targets", std::move(targets)},
                {"ok", ok}};
    if (!write_line(stdout, *glz::write_json(result))) return kFailed;
  }
  return ok ? kOk : kFailed;
}

}  // namespace ssg::cli
