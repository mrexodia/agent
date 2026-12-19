#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <string>

#include <args.hpp>
#include <fmt/chrono.h>
#include <fmt/format.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#include "constants.hpp"
#include "tools.hpp"
#include "utils.hpp"

using json = nlohmann::json;

#ifndef DOTENV
#error Missing DOTENV preprocessor definition.
#endif

struct Arguments : ArgumentParser {
  std::string model;
  std::filesystem::path cwd = std::filesystem::current_path();

  Arguments(int argc, char **argv, const char *default_model)
      : ArgumentParser("Agent CLI"), model(default_model) {
    addString(
      "--model", model, "Model to use for the agent (default: " + model + ")"
    );
    std::string cwd_str;
    addString(
      "--cwd", cwd_str, "Working directory (default: current directory)"
    );
    parseOrExit(argc, argv, "--help");
    if (!cwd_str.empty()) {
      cwd = cwd_str;
    }
  }
};

static std::string get_string_field(const json &obj, const char *key) {
  auto it = obj.find(key);
  if (it != obj.end() && it->is_string()) {
    return it->get<std::string>();
  }
  return {};
}

static int run(int argc, char **argv) {
#ifdef _WIN32
  SetConsoleOutputCP(CP_UTF8);
  SetConsoleCP(CP_UTF8);
#endif
  utils::load_dotenv(DOTENV);

  const char *default_model = std::getenv("OPENAI_MODEL");
  if (!default_model || !*default_model) {
    default_model = "openai/gpt-oss-20b";
  }

  Arguments args(argc, argv, default_model);
  tools::working_directory = std::filesystem::absolute(args.cwd).lexically_normal();

  auto OPENAI_BASE_URL = std::getenv("OPENAI_BASE_URL");
  if (!OPENAI_BASE_URL || !*OPENAI_BASE_URL) {
    fmt::print("OPENAI_BASE_URL environment variable is not set\n");
    return 1;
  }

  auto OPENAI_API_KEY = std::getenv("OPENAI_API_KEY");
  if (!OPENAI_API_KEY || !*OPENAI_API_KEY) {
    fmt::print("OPENAI_API_KEY environment variable is not set\n");
    return 1;
  }

  auto now = std::chrono::system_clock::now();
  auto system_prompt = fmt::format(
    "{}\nDate: {:%Y-%m-%d}\nWorking directory: {}\n",
    constants::SYSTEM_PROMPT,
    now,
    tools::working_directory.string()
  );

  auto messages = json::array();
  messages.push_back({
    {"role", "system"},
    {"content", system_prompt},
  });

  while (auto query = utils::next_input("😎 ")) {
    size_t turn_start = messages.size();
    messages.push_back({
      {"role", "user"},
      {"content", *query},
    });

    while (true) {
      json response;
      try {
        response = utils::post_json(
          std::string(OPENAI_BASE_URL) + "/chat/completions",
          OPENAI_API_KEY,
          {
            {"model", args.model},
            {"messages", messages},
            {"tools", constants::TOOL_DEFINITIONS},
            {"cache_prompt", true},
          }
        );
        if (!response.contains("choices") || !response["choices"].is_array() ||
            response["choices"].empty() ||
            !response["choices"][0].contains("message")) {
          throw std::runtime_error(
            fmt::format("Unexpected response without choices: {}", response.dump())
          );
        }
      } catch (const std::exception &error) {
        fmt::print("❌ {}\n\n", error.what());
        std::fflush(stdout);
        if (messages.size() == turn_start + 1) {
          messages.erase(messages.end() - 1);
        }
        break;
      }

      const auto &message = response["choices"][0]["message"];
      messages.push_back(message);

      auto reasoning = utils::strip(get_string_field(message, "reasoning"));
      if (reasoning.empty()) {
        reasoning = utils::strip(get_string_field(message, "reasoning_content"));
      }
      if (!reasoning.empty()) {
        fmt::print("💭 [{}]\n", reasoning);
      }

      auto content = utils::strip(get_string_field(message, "content"));
      if (!content.empty()) {
        fmt::print("🤖 {}\n", content);
      }

      const json empty_calls = json::array();
      const auto &tool_calls =
        (message.contains("tool_calls") && message["tool_calls"].is_array())
          ? message["tool_calls"]
          : empty_calls;

      for (const auto &tool_call : tool_calls) {
        const auto &function = tool_call.at("function");
        auto result = tools::call_tool(
          function.at("name").get<std::string>(),
          function.at("arguments").get<std::string>()
        );
        messages.push_back({
          {"role", "tool"},
          {"content", result},
          {"tool_call_id", tool_call.at("id")},
        });
      }

      if (response.contains("usage") && response["usage"].is_object()) {
        const auto &usage = response["usage"];
        if (usage.contains("total_tokens") &&
            usage["total_tokens"].is_number()) {
          double total_tokens = usage["total_tokens"].get<double>();
          if (total_tokens > 0) {
            fmt::print("📊 {:.1f}k tokens\n", total_tokens / 1000.0);
          }
        }
      }
      std::fflush(stdout);

      if (tool_calls.empty()) {
        fmt::print("\n");
        std::fflush(stdout);
        break;
      }
    }
  }

  fmt::print("\n");
  return EXIT_SUCCESS;
}

int main(int argc, char **argv) {
  try {
    return run(argc, argv);
  } catch (const std::exception &e) {
    puts(e.what());
    return EXIT_FAILURE;
  }
}
