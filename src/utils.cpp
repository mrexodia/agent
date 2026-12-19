#include "utils.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

#include <fmt/chrono.h>
#include <fmt/format.h>
#include <httplib.h>
#include <reproc/drain.h>
#include <reproc/reproc.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <csignal>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace {

fs::path LOG_DIR = [] {
  auto env_log_dir = std::getenv("AGENT_LOG_DIR");
  fs::path dir = env_log_dir ? env_log_dir : ".agent-logs";
  auto now = std::chrono::floor<std::chrono::seconds>(
    std::chrono::system_clock::now()
  );
  dir /= fmt::format("{:%Y-%m-%d_%H-%M-%S}", now);
  return dir;
}();

fs::path find_in_path(const std::vector<std::string> &names) {
  const char *path_env = std::getenv("PATH");
  if (!path_env)
    return {};

#ifdef _WIN32
  constexpr char separator = ';';
#else
  constexpr char separator = ':';
#endif

  std::string path_value(path_env);
  size_t start = 0;
  while (start <= path_value.size()) {
    auto end = path_value.find(separator, start);
    std::string entry = end == std::string::npos
                          ? path_value.substr(start)
                          : path_value.substr(start, end - start);

    if (!entry.empty()) {
      fs::path base(entry);
      for (const auto &name : names) {
        auto candidate = base / name;
        if (fs::exists(candidate)) {
          return fs::absolute(candidate).lexically_normal();
        }
      }
    }

    if (end == std::string::npos)
      break;
    start = end + 1;
  }

  return {};
}

#ifdef _WIN32
fs::path find_relative_to_ancestors(fs::path start, const fs::path &suffix) {
  while (!start.empty()) {
    auto candidate = fs::absolute(start / suffix).lexically_normal();
    if (fs::exists(candidate)) {
      return candidate;
    }

    auto parent = start.parent_path();
    if (parent == start) {
      break;
    }
    start = parent;
  }

  return {};
}

fs::path find_windows_bash(const fs::path &git_path) {
  auto git_dir = git_path.parent_path();

  // git-bash.exe launches a GUI window; for subprocess execution we want the
  // actual console shell, which Git for Windows provides at usr/bin/bash.exe.
  for (const auto &relative : {
         fs::path("usr") / "bin" / "bash.exe",
         fs::path("bin") / "bash.exe",
       }) {
    auto bash = find_relative_to_ancestors(git_dir, relative);
    if (!bash.empty()) {
      return bash;
    }
  }

  return {};
}
#endif

const fs::path &bash_path() {
  static const fs::path path = [] {
#ifdef _WIN32
    auto git_path = find_in_path({"git.exe", "git.cmd", "git.bat", "git"});
    if (git_path.empty()) {
      throw std::runtime_error("Git is not installed or not in PATH");
    }

    auto bash = find_windows_bash(git_path);
    if (bash.empty()) {
      throw std::runtime_error(
        fmt::format("Bash not found relative to Git at {}", git_path.string())
      );
    }
#else
    fs::path bash = "/bin/bash";
#endif

    if (!fs::exists(bash)) {
      throw std::runtime_error(
        fmt::format("Bash not found at {}", bash.string())
      );
    }

    return bash;
  }();

  return path;
}

std::runtime_error reproc_error(const std::string &context, int error) {
  return std::runtime_error(
    fmt::format("{}: {}", context, reproc_strerror(error))
  );
}

void split_url(
  const std::string &url,
  std::string &scheme_host_port,
  std::string &path
) {
  auto pos = url.find("://");
  if (pos == std::string::npos) {
    scheme_host_port = url;
    path = "/";
  } else {
    auto path_pos = url.find('/', pos + 3);
    if (path_pos != std::string::npos) {
      scheme_host_port = url.substr(0, path_pos); // "https://api.openai.com"
      path = url.substr(path_pos);                // "/v1/chat/completions"
    } else {
      scheme_host_port = url;
      path = "/";
    }
  }
}

constexpr int HTTP_CONNECT_TIMEOUT_SECONDS = 5;

void log_json(const nlohmann::json &j, const std::string &filename) {
  if (!fs::exists(LOG_DIR)) {
    std::error_code ec;
    fs::create_directories(LOG_DIR, ec);
    if (ec) {
      fmt::print(
        stderr,
        "Warning: Failed to create log directory {}: {}\n",
        LOG_DIR.string(),
        ec.message()
      );
      return;
    }
    std::ofstream(LOG_DIR.parent_path() / ".gitignore") << "*\n";
  }
  std::ofstream(LOG_DIR / filename) << j.dump(2);
}

struct Inbox {
  std::mutex mutex;
  std::condition_variable cv;
  std::deque<std::optional<std::string>> queue;
  bool stdin_started = false;
};

// Intentionally leaked so a detached stdin reader thread cannot touch a
// destroyed mutex/condition_variable during process teardown.
Inbox &inbox() {
  static auto *instance = new Inbox();
  return *instance;
}

std::atomic<uint64_t> BG_COUNTER{0};
constexpr size_t MAX_BG_PIDS = 64;
std::array<std::atomic<int>, MAX_BG_PIDS> BG_PID_SLOTS{};

void kill_process_tree(int pid) {
#ifdef _WIN32
  auto pid_str = std::to_string(pid);
  const char *argv[] = {
    "taskkill", "/F", "/T", "/PID", pid_str.c_str(), nullptr
  };
  reproc_options options{};
  options.redirect.in.type = REPROC_REDIRECT_DISCARD;
  options.redirect.out.type = REPROC_REDIRECT_DISCARD;
  options.redirect.err.type = REPROC_REDIRECT_DISCARD;
  reproc_t *killer = reproc_new();
  if (!killer)
    return;
  if (reproc_start(killer, argv, options) >= 0) {
    reproc_wait(killer, REPROC_INFINITE);
  }
  reproc_destroy(killer);
#else
  kill(-pid, SIGKILL);
#endif
}

void kill_all_background_jobs() {
  for (auto &slot : BG_PID_SLOTS) {
    int pid = slot.exchange(0, std::memory_order_acq_rel);
    if (pid > 0) {
      kill_process_tree(pid);
    }
  }
}

#ifdef _WIN32
HANDLE background_job_object() {
  static HANDLE job = []() -> HANDLE {
    HANDLE handle = CreateJobObjectW(nullptr, nullptr);
    if (!handle)
      return nullptr;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
    info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(
          handle, JobObjectExtendedLimitInformation, &info, sizeof(info)
        )) {
      CloseHandle(handle);
      return nullptr;
    }
    return handle;
  }();
  return job;
}

void assign_to_background_job(int pid) {
  HANDLE job = background_job_object();
  if (!job)
    return;
  HANDLE proc = OpenProcess(
    PROCESS_SET_QUOTA | PROCESS_TERMINATE, FALSE, static_cast<DWORD>(pid)
  );
  if (!proc)
    return;
  AssignProcessToJobObject(job, proc);
  CloseHandle(proc);
}
#else
void handle_termination_signal(int sig) {
  // Async-signal-safe: lock-free atomic reads and kill() only.
  for (auto &slot : BG_PID_SLOTS) {
    int pid = slot.exchange(0, std::memory_order_acq_rel);
    if (pid > 0) {
      kill(-pid, SIGKILL);
    }
  }
  signal(sig, SIG_DFL);
  raise(sig);
}
#endif

void register_background_pid(int pid) {
  static std::once_flag cleanup_flag;
  std::call_once(cleanup_flag, [] {
    std::atexit(kill_all_background_jobs);
#ifndef _WIN32
    struct sigaction sa{};
    sa.sa_handler = handle_termination_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
#endif
  });
#ifdef _WIN32
  assign_to_background_job(pid);
#endif
  for (auto &slot : BG_PID_SLOTS) {
    int expected = 0;
    if (slot.compare_exchange_strong(
          expected, pid, std::memory_order_acq_rel
        )) {
      return;
    }
  }
}

void unregister_background_pid(int pid) {
  for (auto &slot : BG_PID_SLOTS) {
    int expected = pid;
    if (slot.compare_exchange_strong(
          expected, 0, std::memory_order_acq_rel
        )) {
      return;
    }
  }
}

int start_bash_process(
  reproc_t *process,
  const std::string &bash,
  const std::string &command,
  reproc_options options
) {
#ifdef _WIN32
  const char *argv[] = {bash.c_str(), "-c", command.c_str(), nullptr};
  return reproc_start(process, argv, options);
#else
  // Put the child in its own session/process group so timeout/cleanup can kill
  // the whole process tree via kill(-pid, SIGKILL).
  options.fork = true;
  int r = reproc_start(process, nullptr, options);
  if (r == 0) {
    setsid();
    const char *argv[] = {bash.c_str(), "-c", command.c_str(), nullptr};
    execv(bash.c_str(), const_cast<char *const *>(argv));
    _exit(127);
  }
  return r;
#endif
}

std::string read_tail(const std::string &path, std::streamoff max_bytes = 2000) {
  std::ifstream file(path, std::ios::binary | std::ios::ate);
  if (!file.is_open())
    return {};
  auto size = file.tellg();
  if (size <= 0)
    return {};
  auto start = size > max_bytes ? size - max_bytes : std::streamoff{0};
  file.seekg(start);
  std::string buffer(static_cast<size_t>(size - start), '\0');
  file.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
  buffer.resize(static_cast<size_t>(file.gcount()));
  return buffer;
}

fs::path make_background_log_path() {
  auto count = ++BG_COUNTER;
  auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  return fs::temp_directory_path() /
         fmt::format("bg-{}-{}.log", stamp, count);
}

} // namespace

namespace utils {

std::string strip(std::string value) {
  constexpr auto whitespace = " \t\n\r\f\v";
  auto start = value.find_first_not_of(whitespace);
  if (start == std::string::npos)
    return {};

  auto end = value.find_last_not_of(whitespace);
  return value.substr(start, end - start + 1);
}

void load_dotenv(const fs::path &dotenv_path) {
  std::ifstream dotenv(dotenv_path);
  if (!dotenv.is_open())
    return;

  std::string line;
  while (std::getline(dotenv, line)) {
    // trim trailing \r (Windows line endings)
    if (!line.empty() && line.back() == '\r')
      line.pop_back();

    // skip empty lines and comments
    if (line.empty() || line[0] == '#')
      continue;

    auto eq = line.find('=');
    if (eq == std::string::npos)
      continue;

    auto key = line.substr(0, eq);
    auto value = line.substr(eq + 1);

    // strip optional quotes
    if (value.size() >= 2 &&
        ((value.front() == '"' && value.back() == '"') ||
         (value.front() == '\'' && value.back() == '\''))) {
      value = value.substr(1, value.size() - 2);
    }

    // don't overwrite existing environment variables
#ifdef _WIN32
    size_t len = 0;
    getenv_s(&len, nullptr, 0, key.c_str());
    if (len == 0) {
      _putenv_s(key.c_str(), value.c_str());
    }
#else
    setenv(key.c_str(), value.c_str(), 0);
#endif
  }
}

std::pair<std::string, int> bash_command(
  const std::string &command,
  fs::path cwd,
  int timeout
) {
  auto bash = bash_path().string();
  auto cwd_string = cwd.string();

  reproc_options options{};
  options.working_directory = cwd_string.c_str();
  options.redirect.in.type = REPROC_REDIRECT_DISCARD;
  options.redirect.out.type = REPROC_REDIRECT_PIPE;
  options.redirect.err.type = REPROC_REDIRECT_STDOUT;
  if (timeout >= 0) {
    options.deadline = timeout * 1000;
  }

  reproc_t *process = reproc_new();
  if (!process) {
    throw std::runtime_error("Failed to allocate process");
  }

  char *output = nullptr;
  int exit_status = -1;

  auto cleanup = [&] {
    reproc_destroy(process);
    reproc_free(output);
  };

  int r = start_bash_process(process, bash, command, options);
  if (r < 0) {
    cleanup();
    throw reproc_error(fmt::format("Failed to start '{}'", bash), r);
  }

  int pid = reproc_pid(process);
  auto sink = reproc_sink_string(&output);
  r = reproc_drain(process, sink, REPROC_SINK_NULL);
  if (r < 0) {
    kill_process_tree(pid);
    reproc_wait(process, REPROC_INFINITE);
    if (r == REPROC_ETIMEDOUT) {
      auto partial_output = std::string(output ? output : "");
      cleanup();
      throw std::runtime_error(
        fmt::format(
          "Command timed out after {} seconds: {}\n{}",
          timeout,
          command,
          partial_output
        )
      );
    }

    cleanup();
    throw reproc_error(
      fmt::format("Failed to read output for '{}'", command), r
    );
  }

  exit_status = reproc_wait(process, REPROC_INFINITE);
  if (exit_status < 0) {
    cleanup();
    throw reproc_error(
      fmt::format("Failed to wait for '{}'", command), exit_status
    );
  }

  std::string result = output ? output : "";
  cleanup();
  return {result, exit_status};
}

void push_notification(std::string message) {
  auto &box = inbox();
  {
    std::lock_guard<std::mutex> lock(box.mutex);
    box.queue.emplace_back(std::move(message));
  }
  box.cv.notify_one();
}

std::optional<std::string> next_input(const std::string &prompt) {
  auto &box = inbox();
  std::unique_lock<std::mutex> lock(box.mutex);
  if (!box.stdin_started) {
    box.stdin_started = true;
    std::thread([&box] {
      std::string line;
      while (std::getline(std::cin, line)) {
        if (!line.empty() && line.back() == '\r') {
          line.pop_back();
        }
        {
          std::lock_guard<std::mutex> inner(box.mutex);
          box.queue.emplace_back(std::move(line));
        }
        box.cv.notify_one();
      }
      {
        std::lock_guard<std::mutex> inner(box.mutex);
        box.queue.emplace_back(std::nullopt);
      }
      box.cv.notify_one();
    }).detach();
  }

  if (!prompt.empty() && box.queue.empty()) {
    fmt::print("{}", prompt);
    std::fflush(stdout);
  }
  box.cv.wait(lock, [&box] { return !box.queue.empty(); });
  auto item = std::move(box.queue.front());
  box.queue.pop_front();
  return item;
}

BackgroundProcess bash_background(
  const std::string &command,
  fs::path cwd,
  std::function<void(const BackgroundResult &)> on_exit,
  int timeout
) {
  auto bash = bash_path().string();
  auto cwd_string = cwd.string();
  auto log_fs_path = make_background_log_path();
  auto log_native = log_fs_path.string();
  auto log_path = log_fs_path.generic_string();

  reproc_t *process = reproc_new();
  if (!process) {
    throw std::runtime_error("Failed to allocate process");
  }

  reproc_options options{};
  options.working_directory = cwd_string.c_str();
  options.redirect.in.type = REPROC_REDIRECT_DISCARD;
  options.redirect.path = log_native.c_str();
  if (timeout >= 0) {
    options.deadline = timeout * 1000;
  }

  int r = start_bash_process(process, bash, command, options);
  if (r < 0) {
    reproc_destroy(process);
    throw reproc_error(fmt::format("Failed to start '{}'", bash), r);
  }

  int pid = reproc_pid(process);
  register_background_pid(pid);

#ifdef _WIN32
  auto stop_command = fmt::format("taskkill //F //T //PID {}", pid);
#else
  auto stop_command = fmt::format("kill -TERM -{}", pid);
#endif

  std::thread([process,
               pid,
               command,
               log_path,
               timeout,
               on_exit = std::move(on_exit)] {
    auto started = std::chrono::steady_clock::now();
    int wait_timeout = timeout >= 0 ? REPROC_DEADLINE : REPROC_INFINITE;
    int status = reproc_wait(process, wait_timeout);
    bool timed_out = status == REPROC_ETIMEDOUT;
    if (timed_out) {
      kill_process_tree(pid);
      reproc_wait(process, REPROC_INFINITE);
    }
    reproc_destroy(process);
    unregister_background_pid(pid);

    auto elapsed = std::chrono::duration<double>(
                     std::chrono::steady_clock::now() - started
    )
                     .count();
    BackgroundResult result;
    result.pid = pid;
    result.command = command;
    result.log_path = log_path;
    if (!timed_out && status >= 0) {
      result.returncode = status;
    }
    result.timed_out = timed_out;
    result.elapsed_seconds = elapsed;
    result.tail = read_tail(log_path);

    if (on_exit) {
      on_exit(result);
    }
  }).detach();

  return BackgroundProcess{pid, log_path, stop_command};
}

nlohmann::json post_json(
  const std::string &url,
  const std::string &bearer,
  const nlohmann::json &payload
) {
  static uint64_t request_counter = 0;
  uint64_t request_id = ++request_counter;
  log_json(payload, fmt::format("{}_request.json", request_id));
  std::string scheme_host_port, path;
  split_url(url, scheme_host_port, path);
  httplib::Client cli(scheme_host_port);
  cli.set_connection_timeout(HTTP_CONNECT_TIMEOUT_SECONDS);
  httplib::Headers headers{
    {"Authorization", "Bearer " + bearer},
    {"Content-Type", "application/json"},
  };
  httplib::Result response = cli.Post(
    path, headers, payload.dump(), "application/json"
  );
  if (!response) {
    throw std::runtime_error(
      fmt::format(
        "HTTP POST {} failed: {}", url, httplib::to_string(response.error())
      )
    );
  }

  if (response->status != 200) {
    std::string error_message;
    try {
      auto error = nlohmann::json::parse(response->body);
      log_json(error, fmt::format("{}_response.json", request_id));
      error_message = fmt::format(
        "HTTP POST {} failed with status {}:\n{}",
        url,
        response->status,
        error.dump(2)
      );
    } catch (const std::exception &) {
      error_message = fmt::format(
        "HTTP POST {} failed with status {}: {}",
        url,
        response->status,
        response->body
      );
      // Fall back to raw body if JSON parsing fails
    }
    throw std::runtime_error(error_message);
  }
  try {
    auto result = nlohmann::json::parse(response->body);
    log_json(result, fmt::format("{}_response.json", request_id));
    return result;
  } catch (const std::exception &e) {
    throw std::runtime_error(
      fmt::format("Failed to parse JSON response from {}: {}", url, e.what())
    );
  }
}

} // namespace utils
