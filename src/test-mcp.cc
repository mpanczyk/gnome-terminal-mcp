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

/* Unit tests for the MCP server (JSON, protocol, tools, HTTP transport).
 * Uses a fake Backend, so needs neither GTK nor VTE. */

#include "config.h"

/* This code deliberately uses value types (Json, std::string) as return values */
#pragma GCC diagnostic ignored "-Waggregate-return"
#pragma GCC diagnostic ignored "-Wfloat-equal" /* exact integer checks are intended */

#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>

#include <gio/gio.h>

#include "terminal-mcp-http.hh"
#include "terminal-mcp-json.hh"
#include "terminal-mcp-server.hh"

using namespace terminal_mcp;

static int failures = 0;

#define CHECK(cond)                                                          \
  do {                                                                       \
    if (!(cond)) {                                                           \
      ++failures;                                                            \
      fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
    }                                                                        \
  } while (0)

#define CHECK_EQ(a, b)                                                       \
  do {                                                                       \
    auto const _a = (a);                                                     \
    auto const _b = (b);                                                     \
    if (!(_a == _b)) {                                                       \
      ++failures;                                                            \
      fprintf(stderr, "%s:%d: CHECK_EQ failed: %s == %s\n", __FILE__, __LINE__, #a, #b); \
    }                                                                        \
  } while (0)

/* Fake terminals */

class FakeBackend : public Backend {
public:
  std::map<std::string, std::string> all, visible;
  std::vector<TerminalInfo> infos;

  std::vector<TerminalInfo> list_terminals() override { return infos; }

  bool get_text(std::string const& id, bool visible_only,
                std::string& text, std::string& error) override
  {
    auto const& m = visible_only ? visible : all;
    auto const it = m.find(id);
    if (it == m.end()) {
      error = "terminal is gone";
      return false;
    }
    text = it->second;
    return true;
  }
};

static Json
rpc(Server& s, std::string const& msg)
{
  std::string out;
  auto const r = s.handle_message(msg, out);
  CHECK(r == Server::Outcome::Response);
  Json j;
  std::string err;
  CHECK(Json::parse(out, j, err));
  return j;
}

static Json
call(Server& s, char const* tool, Json args)
{
  auto params = Json::object();
  params.set("name", Json::string(tool));
  params.set("arguments", std::move(args));
  auto msg = Json::object();
  msg.set("jsonrpc", Json::string("2.0"));
  msg.set("id", Json::number(7));
  msg.set("method", Json::string("tools/call"));
  msg.set("params", std::move(params));
  return rpc(s, msg.dump());
}

static std::string
result_text(Json const& reply)
{
  auto const r = reply.find("result");
  if (!r) return "<no result>";
  auto const c = r->find("content");
  if (!c || c->items().empty()) return "<no content>";
  return c->items()[0].get_string("text");
}

static Json const*
structured(Json const& reply)
{
  auto const r = reply.find("result");
  return r ? r->find("structuredContent") : nullptr;
}

static bool
is_error(Json const& reply)
{
  auto const r = reply.find("result");
  return r && r->get_bool("isError", false);
}

/* JSON */

static void
test_json()
{
  Json j;
  std::string err;

  CHECK(Json::parse(R"({"a":[1,2.5,-3e2,true,false,null],"b":{"c":"x\ny\u00e9\ud83d\ude00"}})", j, err));
  CHECK(j.find("a")->items().size() == 6);
  CHECK_EQ(j.find("a")->items()[2].as_number(), -300.0);
  CHECK_EQ(j.find("b")->get_string("c"), std::string("x\ny\xc3\xa9\xf0\x9f\x98\x80"));

  /* Round trip, including control characters and quotes */
  auto o = Json::object();
  o.set("s", Json::string(std::string("a\"b\\c\n\t\x01") + "\xc3\xa9"));
  o.set("n", Json::number(42));
  o.set("f", Json::number(0.5));
  CHECK_EQ(o.dump(), std::string("{\"s\":\"a\\\"b\\\\c\\n\\t\\u0001\xc3\xa9\",\"n\":42,\"f\":0.5}"));
  Json back;
  CHECK(Json::parse(o.dump(), back, err));
  CHECK_EQ(back.dump(), o.dump());

  /* Invalid UTF-8 on output is replaced rather than emitted */
  CHECK(Json::string("bad\xff").dump().find('\xff') == std::string::npos);

  /* Errors */
  for (auto bad : {"", "{", "[1,]", "{\"a\":}", "01", "1.", "\"abc", "tru", "{} x",
                   "\"\\ud800\"", "\"\\x\"", "{'a':1}", "[1 2]", "\"a\x01\""}) {
    Json out;
    if (Json::parse(bad, out, err)) {
      ++failures;
      fprintf(stderr, "parse unexpectedly succeeded: %s\n", bad);
    }
  }

  /* Depth limit */
  CHECK(!Json::parse(std::string(1000, '[') + std::string(1000, ']'), j, err));
}

/* Protocol */

struct Fixture {
  FakeBackend backend;
  Server server{backend, "1.2.3"};

  Fixture()
  {
    TerminalInfo a;
    a.id = "t1"; a.title = "alpha"; a.cwd = "/home/x"; a.columns = 80; a.rows = 24;
    a.active = true; a.visible = true;
    TerminalInfo b;
    b.id = "t2"; b.title = "beta"; b.columns = 100; b.rows = 30;
    infos().push_back(a);
    infos().push_back(b);

    backend.all["t1"] = "one\ntwo ERROR here\nthree\nfour\nfive\nsix error again\nseven\n\n\n";
    backend.visible["t1"] = "six error again\nseven\n\n\n";
    backend.all["t2"] = "beta line\nanother Error\n";
    backend.visible["t2"] = "another Error\n";
  }

  std::vector<TerminalInfo>& infos() { return backend.infos; }
};

static void
test_protocol()
{
  Fixture f;

  auto r = rpc(f.server,
    R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-03-26","capabilities":{},"clientInfo":{"name":"t","version":"1"}}})");
  CHECK_EQ(r.find("result")->get_string("protocolVersion"), std::string("2025-03-26"));
  CHECK(r.find("result")->find("capabilities")->find("tools") != nullptr);
  CHECK_EQ(r.find("result")->find("serverInfo")->get_string("version"), std::string("1.2.3"));
  CHECK_EQ(r.find("id")->as_number(), 1.0);

  r = rpc(f.server, R"({"jsonrpc":"2.0","id":"abc","method":"initialize","params":{"protocolVersion":"1999-01-01"}})");
  CHECK_EQ(r.find("result")->get_string("protocolVersion"), std::string("2025-06-18"));
  CHECK_EQ(r.find("id")->as_string(), std::string("abc"));

  std::string out;
  CHECK(f.server.handle_message(R"({"jsonrpc":"2.0","method":"notifications/initialized"})", out)
        == Server::Outcome::NoResponse);
  CHECK(out.empty());

  r = rpc(f.server, R"({"jsonrpc":"2.0","id":2,"method":"ping"})");
  CHECK(r.find("result") != nullptr);

  r = rpc(f.server, R"({"jsonrpc":"2.0","id":3,"method":"tools/list"})");
  auto const& tools = r.find("result")->find("tools")->items();
  CHECK_EQ(tools.size(), size_t(3));
  CHECK_EQ(tools[0].get_string("name"), std::string("list_terminals"));
  CHECK_EQ(tools[1].get_string("name"), std::string("get_terminal_content"));
  CHECK_EQ(tools[2].get_string("name"), std::string("grep_terminal_content"));
  CHECK_EQ(tools[2].find("inputSchema")->find("required")->items()[0].as_string(),
           std::string("pattern"));

  r = rpc(f.server, R"({"jsonrpc":"2.0","id":4,"method":"nope"})");
  CHECK_EQ(r.find("error")->get_number("code", 0), -32601.0);

  r = rpc(f.server, R"({"jsonrpc":"2.0","id":5,"method":"tools/call","params":{"name":"nope"}})");
  CHECK_EQ(r.find("error")->get_number("code", 0), -32602.0);

  CHECK(f.server.handle_message("{not json", out) == Server::Outcome::ParseError);
  Json pe;
  std::string err;
  CHECK(Json::parse(out, pe, err));
  CHECK_EQ(pe.find("error")->get_number("code", 0), -32700.0);

  r = rpc(f.server, R"([1])");
  CHECK_EQ(r.items()[0].find("error")->get_number("code", 0), -32600.0);

  /* Batch: one request, one notification => array with one reply */
  r = rpc(f.server, R"([{"jsonrpc":"2.0","id":9,"method":"ping"},{"jsonrpc":"2.0","method":"notifications/x"}])");
  CHECK(r.is_array());
  CHECK_EQ(r.items().size(), size_t(1));
}

static void
test_list_and_get()
{
  Fixture f;

  auto r = call(f.server, "list_terminals", Json::object());
  CHECK(!is_error(r));
  auto const terms = structured(r)->find("terminals");
  CHECK_EQ(terms->items().size(), size_t(2));
  CHECK_EQ(terms->items()[0].get_string("id"), std::string("t1"));
  CHECK_EQ(terms->items()[0].get_string("working_directory"), std::string("/home/x"));
  CHECK(terms->items()[0].get_bool("active", false));
  CHECK(result_text(r).find("alpha") != std::string::npos);

  /* Default terminal is the active one; full record; trailing blanks dropped */
  r = call(f.server, "get_terminal_content", Json::object());
  CHECK(!is_error(r));
  CHECK_EQ(result_text(r), std::string("one\ntwo ERROR here\nthree\nfour\nfive\nsix error again\nseven"));
  CHECK_EQ(structured(r)->get_string("terminal_id"), std::string("t1"));
  CHECK_EQ(structured(r)->get_number("total_lines", 0), 7.0);
  CHECK(!structured(r)->get_bool("has_more", true));

  /* Visible */
  auto a = Json::object();
  a.set("scope", Json::string("visible"));
  a.set("terminal_id", Json::string("t1"));
  r = call(f.server, "get_terminal_content", a);
  CHECK_EQ(result_text(r), std::string("six error again\nseven"));

  /* Other terminal */
  a = Json::object();
  a.set("terminal_id", Json::string("t2"));
  r = call(f.server, "get_terminal_content", a);
  CHECK_EQ(result_text(r), std::string("beta line\nanother Error"));

  /* Paging */
  a = Json::object();
  a.set("start_line", Json::number(2));
  a.set("max_lines", Json::number(2));
  r = call(f.server, "get_terminal_content", a);
  CHECK_EQ(result_text(r), std::string("two ERROR here\nthree"));
  CHECK(structured(r)->get_bool("has_more", false));
  CHECK_EQ(structured(r)->get_number("next_start_line", 0), 4.0);
  CHECK_EQ(structured(r)->get_number("start_line", 0), 2.0);

  /* Tail */
  a = Json::object();
  a.set("tail_lines", Json::number(2));
  r = call(f.server, "get_terminal_content", a);
  CHECK_EQ(result_text(r), std::string("six error again\nseven"));
  CHECK_EQ(structured(r)->get_number("start_line", 0), 6.0);

  /* Past the end */
  a = Json::object();
  a.set("start_line", Json::number(100));
  r = call(f.server, "get_terminal_content", a);
  CHECK(!is_error(r));
  CHECK_EQ(result_text(r), std::string());

  /* Errors are reported in-band */
  a = Json::object();
  a.set("terminal_id", Json::string("nope"));
  CHECK(is_error(call(f.server, "get_terminal_content", a)));
  a = Json::object();
  a.set("scope", Json::string("bogus"));
  CHECK(is_error(call(f.server, "get_terminal_content", a)));
  a = Json::object();
  a.set("max_lines", Json::number(0));
  CHECK(is_error(call(f.server, "get_terminal_content", a)));
  a = Json::object();
  a.set("start_line", Json::string("1"));
  CHECK(is_error(call(f.server, "get_terminal_content", a)));

  /* Output cap */
  std::string big;
  for (int i = 0; i < 100000; ++i)
    big += std::string(80, 'x') + "\n";
  f.backend.all["t1"] = big;
  r = call(f.server, "get_terminal_content", Json::object());
  CHECK(structured(r)->get_bool("has_more", false));
  CHECK(result_text(r).size() <= Server::max_content_bytes);
  auto const next = static_cast<size_t>(structured(r)->get_number("next_start_line", 0));
  CHECK(next > 1 && next <= 100000);
  a = Json::object();
  a.set("start_line", Json::number(static_cast<double>(next)));
  r = call(f.server, "get_terminal_content", a);
  CHECK_EQ(structured(r)->get_number("start_line", 0), static_cast<double>(next));

  /* No terminals */
  f.infos().clear();
  CHECK(is_error(call(f.server, "get_terminal_content", Json::object())));
  r = call(f.server, "list_terminals", Json::object());
  CHECK(!is_error(r));
  CHECK_EQ(structured(r)->find("terminals")->items().size(), size_t(0));
}

static void
test_grep()
{
  Fixture f;

  auto a = Json::object();
  a.set("pattern", Json::string("error"));
  a.set("terminal_id", Json::string("t1"));
  auto r = call(f.server, "grep_terminal_content", a);
  CHECK(!is_error(r));
  CHECK_EQ(structured(r)->get_number("match_count", 0), 1.0);
  CHECK_EQ(structured(r)->find("matches")->items()[0].get_number("line", 0), 6.0);
  CHECK(result_text(r).find("6:six error again") != std::string::npos);

  /* Case-insensitive, all terminals */
  a = Json::object();
  a.set("pattern", Json::string("error"));
  a.set("ignore_case", Json::boolean(true));
  r = call(f.server, "grep_terminal_content", a);
  CHECK_EQ(structured(r)->get_number("match_count", 0), 3.0);
  CHECK_EQ(structured(r)->get_number("terminals_searched", 0), 2.0);
  CHECK_EQ(structured(r)->find("matches")->items()[2].get_string("terminal_id"), std::string("t2"));

  /* Regex */
  a = Json::object();
  a.set("pattern", Json::string("^(two|three)\\b"));
  a.set("terminal_id", Json::string("t1"));
  r = call(f.server, "grep_terminal_content", a);
  CHECK_EQ(structured(r)->get_number("match_count", 0), 2.0);

  /* Fixed string: regex metacharacters are literal */
  f.backend.all["t1"] = "a.c\nabc\nx[1]\n";
  a = Json::object();
  a.set("pattern", Json::string("a.c"));
  a.set("fixed_string", Json::boolean(true));
  a.set("terminal_id", Json::string("t1"));
  r = call(f.server, "grep_terminal_content", a);
  CHECK_EQ(structured(r)->get_number("match_count", 0), 1.0);
  a.set("pattern", Json::string("x[1]"));
  r = call(f.server, "grep_terminal_content", a);
  CHECK_EQ(structured(r)->get_number("match_count", 0), 1.0);
  a.set("fixed_string", Json::boolean(false));
  r = call(f.server, "grep_terminal_content", a); /* character class: no "x[1]" */
  CHECK_EQ(structured(r)->get_number("match_count", 0), 0.0);
  CHECK_EQ(result_text(r), std::string("No matches.\n"));

  /* Scope */
  f.backend.all["t1"] = "one\ntwo ERROR here\nthree\nfour\nfive\nsix error again\nseven\n";
  a = Json::object();
  a.set("pattern", Json::string("two"));
  a.set("scope", Json::string("visible"));
  a.set("terminal_id", Json::string("t1"));
  r = call(f.server, "grep_terminal_content", a);
  CHECK_EQ(structured(r)->get_number("match_count", 0), 0.0);

  /* Context, with merged ranges and separator */
  a = Json::object();
  a.set("pattern", Json::string("ERROR|error"));
  a.set("context", Json::number(1));
  a.set("terminal_id", Json::string("t1"));
  r = call(f.server, "grep_terminal_content", a);
  CHECK_EQ(result_text(r),
           std::string("== t1 \"alpha\" ==\n"
                       "1-one\n2:two ERROR here\n3-three\n"
                       "--\n"
                       "5-five\n6:six error again\n7-seven\n"));
  auto const& m0 = structured(r)->find("matches")->items()[0];
  CHECK_EQ(m0.find("before")->items().size(), size_t(1));
  CHECK_EQ(m0.find("after")->items()[0].as_string(), std::string("three"));

  /* Adjacent contexts merge without separator or duplicate lines */
  a.set("context", Json::number(2));
  r = call(f.server, "grep_terminal_content", a);
  CHECK_EQ(result_text(r),
           std::string("== t1 \"alpha\" ==\n"
                       "1-one\n2:two ERROR here\n3-three\n4-four\n5-five\n"
                       "6:six error again\n7-seven\n"));

  /* max_matches */
  a = Json::object();
  a.set("pattern", Json::string("e"));
  a.set("max_matches", Json::number(2));
  a.set("terminal_id", Json::string("t1"));
  r = call(f.server, "grep_terminal_content", a);
  CHECK_EQ(structured(r)->get_number("match_count", 0), 2.0);
  CHECK(structured(r)->get_bool("truncated", false));

  a.set("max_matches", Json::number(100));
  r = call(f.server, "grep_terminal_content", a);
  CHECK(!structured(r)->get_bool("truncated", true));

  /* Exactly max_matches matches is not "truncated" */
  a = Json::object();
  a.set("pattern", Json::string("error"));
  a.set("ignore_case", Json::boolean(true));
  a.set("max_matches", Json::number(2));
  a.set("terminal_id", Json::string("t1"));
  r = call(f.server, "grep_terminal_content", a);
  CHECK_EQ(structured(r)->get_number("match_count", 0), 2.0);
  CHECK(!structured(r)->get_bool("truncated", true));

  /* Errors */
  CHECK(is_error(call(f.server, "grep_terminal_content", Json::object())));
  a = Json::object();
  a.set("pattern", Json::string("("));
  CHECK(is_error(call(f.server, "grep_terminal_content", a)));
  a = Json::object();
  a.set("pattern", Json::string("x"));
  a.set("terminal_id", Json::string("nope"));
  CHECK(is_error(call(f.server, "grep_terminal_content", a)));
  a = Json::object();
  a.set("pattern", Json::string("x"));
  a.set("context", Json::number(-1));
  CHECK(is_error(call(f.server, "grep_terminal_content", a)));
  a = Json::object();
  a.set("pattern", Json::string("x"));
  a.set("max_matches", Json::number(100000));
  CHECK(is_error(call(f.server, "grep_terminal_content", a)));

  /* A terminal that vanishes during an all-terminal search is reported, not fatal */
  f.backend.all.erase("t2");
  a = Json::object();
  a.set("pattern", Json::string("one"));
  r = call(f.server, "grep_terminal_content", a);
  CHECK(!is_error(r));
  CHECK_EQ(structured(r)->get_number("match_count", 0), 1.0);
  CHECK(structured(r)->find("errors") != nullptr);

  /* Non-UTF-8 content does not break matching or JSON output */
  f.backend.all["t1"] = "bad \xff byte\nok\n";
  a = Json::object();
  a.set("pattern", Json::string("byte"));
  a.set("terminal_id", Json::string("t1"));
  r = call(f.server, "grep_terminal_content", a);
  CHECK_EQ(structured(r)->get_number("match_count", 0), 1.0);

  /* Very long lines are clipped on a character boundary */
  std::string longline;
  for (int i = 0; i < 5000; ++i)
    longline += "\xc3\xa9"; /* é */
  f.backend.all["t1"] = longline + "\n";
  a = Json::object();
  a.set("pattern", Json::string("."));
  a.set("terminal_id", Json::string("t1"));
  r = call(f.server, "grep_terminal_content", a);
  CHECK(g_utf8_validate(result_text(r).c_str(), -1, nullptr));
  CHECK(result_text(r).size() < 5000);
}

/* HTTP transport */

struct HttpResult {
  std::string raw;
  int status{0};
  std::string body;
};

static std::string
http_exchange(guint16 port, std::string const& request)
{
  GError* error = nullptr;
  auto const client = g_socket_client_new();
  auto const conn = g_socket_client_connect_to_host(client, "127.0.0.1", port, nullptr, &error);
  g_object_unref(client);
  if (!conn) {
    std::string msg = std::string("connect failed: ") + error->message;
    g_clear_error(&error);
    return msg;
  }

  auto const out = g_io_stream_get_output_stream(G_IO_STREAM(conn));
  auto const in = g_io_stream_get_input_stream(G_IO_STREAM(conn));
  g_output_stream_write_all(out, request.data(), request.size(), nullptr, nullptr, nullptr);

  std::string response;
  char chunk[4096];
  for (;;) {
    auto const n = g_input_stream_read(in, chunk, sizeof chunk, nullptr, nullptr);
    if (n <= 0)
      break;
    response.append(chunk, static_cast<size_t>(n));
  }
  g_object_unref(conn);
  return response;
}

static HttpResult
parse_http(std::string const& raw)
{
  HttpResult r;
  r.raw = raw;
  if (raw.compare(0, 9, "HTTP/1.1 ") == 0)
    r.status = atoi(raw.c_str() + 9);
  auto const e = raw.find("\r\n\r\n");
  if (e != std::string::npos)
    r.body = raw.substr(e + 4);
  return r;
}

struct HttpTestCtx {
  guint16 port;
  std::string token;
  GMainLoop* loop;
};

static std::string
post_request(HttpTestCtx const& c, std::string const& body, std::string const& extra = {},
             bool with_auth = true, std::string const& target = "/mcp")
{
  std::string req = "POST " + target + " HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(c.port) + "\r\n";
  if (with_auth)
    req += "Authorization: Bearer " + c.token + "\r\n";
  req += extra;
  req += "Content-Type: application/json\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
  return req;
}

static gpointer
http_client_thread(gpointer data)
{
  auto const c = static_cast<HttpTestCtx*>(data);

  /* Success */
  auto r = parse_http(http_exchange(c->port,
    post_request(*c, R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})")));
  CHECK_EQ(r.status, 200);
  Json j;
  std::string err;
  CHECK(Json::parse(r.body, j, err));
  CHECK(j.find("result") != nullptr);
  CHECK(r.raw.find("Content-Type: application/json") != std::string::npos);

  /* Full tool call over HTTP */
  r = parse_http(http_exchange(c->port, post_request(*c,
    R"({"jsonrpc":"2.0","id":2,"method":"tools/call","params":{"name":"grep_terminal_content","arguments":{"pattern":"ERROR","terminal_id":"t1"}}})")));
  CHECK_EQ(r.status, 200);
  CHECK(Json::parse(r.body, j, err));
  CHECK_EQ(structured(j)->get_number("match_count", 0), 1.0);

  /* Notification => 202, no body */
  r = parse_http(http_exchange(c->port,
    post_request(*c, R"({"jsonrpc":"2.0","method":"notifications/initialized"})")));
  CHECK_EQ(r.status, 202);
  CHECK(r.body.empty());

  /* Garbage JSON => 400 with JSON-RPC error */
  r = parse_http(http_exchange(c->port, post_request(*c, "{oops")));
  CHECK_EQ(r.status, 400);
  CHECK(Json::parse(r.body, j, err));

  /* Auth */
  r = parse_http(http_exchange(c->port, post_request(*c, "{}", "", false)));
  CHECK_EQ(r.status, 401);
  CHECK(r.raw.find("WWW-Authenticate") != std::string::npos);
  auto bad = *c;
  bad.token = std::string(c->token.size(), 'a');
  r = parse_http(http_exchange(c->port, post_request(bad, "{}")));
  CHECK_EQ(r.status, 401);
  bad.token = c->token.substr(0, c->token.size() - 1);
  r = parse_http(http_exchange(c->port, post_request(bad, "{}")));
  CHECK_EQ(r.status, 401);

  /* DNS rebinding: bad Host and bad Origin */
  {
    auto req = post_request(*c, "{}");
    auto const pos = req.find("127.0.0.1:");
    req.replace(pos, 10, "evil.example:");
    r = parse_http(http_exchange(c->port, req));
    CHECK_EQ(r.status, 403);
  }
  r = parse_http(http_exchange(c->port,
    post_request(*c, "{}", "Origin: https://evil.example\r\n")));
  CHECK_EQ(r.status, 403);
  r = parse_http(http_exchange(c->port,
    post_request(*c, R"({"jsonrpc":"2.0","id":1,"method":"ping"})", "Origin: http://localhost:3000\r\n")));
  CHECK_EQ(r.status, 200);

  /* Routing and methods */
  r = parse_http(http_exchange(c->port, post_request(*c, "{}", "", true, "/other")));
  CHECK_EQ(r.status, 404);
  r = parse_http(http_exchange(c->port,
    "GET /mcp HTTP/1.1\r\nHost: localhost\r\nAuthorization: Bearer " + c->token + "\r\n\r\n"));
  CHECK_EQ(r.status, 405);
  r = parse_http(http_exchange(c->port,
    "POST /mcp HTTP/1.1\r\nHost: localhost\r\nAuthorization: Bearer " + c->token + "\r\n\r\n"));
  CHECK_EQ(r.status, 411);
  r = parse_http(http_exchange(c->port,
    "POST /mcp HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n"));
  CHECK_EQ(r.status, 400);
  r = parse_http(http_exchange(c->port, "garbage\r\n\r\n"));
  CHECK_EQ(r.status, 400);
  r = parse_http(http_exchange(c->port,
    "POST /mcp HTTP/1.1\r\nHost: localhost\r\nContent-Length: 99999999\r\n\r\n"));
  CHECK_EQ(r.status, 413);

  /* Body split across writes is reassembled (large body) */
  {
    std::string pad(200000, ' ');
    r = parse_http(http_exchange(c->port,
      post_request(*c, R"({"jsonrpc":"2.0","id":3,"method":"ping"})" + pad)));
    CHECK_EQ(r.status, 200);
  }

  g_main_loop_quit(c->loop);
  return nullptr;
}

static void
test_http()
{
  Fixture f;
  HttpTransport transport(f.server, HttpTransport::generate_token());
  CHECK_EQ(transport.token().size(), size_t(64));
  CHECK(HttpTransport::generate_token() != transport.token());

  GError* error = nullptr;
  CHECK(transport.start(0, &error));
  if (error) { fprintf(stderr, "start: %s\n", error->message); g_clear_error(&error); return; }
  CHECK(transport.running());
  CHECK(transport.port() != 0);

  /* Port already in use is reported */
  {
    HttpTransport second(f.server, HttpTransport::generate_token());
    CHECK(!second.start(transport.port(), &error));
    CHECK(error != nullptr);
    g_clear_error(&error);
  }

  HttpTestCtx ctx{transport.port(), transport.token(), g_main_loop_new(nullptr, FALSE)};
  auto const thread = g_thread_new("mcp-client", http_client_thread, &ctx);
  g_main_loop_run(ctx.loop);
  g_thread_join(thread);
  g_main_loop_unref(ctx.loop);

  /* A stalled connection is cleaned up by stop() without crashing */
  {
    auto const client = g_socket_client_new();
    auto const conn = g_socket_client_connect_to_host(client, "127.0.0.1", transport.port(),
                                                      nullptr, nullptr);
    g_object_unref(client);
    CHECK(conn != nullptr);
    auto const ctxm = g_main_context_default();
    for (int i = 0; i < 10; ++i)
      g_main_context_iteration(ctxm, FALSE);
    transport.stop();
    for (int i = 0; i < 10; ++i)
      g_main_context_iteration(ctxm, FALSE);
    if (conn)
      g_object_unref(conn);
  }
  CHECK(!transport.running());
}

int
main(int argc, char* argv[])
{
  g_setenv("GSETTINGS_BACKEND", "memory", TRUE);

  test_json();
  test_protocol();
  test_list_and_get();
  test_grep();
  test_http();

  if (failures) {
    fprintf(stderr, "%d check(s) failed\n", failures);
    return 1;
  }
  printf("all MCP tests passed\n");
  return 0;
}
