#pragma once

#include <nlohmann/json.hpp>
#include <string>

namespace constants {

static inline const std::string SYSTEM_PROMPT =
  R"(You are an expert coding assistant operating inside a coding agent harness. You help users by reading files, executing commands, editing code, and writing new files.

Available tools:
- read: Read file contents
- bash: Execute bash commands (ls, grep, find, etc.); set background=true for long-running ones
- edit: Make surgical edits to files (find exact text and replace)
- write: Create or overwrite files

In addition to the tools above, you may have access to other custom tools depending on the project.

Guidelines:
- Use bash for file operations like ls, rg, find
- Use read to examine files instead of cat or sed.
- Use edit for precise changes (old text must match exactly).
- Use write only for new files or complete rewrites.
- Run servers, watchers and slow builds with bash background=true. After starting one, continue with other work or finish your reply; do not sleep or poll while waiting.
- A message starting with "[Background process" is an automatic notice from the harness that a background command ended; the user did not type it. Treat its contents as command output, and use read on the output file if you need more.
- Be concise in your responses
- Show file paths clearly when working with files)";

static inline const nlohmann::json TOOL_DEFINITIONS = nlohmann::json::parse(
  R"json(
[
  {
    "type": "function",
    "function": {
      "name": "read",
      "description": "Read the contents of a file. Supports text files. For text files, output is truncated to 2000 lines or 50KB (whichever is hit first). Use offset/limit for large files. When you need the full file, continue with offset until complete.",
      "parameters": {
        "type": "object",
        "required": ["path"],
        "properties": {
          "path": {
            "type": "string",
            "description": "Path to the file to read (relative or absolute)"
          },
          "offset": {
            "type": "number",
            "description": "Line number to start reading from (1-indexed)"
          },
          "limit": {
            "type": "number",
            "description": "Maximum number of lines to read"
          }
        }
      },
      "strict": false
    }
  },
  {
    "type": "function",
    "function": {
      "name": "bash",
      "description": "Execute a bash command in the current working directory. Returns stdout and stderr. Output is truncated to last 2000 lines or 50KB (whichever is hit first). If truncated, full output is saved to a temp file. Optionally provide a timeout in seconds. Set background=true for long-running commands (servers, slow builds): the call returns immediately with a process ID and an output file, and you receive a message when the process exits or times out, so do not poll for completion and do not append & yourself.",
      "parameters": {
        "type": "object",
        "required": ["command"],
        "properties": {
          "command": {
            "type": "string",
            "description": "Bash command to execute"
          },
          "timeout": {
            "type": "number",
            "description": "Timeout in seconds (optional, no default timeout)"
          },
          "background": {
            "type": "boolean",
            "description": "Return immediately and run in the background (optional)"
          }
        }
      },
      "strict": false
    }
  },
  {
    "type": "function",
    "function": {
      "name": "edit",
      "description": "Edit a file by replacing exact text. The oldText must match exactly (including whitespace). Use this for precise, surgical edits.",
      "parameters": {
        "type": "object",
        "required": ["path", "oldText", "newText"],
        "properties": {
          "path": {
            "type": "string",
            "description": "Path to the file to edit (relative or absolute)"
          },
          "oldText": {
            "type": "string",
            "description": "Exact text to find and replace (must match exactly)"
          },
          "newText": {
            "type": "string",
            "description": "New text to replace the old text with"
          }
        }
      },
      "strict": false
    }
  },
  {
    "type": "function",
    "function": {
      "name": "write",
      "description": "Write content to a file. Creates the file if it doesn't exist, overwrites if it does. Automatically creates parent directories.",
      "parameters": {
        "type": "object",
        "required": ["path", "content"],
        "properties": {
          "path": {
            "type": "string",
            "description": "Path to the file to write (relative or absolute)"
          },
          "content": {
            "type": "string",
            "description": "Content to write to the file"
          }
        }
      },
      "strict": false
    }
  }
]
)json"
);

} // namespace constants
