/*
 * Copyright © 2025 gnome-terminal contributors
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

/*
 * Transport-independent Model Context Protocol server that exposes terminal
 * screen contents. It speaks JSON-RPC 2.0 and implements the MCP "tools"
 * capability with these tools:
 *
 *   list_terminals          - enumerate the open terminals
 *   get_terminal_content    - fetch the full screen record (scrollback
 *                             included) or just the visible screen
 *   grep_terminal_content   - search the content with a regex or a fixed
 *                             string, optionally with context lines
 *
 * The terminals themselves are provided through the Backend interface, so
 * this module has no dependency on GTK or VTE.
 */

#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "terminal-mcp-json.hh"

namespace terminal_mcp {

struct TerminalInfo {
  std::string id;      /* stable identifier (the screen's UUID) */
  std::string title;
  std::string cwd;     /* may be empty */
  long columns{0};
  long rows{0};
  bool active{false};  /* shown, and in the focused window */
  bool visible{false}; /* shown (selected tab) */
};

class Backend {
public:
  virtual ~Backend() = default;

  virtual std::vector<TerminalInfo> list_terminals() = 0;

  /*
   * Fetch the text of terminal @id. If @visible_only is false, the whole
   * record including scrollback is returned, else only what is currently
   * displayed. Soft-wrapped rows are joined into one logical line.
   * Returns false and sets @error if the terminal is unknown or gone.
   */
  virtual bool get_text(std::string const& id,
                        bool visible_only,
                        std::string& text,
                        std::string& error) = 0;
};

class Server {
public:
  enum class Outcome {
    NoResponse,  /* only notifications / responses were received */
    Response,    /* @response holds the JSON to send back */
    ParseError,  /* body was not valid JSON; @response holds the error */
  };

  /* Limits */
  static constexpr size_t max_content_bytes = 4u << 20;  /* per get call */
  static constexpr size_t max_grep_line_bytes = 4096;
  static constexpr int default_max_matches = 100;
  static constexpr int hard_max_matches = 1000;
  static constexpr int max_context_lines = 50;

  Server(Backend& backend, std::string version);

  /* Handle one HTTP-body/stdio message (a request, notification or batch). */
  Outcome handle_message(std::string_view body, std::string& response);

private:
  bool handle_one(Json const& msg, Json& reply);
  Json call_tool(std::string const& name, Json const& args);

  Json tool_list_terminals();
  Json tool_get_content(Json const& args);
  Json tool_grep(Json const& args);

  Backend& m_backend;
  std::string m_version;
};

/* Exposed for tests: split text into lines, dropping the trailing empty
 * lines that a terminal's unused screen area produces. */
std::vector<std::string> split_lines(std::string const& text);

} // namespace terminal_mcp
