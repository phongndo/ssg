// Local discovery only. No harness, package manager or SSG daemon is started.
#include "cli/skill_targets.hpp"

#include <unistd.h>

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <print>
#include <ranges>
#include <sstream>
#include <string>

namespace ssg::cli {
namespace {
namespace fs = std::filesystem;

bool on_path(std::string_view executable) {
  const auto* path = std::getenv("PATH");
  if (!path) return false;
  for (auto part : std::views::split(std::string_view(path), ':')) {
    const auto file = fs::path(std::string_view(part)) / executable;
    std::error_code error;
    if (::access(file.c_str(), X_OK) == 0 && fs::is_regular_file(file, error)) return true;
  }
  return false;
}

bool directory_exists(const fs::path& path) {
  std::error_code error;
  return fs::is_directory(fs::symlink_status(path, error));
}

fs::path configured(const char* key, const fs::path& fallback) {
  const auto* value = std::getenv(key);
  if (!value || !*value) return fallback;
  auto path = fs::path(value).lexically_normal();
  return path.has_filename() ? path : path.parent_path();
}

}  // namespace

void show_harnesses(std::string_view label, const std::vector<std::string_view>& harnesses) {
  if (harnesses.empty()) return;
  std::string line;
  for (auto name : harnesses) {
    if (line.size() + name.size() > 56) {
      std::println("          {:<8} {}", label, line);
      label = "";
      line.clear();
    }
    if (!line.empty()) line += ", ";
    line += name;
  }
  std::println("          {:<8} {}", label, line);
}

std::vector<SkillTarget> skill_targets(const fs::path& root, bool project) {
  // Locations follow https://github.com/vercel-labs/skills/blob/main/docs/agents.md.
  // Use one cross-tool location wherever possible. A harness's config
  // directory is only a detection hint, distinct from the skill destination.
  std::vector<SkillTarget> targets{{"shared", root / ".agents"}};
  auto add = [&](std::string_view name, const fs::path& base, const fs::path& config, std::string_view binary = {}) {
    auto it = std::ranges::find(targets, base, &SkillTarget::base);
    if (it == targets.end()) it = targets.emplace(targets.end(), SkillTarget{name, base});
    it->harnesses.push_back(name);
    std::error_code error;
    if (!fs::is_symlink(fs::symlink_status(base, error)) &&
        (directory_exists(config) || on_path(binary.empty() ? name : binary) ||
         (name == "agy" && on_path("antigravity"))))
      it->detected.push_back(name);
  };

  const auto shared = root / ".agents";
  const auto claude = project ? root / ".claude" : configured("CLAUDE_CONFIG_DIR", root / ".claude");
  const auto config = project ? root : configured("XDG_CONFIG_HOME", root / ".config");
  add("codex", shared, project ? root / ".codex" : configured("CODEX_HOME", root / ".codex"));
  add("claude", claude, claude);
  add("opencode", shared, project ? root / ".opencode" : config / "opencode");
  add("pi", shared, project ? root / ".pi" : configured("PI_CODING_AGENT_DIR", root / ".pi/agent"));
  add("agy", shared, root / ".gemini/config");
  add("gemini", shared, root / ".gemini");
  add("muse", shared, config / "muse");
  add("kiro", shared, root / ".kiro", "kiro-cli");
  add("amp", shared, config / "amp");
  add("droid", shared, root / ".factory");
  for (auto id : {"fx",           "copilot",  "grok",         "cursor",  "vibe",          "devin",
                  "windsurf",     "goose",    "zed",          "warp",    "roo",           "qwen",
                  "kilo",         "kimi",     "junie",        "augment", "autohand-code", "codestudio",
                  "command-code", "crush",    "deepagents",   "dexto",   "firebender",    "kimchi",
                  "loaf",         "mcpjam",   "minimax-code", "mux",     "openhands",     "posit-assistant",
                  "qoder",        "qoder-cn", "reasonix",     "rovodev", "sarvam-code",   "tabnine-cli",
                  "zcode",        "zencoder", "zenflow",      "pochi"}) {
    add(id, shared, root / ("." + std::string(id)));
  }

  // Dedicated destinations. The project scope never consults user overrides.
  for (auto id : {"cline", "aider-desk", "bob", "codebuddy", "codemaker", "continue", "kode", "lingma", "moxby",
                  "terramind", "tinycloud", "trae", "neovate", "adal"}) {
    auto base = root / ("." + std::string(id));
    add(id, base, base);
  }
  add("codearts-agent", root / ".codeartsdoer", root / ".codeartsdoer");
  add("inference-sh", root / ".inferencesh", root / ".inferencesh");
  add("trae-cn", root / (project ? ".trae" : ".trae-cn"), root / ".trae-cn");
  add("astrbot", root / (project ? "data" : ".astrbot/data"), root / ".astrbot");
  add("openclaw", project ? shared : root / ".openclaw", root / ".openclaw");
  add("hermes", project ? shared : root / ".hermes", root / ".hermes");
  add("cortex", project ? shared : root / ".snowflake/cortex", root / ".snowflake/cortex");
  add("ona", project ? shared : root / ".ona", root / ".ona");
  add("forgecode", project ? root / ".forge" : shared, root / ".forge");
  add("jazz", project ? root / ".jazz" : shared, root / ".jazz");
  if (project) {
    add("eve", root / "agent", root / ".eve");
    add("replit", shared, root / ".replit");
    add("promptscript", shared, root / ".promptscript");
  }
  return targets;
}

bool select_harness(std::vector<SkillTarget>& targets, std::string_view name) {
  if (name == "claude-code") name = "claude";
  if (name == "antigravity" || name == "antigravity-cli") name = "agy";
  if (name == "github-copilot") name = "copilot";
  if (name == "gemini-cli") name = "gemini";
  if (name == "kiro-cli") name = "kiro";
  if (name == "mistral-vibe") name = "vibe";
  if (name == "hermes-agent") name = "hermes";
  if (name == "kimi-code-cli") name = "kimi";
  if (name == "qwen-code") name = "qwen";
  for (auto& target : targets) {
    if (name == target.name || std::ranges::contains(target.harnesses, name)) {
      target.selected = true;
      return true;
    }
  }
  return false;
}

bool pick_skills(std::vector<SkillTarget>& targets, bool project, bool dry_run) {
  std::println("\n  SSG skill   /   {}   /   {}\n", dry_run ? "Preview" : "Install",
               project ? "Current project" : "User");
  std::println("  [x] marks detected destinations. Shared installs one file for");
  std::println("  every harness that reads .agents/skills.\n");
  // Keep row numbers stable when expanding the full list.
  auto hidden = std::stable_partition(targets.begin(), targets.end(), [](const SkillTarget& t) {
    return t.name == "shared" || t.name == "claude" || !t.detected.empty();
  });
  auto show = [&](bool expand) {
    std::size_t i = 0;
    for (const auto& t : std::ranges::subrange(targets.begin(), expand ? targets.end() : hidden)) {
      std::println("  [{}] {:>2}  {:<16} {}", t.detected.empty() ? ' ' : 'x', i + 1, t.name,
                   (t.base / "skills/ssg").string());
      show_harnesses("Found", t.detected);
      if (expand && t.harnesses.size() > 1) show_harnesses("Readers", t.harnesses);
      ++i;
    }
  };
  show(false);
  std::println("\n  Enter   detected only       all   {} destinations, including absent ones", targets.size());
  std::println("  list    show all names      q     cancel");
  std::println("  Or choose by name or number, e.g. codex claude or 1 2.\n");
  for (;;) {
    std::print("  {} > ", dry_run ? "Preview" : "Install");
    std::fflush(stdout);
    std::string line;
    if (!std::getline(std::cin, line) || std::cin.eof()) return false;
    std::ranges::replace(line, ',', ' ');
    std::istringstream in(line);
    std::vector<std::string> words;
    for (std::string word; in >> word;) words.push_back(word);
    if (words.empty()) {
      if (!line.empty()) continue;
      words.emplace_back("auto");
    }
    if (words.size() == 1) {
      const auto& word = words.front();
      if (word == "q" || word == "cancel") return false;
      if (word == "list") {
        show(true);
        continue;
      }
      if (word == "all" || word == "--all" || word == "auto") {
        bool any = false;
        for (auto& t : targets) {
          t.selected = word != "auto" || !t.detected.empty();
          any |= t.selected;
        }
        return any;
      }
    }
    for (auto& t : targets) t.selected = false;
    bool valid = true;
    for (const auto& word : words) {
      if (select_harness(targets, word)) continue;
      std::size_t index = 0;
      const auto* end = word.data() + word.size();
      auto parsed = std::from_chars(word.data(), end, index);
      if (parsed.ec != std::errc{} || parsed.ptr != end || !index || index > targets.size()) {
        std::println("  Unknown choice. Type list for all destinations.");
        valid = false;
        break;
      }
      targets[index - 1].selected = true;
    }
    if (valid) return true;
  }
}

}  // namespace ssg::cli
