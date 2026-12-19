#pragma once

#include <filesystem>
#include <string>

namespace tools {

extern std::filesystem::path working_directory;

/// Pretty-print and execute a tool call from its JSON arguments string.
/// Errors are returned as `[error message]` strings for the model.
std::string call_tool(const std::string &name, const std::string &arguments);

} // namespace tools
