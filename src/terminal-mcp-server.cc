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

#include "config.h"

/* This code deliberately uses value types (Json, std::string) as return values */
#pragma GCC diagnostic ignored "-Waggregate-return"
#pragma GCC diagnostic ignored "-Wfloat-equal" /* exact integer checks are intended */

#include "terminal-mcp-server.hh"

#include <algorithm>
#include <cmath>

#include <glib.h>

namespace terminal_mcp {

namespace {

/* JSON-RPC error codes */
constexpr int err_parse = -32700;
constexpr int err_invalid_request = -32600;
constexpr int err_method_not_found = -32601;
constexpr int err_invalid_params = -32602;

constexpr char const* latest_protocol = "2025-06-18";
constexpr char const* supported_protocols[] = {
  "2025-06-18",
  "2025-03-26",
  "2024-11-05",
};

Json
make_error(Json const& id, int code, std::string message)
{
  auto err = Json::object();
  err.set("code", Json::number(code));
  err.set("message", Json::string(std::move(message)));

  auto r = Json::object();
  r.set("jsonrpc", Json::string("2.0"));
  r.set("id", id);
  r.set("error", std::move(err));
  return r;
}

Json
make_result(Json const& id, Json result)
{
  auto r = Json::object();
  r.set("jsonrpc", Json::string("2.0"));
  r.set("id", id);
  r.set("result", std::move(result));
  return r;
}

/* A tool execution result. Errors are reported in-band (isError), as
 * the MCP specification requires, so that the model can see and react. */
Json
tool_result(std::string text, Json structured = Json::null(), bool is_error = false)
{
  auto item = Json::object();
  item.set("type", Json::string("text"));
  item.set("text", Json::string(std::move(text)));

  auto content = Json::array();
  content.push(std::move(item));

  auto r = Json::object();
  r.set("content", std::move(content));
  if (!structured.is_null())
    r.set("structuredContent", std::move(structured));
  r.set("isError", Json::boolean(is_error));
  return r;
}

Json
tool_error(std::string text)
{
  return tool_result(std::move(text), Json::null(), true);
}

/* Schema helpers */

Json
prop(char const* type, char const* description)
{
  auto p = Json::object();
  p.set("type", Json::string(type));
  p.set("description", Json::string(description));
  return p;
}

Json
enum_prop(char const* description, std::initializer_list<char const*> values, char const* def)
{
  auto p = prop("string", description);
  auto e = Json::array();
  for (auto v : values)
    e.push(Json::string(v));
  p.set("enum", std::move(e));
  p.set("default", Json::string(def));
  return p;
}

Json
int_prop(char const* description, double minimum, double maximum = -1)
{
  auto p = prop("integer", description);
  p.set("minimum", Json::number(minimum));
  if (maximum >= 0)
    p.set("maximum", Json::number(maximum));
  return p;
}

Json
schema(Json properties, std::initializer_list<char const*> required = {})
{
  auto s = Json::object();
  s.set("type", Json::string("object"));
  s.set("properties", std::move(properties));
  auto req = Json::array();
  for (auto r : required)
    req.push(Json::string(r));
  if (!req.items().empty())
    s.set("required", std::move(req));
  return s;
}

Json
tool_def(char const* name, char const* title, char const* description, Json input_schema)
{
  auto annotations = Json::object();
  annotations.set("title", Json::string(title));
  annotations.set("readOnlyHint", Json::boolean(true));
  annotations.set("destructiveHint", Json::boolean(false));
  annotations.set("idempotentHint", Json::boolean(true));
  annotations.set("openWorldHint", Json::boolean(false));

  auto t = Json::object();
  t.set("name", Json::string(name));
  t.set("title", Json::string(title));
  t.set("description", Json::string(description));
  t.set("inputSchema", std::move(input_schema));
  t.set("annotations", std::move(annotations));
  return t;
}

char const* const terminal_id_help =
  "ID of the terminal, as returned by list_terminals. "
  "If omitted, the active terminal is used.";

Json
tool_definitions()
{
  auto tools = Json::array();

  tools.push(tool_def(
    "list_terminals",
    "List terminals",
    "List all open terminals (tabs and windows) with their ID, title, "
    "working directory and size. Use the returned IDs with the other tools.",
    schema(Json::object())));

  {
    auto p = Json::object();
    p.set("terminal_id", prop("string", terminal_id_help));
    p.set("scope", enum_prop(
      "'all' returns the full screen record, i.e. the whole scrollback "
      "history plus the current screen. 'visible' returns only what is "
      "currently displayed.", {"all", "visible"}, "all"));
    p.set("start_line", int_prop(
      "First line to return (1-based). Use together with max_lines, or "
      "with next_start_line from a previous truncated response, to page "
      "through large records.", 1));
    p.set("max_lines", int_prop("Maximum number of lines to return.", 1));
    p.set("tail_lines", int_prop(
      "Return only the last N lines (overrides start_line).", 1));
    tools.push(tool_def(
      "get_terminal_content",
      "Get terminal content",
      "Fetch the full text record of a terminal, including scrollback "
      "history. Soft-wrapped rows are joined into one logical line; "
      "trailing empty lines are dropped. Output is capped at 4 MiB per "
      "call; when truncated, the result's structuredContent has "
      "has_more=true and next_start_line to continue from.",
      schema(std::move(p))));
  }

  {
    auto p = Json::object();
    p.set("pattern", prop("string",
      "Regular expression (PCRE2 syntax) to search for, matched against "
      "each logical line. With fixed_string=true it is a literal string."));
    p.set("terminal_id", prop("string",
      "ID of the terminal to search, as returned by list_terminals. "
      "If omitted, ALL open terminals are searched."));
    p.set("scope", enum_prop(
      "'all' searches the whole scrollback history plus the current "
      "screen. 'visible' searches only what is currently displayed.",
      {"all", "visible"}, "all"));
    p.set("ignore_case", prop("boolean", "Case-insensitive matching (default false)."));
    p.set("fixed_string", prop("boolean",
      "Treat pattern as a literal string rather than a regular expression "
      "(default false)."));
    p.set("context", int_prop(
      "Number of lines of context to include before and after each match "
      "(like grep -C). Default 0.", 0, Server::max_context_lines));
    p.set("max_matches", int_prop(
      "Maximum number of matching lines to return (default 100, maximum 1000).",
      1, Server::hard_max_matches));
    tools.push(tool_def(
      "grep_terminal_content",
      "Grep terminal content",
      "Search the text record of one or all terminals (scrollback included) "
      "for lines matching a pattern, like grep -n. Returns matching lines "
      "with 1-based line numbers that are consistent with "
      "get_terminal_content.",
      schema(std::move(p), {"pattern"})));
  }

  return tools;
}

/* Argument helpers. These return false and set @err on a type mismatch. */

bool
opt_string(Json const& args, char const* key, std::string& out, std::string& err)
{
  auto const v = args.find(key);
  if (!v || v->is_null())
    return true;
  if (!v->is_string()) {
    err = std::string("'") + key + "' must be a string";
    return false;
  }
  out = v->as_string();
  return true;
}

bool
opt_bool(Json const& args, char const* key, bool& out, std::string& err)
{
  auto const v = args.find(key);
  if (!v || v->is_null())
    return true;
  if (!v->is_bool()) {
    err = std::string("'") + key + "' must be a boolean";
    return false;
  }
  out = v->as_bool();
  return true;
}

/* Optional integer in [min, max]; @present tells whether it was given. */
bool
opt_int(Json const& args, char const* key, long min, long max,
        long& out, bool& present, std::string& err)
{
  present = false;
  auto const v = args.find(key);
  if (!v || v->is_null())
    return true;
  if (!v->is_number() || v->as_number() != std::floor(v->as_number())) {
    err = std::string("'") + key + "' must be an integer";
    return false;
  }
  auto const d = v->as_number();
  if (d < static_cast<double>(min) || d > static_cast<double>(max)) {
    err = std::string("'") + key + "' must be between " + std::to_string(min) +
          " and " + std::to_string(max);
    return false;
  }
  out = static_cast<long>(d);
  present = true;
  return true;
}

bool
parse_scope(Json const& args, bool& visible_only, std::string& err)
{
  std::string scope = "all";
  if (!opt_string(args, "scope", scope, err))
    return false;
  if (scope == "all")
    visible_only = false;
  else if (scope == "visible")
    visible_only = true;
  else {
    err = "'scope' must be 'all' or 'visible'";
    return false;
  }
  return true;
}

/* Pick the terminal to use if the caller did not name one. */
TerminalInfo const*
pick_default(std::vector<TerminalInfo> const& infos)
{
  for (auto const& i : infos)
    if (i.active)
      return &i;
  for (auto const& i : infos)
    if (i.visible)
      return &i;
  return infos.empty() ? nullptr : &infos.front();
}

TerminalInfo const*
find_terminal(std::vector<TerminalInfo> const& infos, std::string const& id)
{
  for (auto const& i : infos)
    if (i.id == id)
      return &i;
  return nullptr;
}

/* Largest prefix length <= @max (and <= s.size()) that ends on a UTF-8
 * character boundary. */
size_t
utf8_cut(std::string const& s, size_t max)
{
  if (s.size() <= max)
    return s.size();
  size_t n = max;
  while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80)
    --n;
  return n;
}

/* Cut a line to at most @max bytes at a character boundary. */
std::string
clip_line(std::string const& s, size_t max)
{
  if (s.size() <= max)
    return s;
  return s.substr(0, utf8_cut(s, max)) + "…[line truncated]";
}

Json
info_to_json(TerminalInfo const& i)
{
  auto o = Json::object();
  o.set("id", Json::string(i.id));
  o.set("title", Json::string(i.title));
  o.set("working_directory", Json::string(i.cwd));
  o.set("columns", Json::number(static_cast<double>(i.columns)));
  o.set("rows", Json::number(static_cast<double>(i.rows)));
  o.set("active", Json::boolean(i.active));
  o.set("visible", Json::boolean(i.visible));
  return o;
}

/* Fetch text and make sure it is valid UTF-8 for GRegex. */
bool
fetch_lines(Backend& backend, std::string const& id, bool visible_only,
            std::vector<std::string>& lines, std::string& err)
{
  std::string text;
  if (!backend.get_text(id, visible_only, text, err))
    return false;

  if (!g_utf8_validate(text.data(), static_cast<gssize>(text.size()), nullptr)) {
    char* valid = g_utf8_make_valid(text.data(), static_cast<gssize>(text.size()));
    text = valid;
    g_free(valid);
  }
  lines = split_lines(text);
  return true;
}

} // anonymous namespace

std::vector<std::string>
split_lines(std::string const& text)
{
  std::vector<std::string> lines;
  size_t pos = 0;
  while (pos <= text.size()) {
    auto const nl = text.find('\n', pos);
    if (nl == std::string::npos) {
      lines.emplace_back(text.substr(pos));
      break;
    }
    lines.emplace_back(text.substr(pos, nl - pos));
    pos = nl + 1;
  }

  while (!lines.empty() && lines.back().empty())
    lines.pop_back();

  return lines;
}

/* Server */

Server::Server(Backend& backend, std::string version)
  : m_backend(backend),
    m_version(std::move(version))
{
}

Server::Outcome
Server::handle_message(std::string_view body, std::string& response)
{
  response.clear();

  Json msg;
  std::string perr;
  if (!Json::parse(body, msg, perr)) {
    response = make_error(Json::null(), err_parse, "Parse error: " + perr).dump();
    return Outcome::ParseError;
  }

  if (msg.is_array()) {
    /* JSON-RPC batch */
    if (msg.items().empty()) {
      response = make_error(Json::null(), err_invalid_request, "Empty batch").dump();
      return Outcome::Response;
    }
    auto replies = Json::array();
    for (auto const& m : msg.items()) {
      Json reply;
      if (handle_one(m, reply))
        replies.push(std::move(reply));
    }
    if (replies.items().empty())
      return Outcome::NoResponse;
    response = replies.dump();
    return Outcome::Response;
  }

  Json reply;
  if (!handle_one(msg, reply))
    return Outcome::NoResponse;
  response = reply.dump();
  return Outcome::Response;
}

bool
Server::handle_one(Json const& msg, Json& reply)
{
  if (!msg.is_object()) {
    reply = make_error(Json::null(), err_invalid_request, "Invalid request");
    return true;
  }

  auto const method = msg.find("method");
  auto const id = msg.find("id");

  if (!method) {
    /* A response to a request we never sent: ignore. */
    if (msg.find("result") || msg.find("error"))
      return false;
    reply = make_error(id ? *id : Json::null(), err_invalid_request, "Missing method");
    return true;
  }

  if (!method->is_string() ||
      (id && !(id->is_string() || id->is_number()))) {
    reply = make_error(Json::null(), err_invalid_request, "Invalid request");
    return true;
  }

  /* No id: a notification, which never gets a reply. */
  if (!id)
    return false;

  auto const& name = method->as_string();
  auto const params = msg.find("params");
  Json const empty = Json::object();
  Json const& p = (params && params->is_object()) ? *params : empty;

  if (name == "initialize") {
    std::string version = latest_protocol;
    auto const requested = p.get_string("protocolVersion");
    for (auto s : supported_protocols) {
      if (requested == s) {
        version = s;
        break;
      }
    }

    auto tools_cap = Json::object();
    tools_cap.set("listChanged", Json::boolean(false));
    auto caps = Json::object();
    caps.set("tools", std::move(tools_cap));

    auto info = Json::object();
    info.set("name", Json::string("gnome-terminal"));
    info.set("title", Json::string("GNOME Terminal"));
    info.set("version", Json::string(m_version));

    auto result = Json::object();
    result.set("protocolVersion", Json::string(version));
    result.set("capabilities", std::move(caps));
    result.set("serverInfo", std::move(info));
    result.set("instructions", Json::string(
      "Read-only access to the text of GNOME Terminal screens. Call "
      "list_terminals to find terminal IDs, get_terminal_content to fetch "
      "a full screen record including scrollback, and grep_terminal_content "
      "to search it."));
    reply = make_result(*id, std::move(result));
    return true;
  }

  if (name == "ping") {
    reply = make_result(*id, Json::object());
    return true;
  }

  if (name == "tools/list") {
    auto result = Json::object();
    result.set("tools", tool_definitions());
    reply = make_result(*id, std::move(result));
    return true;
  }

  if (name == "tools/call") {
    auto const tool = p.find("name");
    if (!tool || !tool->is_string()) {
      reply = make_error(*id, err_invalid_params, "Missing tool name");
      return true;
    }
    auto const args = p.find("arguments");
    if (args && !args->is_null() && !args->is_object()) {
      reply = make_error(*id, err_invalid_params, "'arguments' must be an object");
      return true;
    }

    auto const& tname = tool->as_string();
    if (tname != "list_terminals" &&
        tname != "get_terminal_content" &&
        tname != "grep_terminal_content") {
      reply = make_error(*id, err_invalid_params, "Unknown tool: " + tname);
      return true;
    }

    reply = make_result(*id, call_tool(tname, (args && args->is_object()) ? *args : empty));
    return true;
  }

  reply = make_error(*id, err_method_not_found, "Method not found: " + name);
  return true;
}

Json
Server::call_tool(std::string const& name, Json const& args)
{
  if (name == "list_terminals")
    return tool_list_terminals();
  if (name == "get_terminal_content")
    return tool_get_content(args);
  return tool_grep(args);
}

/* Tools */

Json
Server::tool_list_terminals()
{
  auto const infos = m_backend.list_terminals();

  std::string text;
  auto arr = Json::array();
  for (auto const& i : infos) {
    text += i.id;
    text += "  \"" + i.title + "\"";
    if (!i.cwd.empty())
      text += "  cwd=" + i.cwd;
    text += "  " + std::to_string(i.columns) + "x" + std::to_string(i.rows);
    if (i.active)
      text += "  [active]";
    text += "\n";
    arr.push(info_to_json(i));
  }
  if (infos.empty())
    text = "No terminals are open.\n";

  auto structured = Json::object();
  structured.set("terminals", std::move(arr));
  return tool_result(std::move(text), std::move(structured));
}

Json
Server::tool_get_content(Json const& args)
{
  std::string err;
  std::string id;
  bool visible_only = false;
  long start_line = 1, max_lines = 0, tail_lines = 0;
  bool have_start = false, have_max = false, have_tail = false;

  if (!opt_string(args, "terminal_id", id, err) ||
      !parse_scope(args, visible_only, err) ||
      !opt_int(args, "start_line", 1, 1L << 40, start_line, have_start, err) ||
      !opt_int(args, "max_lines", 1, 1L << 40, max_lines, have_max, err) ||
      !opt_int(args, "tail_lines", 1, 1L << 40, tail_lines, have_tail, err))
    return tool_error(err);

  auto const infos = m_backend.list_terminals();
  TerminalInfo const* term = id.empty() ? pick_default(infos) : find_terminal(infos, id);
  if (!term)
    return tool_error(id.empty() ? "No terminals are open."
                                 : "Unknown terminal_id: " + id);

  std::vector<std::string> lines;
  if (!fetch_lines(m_backend, term->id, visible_only, lines, err))
    return tool_error(err);

  size_t const total = lines.size();
  size_t start = 0;
  if (have_tail)
    start = total > static_cast<size_t>(tail_lines) ? total - static_cast<size_t>(tail_lines) : 0;
  else if (have_start)
    start = static_cast<size_t>(start_line - 1);
  start = std::min(start, total);

  size_t limit = total;
  if (have_max)
    limit = std::min(total, start + static_cast<size_t>(max_lines));

  std::string text;
  size_t end = start;
  while (end < limit) {
    auto const& l = lines[end];
    size_t const need = l.size() + (end > start ? 1 : 0);
    if (end > start && text.size() + need > max_content_bytes)
      break;
    if (end > start)
      text.push_back('\n');
    if (l.size() > max_content_bytes) {
      /* A single absurdly long line: cut it at a character boundary. */
      text.append(l, 0, utf8_cut(l, max_content_bytes));
    } else {
      text += l;
    }
    ++end;
  }

  bool const has_more = end < total;

  auto structured = Json::object();
  structured.set("terminal_id", Json::string(term->id));
  structured.set("title", Json::string(term->title));
  structured.set("scope", Json::string(visible_only ? "visible" : "all"));
  structured.set("total_lines", Json::number(static_cast<double>(total)));
  structured.set("start_line", Json::number(static_cast<double>(start + 1)));
  structured.set("returned_lines", Json::number(static_cast<double>(end - start)));
  structured.set("has_more", Json::boolean(has_more));
  if (has_more)
    structured.set("next_start_line", Json::number(static_cast<double>(end + 1)));

  return tool_result(std::move(text), std::move(structured));
}

Json
Server::tool_grep(Json const& args)
{
  std::string err;
  std::string pattern, id;
  bool visible_only = false, ignore_case = false, fixed = false;
  long context = 0, max_matches = default_max_matches;
  bool have_context = false, have_max = false;

  auto const pat = args.find("pattern");
  if (!pat || !pat->is_string() || pat->as_string().empty())
    return tool_error("'pattern' is required and must be a non-empty string");
  pattern = pat->as_string();

  if (!opt_string(args, "terminal_id", id, err) ||
      !parse_scope(args, visible_only, err) ||
      !opt_bool(args, "ignore_case", ignore_case, err) ||
      !opt_bool(args, "fixed_string", fixed, err) ||
      !opt_int(args, "context", 0, max_context_lines, context, have_context, err) ||
      !opt_int(args, "max_matches", 1, hard_max_matches, max_matches, have_max, err))
    return tool_error(err);

  /* Compile */
  char* escaped = fixed ? g_regex_escape_string(pattern.c_str(), static_cast<int>(pattern.size()))
                        : nullptr;
  GError* gerr = nullptr;
  GRegex* re = g_regex_new(fixed ? escaped : pattern.c_str(),
                           static_cast<GRegexCompileFlags>(G_REGEX_OPTIMIZE |
                                                           (ignore_case ? G_REGEX_CASELESS : 0)),
                           static_cast<GRegexMatchFlags>(0),
                           &gerr);
  g_free(escaped);
  if (!re) {
    std::string msg = std::string("Invalid pattern: ") + (gerr ? gerr->message : "unknown error");
    g_clear_error(&gerr);
    return tool_error(std::move(msg));
  }

  /* Select terminals */
  auto const infos = m_backend.list_terminals();
  std::vector<TerminalInfo> targets;
  if (id.empty()) {
    targets = infos;
  } else {
    auto const t = find_terminal(infos, id);
    if (!t) {
      g_regex_unref(re);
      return tool_error("Unknown terminal_id: " + id);
    }
    targets.push_back(*t);
  }

  std::string text;
  auto matches = Json::array();
  auto errors = Json::array();
  long found = 0;
  bool truncated = false;
  size_t searched = 0;

  for (auto const& term : targets) {
    std::vector<std::string> lines;
    if (!fetch_lines(m_backend, term.id, visible_only, lines, err)) {
      if (!id.empty()) {
        g_regex_unref(re);
        return tool_error(err);
      }
      auto e = Json::object();
      e.set("terminal_id", Json::string(term.id));
      e.set("error", Json::string(err));
      errors.push(std::move(e));
      continue;
    }
    ++searched;

    /* Find matching lines */
    std::vector<size_t> hits;
    for (size_t n = 0; n < lines.size(); ++n) {
      if (!g_regex_match(re, lines[n].c_str(), static_cast<GRegexMatchFlags>(0), nullptr))
        continue;
      if (found >= max_matches) {
        truncated = true;
        break;
      }
      hits.push_back(n);
      ++found;
    }
    if (hits.empty()) {
      if (truncated)
        break;
      continue;
    }

    /* Render, merging overlapping context ranges */
    std::vector<bool> is_hit(lines.size(), false);
    for (auto h : hits)
      is_hit[h] = true;

    text += "== " + term.id + " \"" + term.title + "\" ==\n";
    size_t printed_end = 0; /* first line not printed yet */
    bool any_printed = false;
    for (auto h : hits) {
      size_t const lo = h >= static_cast<size_t>(context) ? h - static_cast<size_t>(context) : 0;
      size_t const hi = std::min(lines.size() - 1, h + static_cast<size_t>(context));
      size_t from = std::max(lo, printed_end);

      if (context > 0 && any_printed && lo > printed_end)
        text += "--\n";
      for (size_t n = from; n <= hi; ++n) {
        text += std::to_string(n + 1);
        text += is_hit[n] ? ':' : '-';
        text += clip_line(lines[n], max_grep_line_bytes);
        text += '\n';
      }
      if (hi + 1 > printed_end)
        printed_end = hi + 1;
      any_printed = true;

      auto m = Json::object();
      m.set("terminal_id", Json::string(term.id));
      m.set("line", Json::number(static_cast<double>(h + 1)));
      m.set("text", Json::string(clip_line(lines[h], max_grep_line_bytes)));
      if (context > 0) {
        auto before = Json::array();
        for (size_t n = lo; n < h; ++n)
          before.push(Json::string(clip_line(lines[n], max_grep_line_bytes)));
        auto after = Json::array();
        for (size_t n = h + 1; n <= hi; ++n)
          after.push(Json::string(clip_line(lines[n], max_grep_line_bytes)));
        m.set("before", std::move(before));
        m.set("after", std::move(after));
      }
      matches.push(std::move(m));
    }

    if (truncated)
      break;
  }

  g_regex_unref(re);

  if (found == 0)
    text = "No matches.\n";
  if (truncated)
    text += "[results truncated at " + std::to_string(max_matches) +
            " matches; narrow the pattern or raise max_matches]\n";

  auto structured = Json::object();
  structured.set("matches", std::move(matches));
  structured.set("match_count", Json::number(static_cast<double>(found)));
  structured.set("truncated", Json::boolean(truncated));
  structured.set("terminals_searched", Json::number(static_cast<double>(searched)));
  if (!errors.items().empty())
    structured.set("errors", std::move(errors));

  return tool_result(std::move(text), std::move(structured));
}

} // namespace terminal_mcp
