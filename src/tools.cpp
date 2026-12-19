#include "tools.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <fstream>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "utils.hpp"

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace tools {

fs::path working_directory;

namespace {

constexpr size_t DEFAULT_MAX_LINES = 2000;
constexpr size_t DEFAULT_MAX_BYTES = 50 * 1024;
std::atomic<uint64_t> LOG_COUNTER{0};

struct ToolError : std::runtime_error {
  using std::runtime_error::runtime_error;
};

struct TruncationResult {
  std::string content;
  bool truncated = false;
  bool truncated_by_bytes = false;
  size_t total_lines = 0;
  size_t output_lines = 0;
  size_t output_bytes = 0;
  bool last_line_partial = false;
  bool first_line_exceeds_limit = false;
};

fs::path resolve_path(std::string path) {
  if (!path.empty() && path.front() == '@') {
    path.erase(path.begin());
  }
  if (!path.empty() && path.front() == '~' &&
      (path.size() == 1 || path[1] == '/' || path[1] == '\\')) {
#ifdef _WIN32
    const char *home = std::getenv("USERPROFILE");
#else
    const char *home = std::getenv("HOME");
#endif
    if (home && *home) {
      path = std::string(home) + path.substr(1);
    }
  }
  fs::path p(path);
  if (p.is_absolute()) {
    return p.lexically_normal();
  }
  return fs::absolute(working_directory / p).lexically_normal();
}

std::string format_size(size_t bytes) {
  if (bytes < 1024) {
    return fmt::format("{}B", bytes);
  }
  if (bytes < 1024 * 1024) {
    return fmt::format("{:.1f}KB", static_cast<double>(bytes) / 1024.0);
  }
  return fmt::format(
    "{:.1f}MB", static_cast<double>(bytes) / (1024.0 * 1024.0)
  );
}

std::vector<std::string> split_lines(const std::string &text) {
  std::vector<std::string> lines;
  size_t start = 0;
  while (true) {
    auto pos = text.find('\n', start);
    if (pos == std::string::npos) {
      lines.push_back(text.substr(start));
      break;
    }
    lines.push_back(text.substr(start, pos - start));
    start = pos + 1;
  }
  return lines;
}

std::string join_lines(
  const std::vector<std::string> &lines,
  size_t start,
  size_t end
) {
  std::string out;
  for (size_t i = start; i < end; ++i) {
    if (i > start)
      out.push_back('\n');
    out += lines[i];
  }
  return out;
}

std::string truncate_utf8_from_end(const std::string &text, size_t max_bytes) {
  if (text.size() <= max_bytes) {
    return text;
  }
  size_t start = text.size() - max_bytes;
  while (start < text.size() &&
         (static_cast<unsigned char>(text[start]) & 0xC0) == 0x80) {
    ++start;
  }
  return text.substr(start);
}

TruncationResult truncate_head(const std::string &content) {
  auto lines = split_lines(content);
  TruncationResult res;
  res.total_lines = lines.size();

  if (lines.size() <= DEFAULT_MAX_LINES && content.size() <= DEFAULT_MAX_BYTES) {
    res.content = content;
    res.output_lines = lines.size();
    res.output_bytes = content.size();
    return res;
  }

  res.truncated = true;
  if (lines[0].size() > DEFAULT_MAX_BYTES) {
    res.truncated_by_bytes = true;
    res.first_line_exceeds_limit = true;
    return res;
  }

  size_t limit = std::min(lines.size(), DEFAULT_MAX_LINES);
  size_t bytes = 0;
  size_t count = 0;
  for (size_t i = 0; i < limit; ++i) {
    size_t line_bytes = lines[i].size() + (i > 0 ? 1 : 0);
    if (bytes + line_bytes > DEFAULT_MAX_BYTES) {
      res.truncated_by_bytes = true;
      break;
    }
    bytes += line_bytes;
    ++count;
  }

  res.content = join_lines(lines, 0, count);
  res.output_lines = count;
  res.output_bytes = res.content.size();
  return res;
}

TruncationResult truncate_tail(const std::string &content) {
  auto lines = split_lines(content);
  TruncationResult res;
  res.total_lines = lines.size();

  if (lines.size() <= DEFAULT_MAX_LINES && content.size() <= DEFAULT_MAX_BYTES) {
    res.content = content;
    res.output_lines = lines.size();
    res.output_bytes = content.size();
    return res;
  }

  res.truncated = true;
  std::vector<std::string> kept;
  size_t bytes = 0;
  for (size_t idx = lines.size(); idx-- > 0;) {
    if (kept.size() >= DEFAULT_MAX_LINES) {
      break;
    }
    size_t line_bytes = lines[idx].size() + (kept.empty() ? 0 : 1);
    if (bytes + line_bytes > DEFAULT_MAX_BYTES) {
      res.truncated_by_bytes = true;
      if (kept.empty()) {
        auto partial = truncate_utf8_from_end(lines[idx], DEFAULT_MAX_BYTES);
        bytes = partial.size();
        kept.push_back(std::move(partial));
        res.last_line_partial = true;
      }
      break;
    }
    kept.push_back(lines[idx]);
    bytes += line_bytes;
  }

  std::reverse(kept.begin(), kept.end());
  res.content = join_lines(kept, 0, kept.size());
  res.output_lines = kept.size();
  res.output_bytes = res.content.size();
  return res;
}

std::string read_file_bytes(const fs::path &path) {
  std::ifstream file(path, std::ios::binary);
  if (!file.is_open()) {
    throw ToolError(fmt::format("Failed to open file: {}", path.string()));
  }
  std::ostringstream ss;
  ss << file.rdbuf();
  return ss.str();
}

void write_file_bytes(const fs::path &path, const std::string &data) {
  std::ofstream file(path, std::ios::binary | std::ios::trunc);
  if (!file.is_open()) {
    throw ToolError(fmt::format("Failed to write file: {}", path.string()));
  }
  file.write(data.data(), static_cast<std::streamsize>(data.size()));
  if (!file) {
    throw ToolError(fmt::format("Failed to write file: {}", path.string()));
  }
}

std::string normalize_to_lf(const std::string &text) {
  std::string out;
  out.reserve(text.size());
  for (size_t i = 0; i < text.size(); ++i) {
    if (text[i] == '\r') {
      out.push_back('\n');
      if (i + 1 < text.size() && text[i + 1] == '\n') {
        ++i;
      }
    } else {
      out.push_back(text[i]);
    }
  }
  return out;
}

bool prefers_crlf(const std::string &content) {
  auto crlf = content.find("\r\n");
  auto lf = content.find('\n');
  return lf == std::string::npos ? false : (crlf != std::string::npos && crlf < lf);
}

std::string restore_line_endings(const std::string &text, bool crlf) {
  if (!crlf) {
    return text;
  }
  std::string out;
  out.reserve(text.size() + 64);
  for (char c : text) {
    if (c == '\n') {
      out += "\r\n";
    } else {
      out.push_back(c);
    }
  }
  return out;
}

std::string format_bash_output(const std::string &output) {
  auto truncation = truncate_tail(output);
  std::string output_text =
    truncation.content.empty() ? "(no output)" : truncation.content;
  if (!truncation.truncated) {
    return output_text;
  }

  auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  auto temp_path = fs::temp_directory_path() /
                   fmt::format("bash-{}-{}.log", stamp, ++LOG_COUNTER);
  write_file_bytes(temp_path, output);
  auto temp_str = temp_path.generic_string();

  size_t start_line = truncation.total_lines - truncation.output_lines + 1;
  size_t end_line = truncation.total_lines;

  if (truncation.last_line_partial) {
    auto last_nl = output.rfind('\n');
    size_t last_line_size =
      last_nl == std::string::npos ? output.size() : output.size() - last_nl - 1;
    output_text += fmt::format(
      "\n\n[Showing last {} of line {} (line is {}). Full output: {}]",
      format_size(truncation.output_bytes),
      end_line,
      format_size(last_line_size),
      temp_str
    );
  } else if (!truncation.truncated_by_bytes) {
    output_text += fmt::format(
      "\n\n[Showing lines {}-{} of {}. Full output: {}]",
      start_line,
      end_line,
      truncation.total_lines,
      temp_str
    );
  } else {
    output_text += fmt::format(
      "\n\n[Showing lines {}-{} of {} ({} limit). Full output: {}]",
      start_line,
      end_line,
      truncation.total_lines,
      format_size(DEFAULT_MAX_BYTES),
      temp_str
    );
  }
  return output_text;
}

std::string tool_read(const json &params) {
  if (!params.contains("path") || !params["path"].is_string()) {
    throw ToolError("Missing required string parameter: path");
  }
  auto path = params["path"].get<std::string>();
  std::optional<int> offset;
  if (params.contains("offset") && !params["offset"].is_null()) {
    offset = params["offset"].get<int>();
  }
  std::optional<int> limit;
  if (params.contains("limit") && !params["limit"].is_null()) {
    limit = params["limit"].get<int>();
  }

  auto text_content = normalize_to_lf(read_file_bytes(resolve_path(path)));
  auto all_lines = split_lines(text_content);
  size_t start_line =
    (offset && *offset > 1) ? static_cast<size_t>(*offset - 1) : 0;
  size_t start_line_display = start_line + 1;

  if (start_line >= all_lines.size()) {
    throw ToolError(
      fmt::format(
        "Offset {} is beyond end of file ({} lines total)",
        offset.value_or(1),
        all_lines.size()
      )
    );
  }

  std::string selected_content;
  std::optional<size_t> user_limited_lines;
  if (limit) {
    size_t count = *limit > 0 ? static_cast<size_t>(*limit) : 0;
    size_t end_line = std::min(start_line + count, all_lines.size());
    selected_content = join_lines(all_lines, start_line, end_line);
    user_limited_lines = end_line - start_line;
  } else {
    selected_content = join_lines(all_lines, start_line, all_lines.size());
  }

  auto truncation = truncate_head(selected_content);
  if (truncation.first_line_exceeds_limit) {
    return fmt::format(
      "[Line {} is {}, exceeds {} limit. Use bash: sed -n '{}p' {} | head -c {}]",
      start_line_display,
      format_size(all_lines[start_line].size()),
      format_size(DEFAULT_MAX_BYTES),
      start_line_display,
      path,
      DEFAULT_MAX_BYTES
    );
  }

  if (truncation.truncated) {
    size_t end_line_display = start_line_display + truncation.output_lines - 1;
    size_t next_offset = end_line_display + 1;
    std::string output_text = truncation.content;
    if (!truncation.truncated_by_bytes) {
      output_text += fmt::format(
        "\n\n[Showing lines {}-{} of {}. Use offset={} to continue.]",
        start_line_display,
        end_line_display,
        all_lines.size(),
        next_offset
      );
    } else {
      output_text += fmt::format(
        "\n\n[Showing lines {}-{} of {} ({} limit). Use offset={} to continue.]",
        start_line_display,
        end_line_display,
        all_lines.size(),
        format_size(DEFAULT_MAX_BYTES),
        next_offset
      );
    }
    return output_text;
  }

  if (user_limited_lines && start_line + *user_limited_lines < all_lines.size()) {
    size_t remaining = all_lines.size() - (start_line + *user_limited_lines);
    size_t next_offset = start_line + *user_limited_lines + 1;
    return truncation.content +
           fmt::format(
             "\n\n[{} more lines in file. Use offset={} to continue.]",
             remaining,
             next_offset
           );
  }

  return truncation.content;
}

void notify_background_exit(const utils::BackgroundResult &result, int timeout) {
  std::string status =
    result.timed_out
      ? fmt::format("was killed at its {}s timeout", timeout)
      : fmt::format("exited with code {}", result.returncode.value_or(-1));
  auto header = fmt::format(
    "[Background process {} ({}) {} after {:.0f}s. Full output: {}]",
    result.pid,
    result.command,
    status,
    result.elapsed_seconds,
    result.log_path
  );
  fmt::print("\n🔔 {}\n", header);
  std::fflush(stdout);
  auto tail = utils::strip(result.tail);
  utils::push_notification(
    fmt::format("{}\n\n{}", header, tail.empty() ? "(no output)" : tail)
  );
}

std::string tool_bash(const json &params) {
  if (!params.contains("command") || !params["command"].is_string()) {
    throw ToolError("Missing required string parameter: command");
  }
  auto command = params["command"].get<std::string>();
  int timeout = -1;
  if (params.contains("timeout") && !params["timeout"].is_null()) {
    timeout = params["timeout"].get<int>();
  }
  bool background = false;
  if (params.contains("background") && !params["background"].is_null()) {
    background = params["background"].get<bool>();
  }

  if (!fs::exists(working_directory)) {
    throw ToolError(
      fmt::format(
        "Working directory does not exist: {}\nCannot execute bash commands.",
        working_directory.string()
      )
    );
  }

  if (background) {
    auto job = utils::bash_background(
      command,
      working_directory,
      [timeout](const utils::BackgroundResult &result) {
        notify_background_exit(result, timeout);
      },
      timeout
    );
    return fmt::format(
      "Started background process {} ({}).\n"
      "Output: {}\n"
      "Stop it with: {}\n"
      "You will receive a message when it exits or times out.",
      job.pid,
      command,
      job.log_path,
      job.stop_command
    );
  }

  auto [output, returncode] =
    utils::bash_command(command, working_directory, timeout);
  auto output_text = format_bash_output(output);
  if (returncode != 0) {
    throw ToolError(
      fmt::format("{}\n\nCommand exited with code {}", output_text, returncode)
    );
  }
  return output_text;
}

std::string tool_edit(const json &params) {
  if (!params.contains("path") || !params["path"].is_string() ||
      !params.contains("oldText") || !params["oldText"].is_string() ||
      !params.contains("newText") || !params["newText"].is_string()) {
    throw ToolError("Missing required string parameters: path, oldText, newText");
  }
  auto path = params["path"].get<std::string>();
  auto old_text = params["oldText"].get<std::string>();
  auto new_text = params["newText"].get<std::string>();

  auto abs_path = resolve_path(path);
  if (!fs::exists(abs_path)) {
    throw ToolError(fmt::format("File not found: {}", path));
  }

  auto raw_content = read_file_bytes(abs_path);
  std::string bom;
  if (raw_content.rfind("\xEF\xBB\xBF", 0) == 0) {
    bom = "\xEF\xBB\xBF";
    raw_content.erase(0, 3);
  }

  bool crlf = prefers_crlf(raw_content);
  auto normalized_content = normalize_to_lf(raw_content);
  auto normalized_old = normalize_to_lf(old_text);
  auto normalized_new = normalize_to_lf(new_text);

  if (normalized_old.empty()) {
    throw ToolError("oldText must not be empty");
  }

  auto replace_all = [](std::string &s, const char *from, const char *to) {
    size_t from_len = std::char_traits<char>::length(from);
    size_t to_len = std::char_traits<char>::length(to);
    size_t p = 0;
    while ((p = s.find(from, p)) != std::string::npos) {
      s.replace(p, from_len, to, to_len);
      p += to_len;
    }
  };
  auto normalize_fuzzy = [&](const std::string &text) {
    auto lines = split_lines(text);
    for (auto &line : lines) {
      while (!line.empty() &&
             (line.back() == ' ' || line.back() == '\t' || line.back() == '\r')) {
        line.pop_back();
      }
    }
    auto joined = join_lines(lines, 0, lines.size());
    for (const char *sq : {"\xE2\x80\x98", "\xE2\x80\x99", "\xE2\x80\x9A", "\xE2\x80\x9B"}) {
      replace_all(joined, sq, "'");
    }
    for (const char *dq : {"\xE2\x80\x9C", "\xE2\x80\x9D", "\xE2\x80\x9E", "\xE2\x80\x9F"}) {
      replace_all(joined, dq, "\"");
    }
    for (const char *dash : {
           "\xE2\x80\x90",
           "\xE2\x80\x91",
           "\xE2\x80\x92",
           "\xE2\x80\x93",
           "\xE2\x80\x94",
           "\xE2\x80\x95",
           "\xE2\x88\x92",
         }) {
      replace_all(joined, dash, "-");
    }
    for (const char *sp : {
           "\xC2\xA0",
           "\xE2\x80\x82",
           "\xE2\x80\x83",
           "\xE2\x80\x84",
           "\xE2\x80\x85",
           "\xE2\x80\x86",
           "\xE2\x80\x87",
           "\xE2\x80\x88",
           "\xE2\x80\x89",
           "\xE2\x80\x8A",
           "\xE2\x80\xAF",
           "\xE2\x81\x9F",
           "\xE3\x80\x80",
         }) {
      replace_all(joined, sp, " ");
    }
    return joined;
  };

  auto fuzzy_content = normalize_fuzzy(normalized_content);
  auto fuzzy_old = normalize_fuzzy(normalized_old);

  std::string base_content = normalized_content;
  size_t match_index = normalized_content.find(normalized_old);
  size_t match_len = normalized_old.size();
  if (match_index == std::string::npos) {
    match_index = fuzzy_content.find(fuzzy_old);
    if (match_index == std::string::npos) {
      throw ToolError(
        fmt::format(
          "Could not find the exact text in {}. The old text must match "
          "exactly including all whitespace and newlines.",
          path
        )
      );
    }
    base_content = fuzzy_content;
    match_len = fuzzy_old.size();
  }

  size_t occurrences = 0;
  size_t pos = 0;
  while ((pos = fuzzy_content.find(fuzzy_old, pos)) != std::string::npos) {
    ++occurrences;
    pos += fuzzy_old.size();
  }
  if (occurrences > 1) {
    throw ToolError(
      fmt::format(
        "Found {} occurrences of the text in {}. The text must be unique. "
        "Please provide more context to make it unique.",
        occurrences,
        path
      )
    );
  }

  std::string updated = base_content.substr(0, match_index) + normalized_new +
                        base_content.substr(match_index + match_len);
  if (updated == base_content) {
    throw ToolError(
      fmt::format(
        "No changes made to {}. The replacement produced identical content.",
        path
      )
    );
  }

  write_file_bytes(abs_path, bom + restore_line_endings(updated, crlf));
  return fmt::format("Successfully replaced text in {}.", path);
}

std::string tool_write(const json &params) {
  if (!params.contains("path") || !params["path"].is_string() ||
      !params.contains("content") || !params["content"].is_string()) {
    throw ToolError("Missing required string parameters: path, content");
  }
  auto path = params["path"].get<std::string>();
  auto content = params["content"].get<std::string>();

  auto abs_path = resolve_path(path);
  auto dir = abs_path.parent_path();
  if (!dir.empty()) {
    fs::create_directories(dir);
  }
  write_file_bytes(abs_path, content);
  return fmt::format("Successfully wrote {} bytes to {}", content.size(), path);
}

std::string format_arg(const json &value, size_t max_len = 120) {
  auto formatted = value.dump();
  if (formatted.size() > max_len) {
    formatted = formatted.substr(0, max_len - 3) + "...";
  }
  return formatted;
}

void pretty_print_tool_call(const std::string &name, const json &params) {
  if (name == "bash" && params.contains("command") &&
      params["command"].is_string()) {
    auto pretty = fmt::format("$ {}", params["command"].get<std::string>());
    if (params.contains("timeout") && !params["timeout"].is_null()) {
      pretty += fmt::format(" ({}s timeout)", params["timeout"].get<int>());
    }
    if (params.contains("background") && params["background"].is_boolean() &&
        params["background"].get<bool>()) {
      pretty += " [background]";
    }
    fmt::print("🦾 {}\n", pretty);
    std::fflush(stdout);
    return;
  }

  std::string pretty_args;
  bool first = true;
  for (const auto &[key, val] : params.items()) {
    if (!first) {
      pretty_args += ", ";
    }
    first = false;
    pretty_args += fmt::format("{}={}", key, format_arg(val));
  }
  fmt::print("🦾 {}({})\n", name, pretty_args);
  std::fflush(stdout);
}

} // namespace

std::string call_tool(const std::string &name, const std::string &arguments) {
  json params;
  try {
    params = json::parse(arguments);
  } catch (const std::exception &error) {
    return fmt::format(
      "[failed to decode arguments JSON for {}: {}]", name, error.what()
    );
  }

  if (!params.is_object()) {
    return fmt::format(
      "[invalid arguments for {}: expected a JSON object]", name
    );
  }

  pretty_print_tool_call(name, params);

  try {
    if (name == "read") {
      return tool_read(params);
    }
    if (name == "bash") {
      return tool_bash(params);
    }
    if (name == "edit") {
      return tool_edit(params);
    }
    if (name == "write") {
      return tool_write(params);
    }
    return fmt::format("[unknown tool: {}]", name);
  } catch (const ToolError &error) {
    return fmt::format("[{}]", error.what());
  } catch (const std::exception &error) {
    return fmt::format("[failed to execute {}: {}]", name, error.what());
  }
}

} // namespace tools
