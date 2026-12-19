#pragma once

#include <filesystem>
#include <functional>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <utility>

namespace utils {

/// Trim leading and trailing ASCII whitespace from a string.
std::string strip(std::string value);

/// Load KEY=VALUE pairs from a .env file without overwriting existing
/// environment variables.
///
/// Missing files are ignored.
void load_dotenv(const std::filesystem::path &dotenv_path);

/// Execute `bash -c <command>` in `cwd` and return combined stdout/stderr with
/// the process exit code.
///
/// @param timeout Timeout in seconds. Pass a negative value to wait forever.
/// @throws std::runtime_error If bash cannot be located, the process cannot be
/// started, its output cannot be collected, waiting fails, or the timeout
/// expires.
std::pair<std::string, int> bash_command(
  const std::string &command,
  std::filesystem::path cwd,
  int timeout = -1
);

struct BackgroundProcess {
  int pid = 0;
  std::string log_path;
  std::string stop_command;
};

struct BackgroundResult {
  int pid = 0;
  std::string command;
  std::string log_path;
  std::optional<int> returncode;
  bool timed_out = false;
  double elapsed_seconds = 0.0;
  std::string tail;
};

/// Enqueue a harness notification to be returned by `next_input`.
void push_notification(std::string message);

/// Wait for a typed stdin line or a pushed notification, whichever arrives
/// first. Returns `std::nullopt` on stdin EOF.
std::optional<std::string> next_input(const std::string &prompt = "");

/// Start `bash -c <command>` in the background in `cwd` and invoke `on_exit`
/// from a watcher thread when it finishes or times out.
///
/// @param timeout Timeout in seconds. Pass a negative value for no timeout.
/// @throws std::runtime_error If bash cannot be located or the process cannot
/// be started.
BackgroundProcess bash_background(
  const std::string &command,
  std::filesystem::path cwd,
  std::function<void(const BackgroundResult &)> on_exit,
  int timeout = -1
);


/// POST a JSON payload with bearer authentication and parse the JSON response.
///
/// @throws std::runtime_error If the HTTP request fails, the response status is
/// not 200, or the response body is not valid JSON.
nlohmann::json post_json(
  const std::string &url,
  const std::string &bearer,
  const nlohmann::json &payload
);

} // namespace utils
