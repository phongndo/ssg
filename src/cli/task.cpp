// A task records only explicitly tagged applies. Serialize read/check/write across
// CLI processes, including the daemon round trip. Never infer edits from a diff.
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <format>
#include <map>
#include <set>

#include "cli/automation.hpp"

namespace ssg::cli {
namespace {
std::unexpected<AutomationError> error(std::string code, std::string message) {
  return std::unexpected(AutomationError{std::move(message), std::move(code)});
}

struct File {
  int fd;
  explicit File(int handle) : fd(handle) {}
  File(const File&) = delete;
  File& operator=(const File&) = delete;
  ~File() {
    if (fd >= 0) ::close(fd);
  }
};
constexpr std::size_t kTaskLimit = 1 << 20;

struct Store {
  int dir;
  std::string name;

  AutomationResult read() const {
    File file(openat(dir, name.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
    if (file.fd < 0) return error("no_task", "cannot open named save");
    struct stat st{};
    if (fstat(file.fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != getuid() || (st.st_mode & 077) != 0 ||
        st.st_size < 1 || st.st_size > static_cast<off_t>(kTaskLimit))
      return error("invalid_task", "invalid private task file");
    std::string data(static_cast<std::size_t>(st.st_size), '\0');
    if (::read(file.fd, data.data(), data.size()) != st.st_size) return error("task_io", "cannot read named save");
    auto input = read_object(data);
    if (!input || !input->contains("before") || !input->contains("after"))
      return error("invalid_task", "invalid task data");
    return std::move(*input);
  }

  bool write(const Json& value) const {
    auto data = glz::write_json(value);
    if (!data || data->size() > kTaskLimit) return false;
    // Only the process holding the directory lock can create this temporary.
    constexpr auto temp = ".pending";
    unlinkat(dir, temp, 0);
    File file(openat(dir, temp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600));
    if (file.fd < 0) return false;
    if (::write(file.fd, data->data(), data->size()) == static_cast<ssize_t>(data->size()) && fsync(file.fd) == 0 &&
        renameat(dir, temp, dir, name.c_str()) == 0)
      return true;
    unlinkat(dir, temp, 0);
    return false;
  }
};

std::string ref(const Json& row) {
  if (!row.contains("generation")) return {};
  return std::format("{}@{}", row["id"].as<std::uint64_t>(), row["generation"].as<std::uint64_t>());
}

// Reject the entire step before writing if a touched window or focus changed
// independently. Guard against a second change in the reducer as well.
AutomationResult guard_step(const Json& saved, const Json& now, Json plan) {
  const auto& before = saved["before"];
  if (before["session"].get_string() != now["session"].get_string())
    return error("stale_session", "daemon changed since save");
  if (before["displays"].as<std::uint64_t>() != now["displays"].as<std::uint64_t>())
    return error("stale_displays", "start a new task for this display configuration");
  if (plan.contains("revision") && plan["revision"].as<std::uint64_t>() != now["revision"].as<std::uint64_t>())
    return error("stale_revision", "layout changed since planning");
  plan["revision"] = now["revision"];
  plan.get_object().erase("task");
  std::map<std::string, const Json*> expected, current;
  for (const auto& w : before["windows"].get_array()) expected[w["ref"].get_string()] = &w["frame"];
  for (const auto& w : now["windows"].get_array()) current[w["ref"].get_string()] = &w["frame"];
  std::set<std::string> touched;
  auto focus = before.contains("focus") ? before["focus"].get_string() : std::string{};
  for (const auto& row : saved["after"]["changes"].get_array()) {
    auto id = ref(row);
    if (row["action"].get_string() == "focus")
      focus = id;
    else if (row.contains("actual")) {
      expected[id] = &row["actual"];
      touched.insert(id);
    }
  }
  if (plan.contains("frames"))
    for (const auto& frame : plan["frames"].get_array()) {
      auto id = ref(frame);
      if (!expected.contains(id) || !current.contains(id))
        return error("stale_window", "task needs a saved generation for every window");
      if (!frame_matches(*expected.at(id), *current.at(id), 0))
        return error("frame_changed", "a task window changed independently");
      touched.insert(id);
    }
  if (touched.size() > kMaxPlanFrames) return error("invalid_plan", "a task can touch at most 256 windows");
  if (plan.contains("focus")) {
    const auto id = ref(plan["focus"]);
    if (!expected.contains(id) || !current.contains(id)) return error("stale_window", "focus needs a saved generation");
    auto prior = window_ref(focus);
    if (!prior || !now.contains("focus") || now["focus"].get_string() != focus)
      return error("focus_changed", "focus changed or is unavailable");
    plan["expected_focus"] = Json{{"id", prior->id}, {"generation", prior->generation}};
  }
  return plan;
}

void merge(Json& saved, const Json& receipt, bool restoring) {
  auto& after = saved["after"];
  if (!restoring && incomplete(receipt)) after["complete"] = false;
  for (const auto& change : receipt["changes"].get_array()) {
    bool focus = change["action"].get_string() == "focus";
    const auto& status = change["status"].get_string();
    const bool confirmed = focus ? status == "focused" : status == "settled" || status == "adjusted";
    // Keep failed apply rows as explicit unknowns. An adjusted restore is
    // another observed move, so a retry must guard its latest readback.
    if (restoring && !confirmed) continue;
    if (!confirmed) after["complete"] = false;
    if (focus && !restoring && !after.contains("previous_focus") && receipt.contains("previous_focus"))
      after["previous_focus"] = receipt["previous_focus"];
    auto& rows = after["changes"].get_array();
    std::erase_if(rows, [&](const Json& prior) {
      if (prior["action"].get_string() == "focus") return focus;
      return !focus && ref(prior) == ref(change);
    });
    if (!restoring || status == "adjusted") rows.push_back(change);
  }
}
}  // namespace

AutomationResult named_task(const std::string& socket, std::string_view method, const Json& params) {
  const char* home = std::getenv("HOME");
  if (!home || *home != '/') return error("task_io", "a private home directory is required");
  auto path = std::string(home) + "/.ssg-tasks";
  if (mkdir(path.c_str(), 0700) != 0 && errno != EEXIST) return error("task_io", "cannot create ~/.ssg-tasks");
  File dir(open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
  struct stat st{};
  if (dir.fd < 0 || fstat(dir.fd, &st) != 0 || st.st_uid != getuid() || (st.st_mode & 077) != 0)
    return error("task_io", "~/.ssg-tasks must be a private directory");
  if (flock(dir.fd, LOCK_EX | LOCK_NB) != 0) return error("task_busy", "another task operation is in progress");
  const auto& name = params[method == "apply" ? "task" : "name"].get_string();
  Store store{dir.fd, name + ".json"};
  if (method == "forget") {
    if (unlinkat(dir.fd, store.name.c_str(), 0) != 0) return error("no_task", "cannot remove named save");
    return Json{{"forgotten", name}};
  }
  auto session = daemon_session(socket);
  auto client = ipc::Client::connect(socket);
  if (!client) return std::unexpected(AutomationError{client.error(), "not_running", kNotRunning});
  if (session.empty() || session != daemon_session(socket)) return error("stale_session", "daemon changed");
  auto save = [&]() { return connected(*client, socket, "save", Json::object_t{}); };
  if (method == "save") {
    if (fstatat(dir.fd, store.name.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0 || errno != ENOENT)
      return error("task_exists", "name in use, restore or forget it first");
    auto before = save();
    if (!before) return before;
    Json after{
        {"revision", (*before)["revision"]}, {"dry_run", false}, {"complete", true}, {"changes", Json::array_t{}}};
    Json saved{{"before", *before}, {"after", std::move(after)}};
    if (auto validated = validate_restore(saved); !validated) return validated;
    if (!store.write(saved)) return error("task_io", "cannot persist restore point");
    return before;
  }
  auto raw = store.read();
  if (!raw) return raw;
  const bool interrupted = raw->contains("pending");
  raw->get_object().erase("pending");
  auto task = validate_restore(std::move(*raw));
  if (!task) return error("invalid_task", "invalid named save");
  if (incomplete((*task)["after"]) && method == "apply")
    return error("incomplete_task", "restore confirmed changes or forget the incomplete task");
  if (interrupted && method == "apply")
    return error("interrupted_task", "restore confirmed changes or forget the interrupted task");
  const bool restoring = method == "restore", preview = params["dry_run"].get_boolean();
  Json input;
  if (restoring) {
    input = *task;
    input["dry_run"] = preview;
    if (params.contains("tolerance")) input["tolerance"] = params["tolerance"];
  } else {
    auto now = save();
    if (!now) return now;
    auto step = guard_step(*task, *now, params);
    if (!step) return step;
    input = std::move(*step);
  }
  if (!preview && !restoring) {
    // If the CLI dies in the middle, keep the verified prefix and never
    // attribute an unacknowledged change to this agent.
    (*task)["pending"] = true;
    if (!store.write(*task)) return error("task_io", "could not record task before apply");
    task->get_object().erase("pending");
  }
  auto result = connected(*client, socket, method, input);
  if (!result) {
    if (!preview && !restoring && result.error().code != "transport" && !store.write(*task))
      return error("task_io", "cannot clear pending task");
    return result;
  }
  if (interrupted) {
    (*result)["complete"] = false;
    (*result)["interrupted"] = true;
  }
  if (preview) return result;
  // Validate the receipt before using its fields or retiring a task. A
  // truncated or incompatible reply must leave the prior checkpoint intact.
  auto receipt = *result;
  receipt.get_object().erase("skipped");
  receipt.get_object().erase("interrupted");
  if (!validate_restore(Json{{"before", (*task)["before"]}, {"after", receipt}}))
    return error("invalid_receipt", "invalid result, inspect the desktop before retrying");
  if (!restoring) {
    const auto expected =
        (input.contains("frames") ? input["frames"].get_array().size() : 0) + (input.contains("focus") ? 1U : 0U);
    if (receipt["changes"].get_array().size() != expected ||
        receipt["revision"].as<std::uint64_t>() != input["revision"].as<std::uint64_t>())
      return error("invalid_receipt", "apply receipt does not match this step");
  }
  if (restoring && !incomplete(*result)) {
    if (unlinkat(dir.fd, store.name.c_str(), 0) != 0)
      return error("task_io", "restored but could not remove named save");
    return result;
  }
  merge(*task, receipt, restoring);
  if (!validate_restore(*task)) return error("invalid_receipt", "cannot record invalid task receipt");
  if (interrupted) (*task)["pending"] = true;
  if (!store.write(*task)) return error("task_io", "cannot persist task receipt, inspect the desktop before retrying");
  return result;
}
}  // namespace ssg::cli
