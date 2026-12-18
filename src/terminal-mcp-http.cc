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

#include "terminal-mcp-http.hh"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>

namespace terminal_mcp {

namespace {

constexpr size_t max_header_bytes = 16 * 1024;
constexpr size_t max_body_bytes = 1024 * 1024;
constexpr size_t max_connections = 16;
constexpr guint request_timeout_seconds = 10;
constexpr char const* endpoint_path = "/mcp";

std::string
lowercase(std::string s)
{
  for (auto& c : s)
    c = static_cast<char>(g_ascii_tolower(c));
  return s;
}

std::string
trim(std::string const& s)
{
  size_t b = 0, e = s.size();
  while (b < e && (s[b] == ' ' || s[b] == '\t')) ++b;
  while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t')) --e;
  return s.substr(b, e - b);
}

/* Constant-time comparison; the length of the secret is not secret. */
bool
secure_equals(std::string const& a, std::string const& b)
{
  unsigned char diff = a.size() == b.size() ? 0 : 1;
  size_t const n = std::min(a.size(), b.size());
  for (size_t i = 0; i < n; ++i)
    diff |= static_cast<unsigned char>(a[i] ^ b[i]);
  return diff == 0;
}

/* Is @host (possibly with :port, possibly bracketed IPv6) a loopback name? */
bool
is_loopback_host(std::string host)
{
  host = lowercase(host);
  if (!host.empty() && host[0] == '[') {
    auto const close = host.find(']');
    if (close == std::string::npos)
      return false;
    host = host.substr(0, close + 1);
  } else {
    auto const colon = host.find(':');
    if (colon != std::string::npos)
      host.resize(colon);
  }
  return host == "127.0.0.1" || host == "localhost" || host == "[::1]";
}

/* Extract authority from an Origin value like "http://localhost:8080". */
bool
origin_is_loopback(std::string const& origin)
{
  auto const scheme = origin.find("://");
  if (scheme == std::string::npos)
    return false; /* includes "null" */
  auto auth = origin.substr(scheme + 3);
  auto const slash = auth.find('/');
  if (slash != std::string::npos)
    auth.resize(slash);
  return is_loopback_host(auth);
}

} // anonymous namespace

/* A client connection. Reference counted since several GIO callbacks
 * and the timeout source may be pending at the same time. */
struct HttpTransport::Conn {
  HttpTransport* transport;
  GSocketConnection* sock;
  GCancellable* cancel;
  guint timeout_id{0};
  int refs{1};
  bool done{false};
  bool responding{false};

  std::string buf;
  size_t header_end{std::string::npos}; /* offset of the blank line */
  size_t body_length{0};

  /* Parsed head */
  std::string method, target;
  std::map<std::string, std::string> headers;

  Conn(HttpTransport* t, GSocketConnection* c)
    : transport(t),
      sock(G_SOCKET_CONNECTION(g_object_ref(c))),
      cancel(g_cancellable_new())
  {
    transport->m_conns.insert(this);
  }

  ~Conn()
  {
    if (transport)
      transport->m_conns.erase(this);
    g_object_unref(cancel);
    g_object_unref(sock);
  }

  Conn* ref() { ++refs; return this; }
  void unref() { if (--refs == 0) delete this; }

  /* Called when the exchange is over or abandoned. Idempotent. */
  void finish()
  {
    if (done)
      return;
    done = true;
    g_cancellable_cancel(cancel);
    if (timeout_id) {
      auto const id = timeout_id;
      timeout_id = 0;
      g_source_remove(id); /* the destroy notify drops the timer's ref */
    }
    g_io_stream_close(G_IO_STREAM(sock), nullptr, nullptr);
  }

  void detach()
  {
    if (transport)
      transport->m_conns.erase(this);
    transport = nullptr;
    finish();
  }

  void start_read()
  {
    g_input_stream_read_bytes_async(g_io_stream_get_input_stream(G_IO_STREAM(sock)),
                                    4096, G_PRIORITY_DEFAULT, cancel,
                                    read_cb, ref());
  }

  std::string header(char const* name) const
  {
    auto const it = headers.find(name);
    return it == headers.end() ? std::string() : it->second;
  }

  bool parse_head();
  bool need_more_data();
  void process();
  void respond(int status, char const* reason, std::string const& content_type,
               std::string const& body, std::string const& extra_headers = {});

  static void read_cb(GObject*, GAsyncResult*, gpointer);
  static void write_cb(GObject*, GAsyncResult*, gpointer);
  static gboolean timeout_cb(gpointer);
};

gboolean
HttpTransport::Conn::timeout_cb(gpointer data)
{
  auto const c = static_cast<Conn*>(data);
  c->timeout_id = 0; /* the source goes away by returning false */
  c->finish();
  return G_SOURCE_REMOVE;
}

void
HttpTransport::Conn::read_cb(GObject* source, GAsyncResult* res, gpointer data)
{
  auto const c = static_cast<Conn*>(data);

  GError* error = nullptr;
  GBytes* bytes = g_input_stream_read_bytes_finish(G_INPUT_STREAM(source), res, &error);
  g_clear_error(&error);

  gsize len = 0;
  gconstpointer const p = bytes ? g_bytes_get_data(bytes, &len) : nullptr;
  if (!bytes || len == 0 || c->done) {
    /* Error, cancelled, or EOF before a complete request. */
    if (bytes)
      g_bytes_unref(bytes);
    c->finish();
    c->unref();
    return;
  }

  c->buf.append(static_cast<char const*>(p), len);
  g_bytes_unref(bytes);

  if (c->need_more_data() && !c->done && !c->responding)
    c->start_read();

  c->unref();
}

/* Parse the request line and headers in buf[0, header_end). */
bool
HttpTransport::Conn::parse_head()
{
  std::string const head = buf.substr(0, header_end);
  size_t pos = 0;
  bool first = true;

  while (pos <= head.size()) {
    auto eol = head.find("\r\n", pos);
    if (eol == std::string::npos)
      eol = head.size();
    std::string const line = head.substr(pos, eol - pos);
    pos = eol + 2;

    if (first) {
      first = false;
      auto const sp1 = line.find(' ');
      auto const sp2 = sp1 == std::string::npos ? sp1 : line.find(' ', sp1 + 1);
      if (sp2 == std::string::npos)
        return false;
      method = line.substr(0, sp1);
      target = line.substr(sp1 + 1, sp2 - sp1 - 1);
      if (line.compare(sp2 + 1, 7, "HTTP/1.") != 0 || method.empty() || target.empty())
        return false;
      continue;
    }

    if (line.empty())
      continue;
    auto const colon = line.find(':');
    if (colon == std::string::npos || colon == 0)
      return false;
    headers[lowercase(line.substr(0, colon))] = trim(line.substr(colon + 1));
  }

  return !first;
}

/* Returns true if more bytes must be read. Otherwise the request was either
 * dispatched or answered with an error. */
bool
HttpTransport::Conn::need_more_data()
{
  if (header_end == std::string::npos) {
    auto const end = buf.find("\r\n\r\n");
    if (end == std::string::npos) {
      if (buf.size() > max_header_bytes) {
        respond(431, "Request Header Fields Too Large", "text/plain", "Headers too large\n");
        return false;
      }
      return true;
    }
    if (end > max_header_bytes) {
      respond(431, "Request Header Fields Too Large", "text/plain", "Headers too large\n");
      return false;
    }
    header_end = end;

    if (!parse_head()) {
      respond(400, "Bad Request", "text/plain", "Malformed request\n");
      return false;
    }

    if (headers.count("transfer-encoding")) {
      respond(400, "Bad Request", "text/plain", "Transfer-Encoding is not supported\n");
      return false;
    }

    auto const cl = header("content-length");
    if (!cl.empty()) {
      if (cl.size() > 9 || cl.find_first_not_of("0123456789") != std::string::npos) {
        respond(400, "Bad Request", "text/plain", "Bad Content-Length\n");
        return false;
      }
      body_length = static_cast<size_t>(g_ascii_strtoull(cl.c_str(), nullptr, 10));
      if (body_length > max_body_bytes) {
        respond(413, "Content Too Large", "text/plain", "Body too large\n");
        return false;
      }
    } else if (method == "POST") {
      respond(411, "Length Required", "text/plain", "Content-Length required\n");
      return false;
    }
  }

  if (buf.size() < header_end + 4 + body_length)
    return true;

  process();
  return false;
}

void
HttpTransport::Conn::process()
{
  /* DNS rebinding protection (MCP transport requirement). */
  auto const host = header("host");
  if (host.empty() || !is_loopback_host(host)) {
    respond(403, "Forbidden", "text/plain", "Invalid Host header\n");
    return;
  }
  auto const origin = headers.find("origin");
  if (origin != headers.end() && !origin_is_loopback(origin->second)) {
    respond(403, "Forbidden", "text/plain", "Invalid Origin header\n");
    return;
  }

  /* Authentication */
  auto const auth = header("authorization");
  static char const bearer[] = "Bearer ";
  bool authorised = false;
  if (auth.size() > sizeof bearer - 1 &&
      g_ascii_strncasecmp(auth.c_str(), bearer, sizeof bearer - 1) == 0)
    authorised = secure_equals(trim(auth.substr(sizeof bearer - 1)), transport->m_token);
  if (!authorised) {
    respond(401, "Unauthorized", "text/plain", "Unauthorized\n",
            "WWW-Authenticate: Bearer realm=\"gnome-terminal\"\r\n");
    return;
  }

  if (target != endpoint_path) {
    respond(404, "Not Found", "text/plain", "Not found\n");
    return;
  }

  /* We never open server-to-client SSE streams, and have no sessions. */
  if (method != "POST") {
    respond(405, "Method Not Allowed", "text/plain", "Use POST\n", "Allow: POST\r\n");
    return;
  }

  std::string reply;
  auto const body = std::string_view(buf).substr(header_end + 4, body_length);
  switch (transport->m_server.handle_message(body, reply)) {
  case Server::Outcome::NoResponse:
    respond(202, "Accepted", "", "");
    break;
  case Server::Outcome::Response:
    respond(200, "OK", "application/json", reply);
    break;
  case Server::Outcome::ParseError:
    respond(400, "Bad Request", "application/json", reply);
    break;
  }
}

void
HttpTransport::Conn::respond(int status, char const* reason,
                             std::string const& content_type,
                             std::string const& body,
                             std::string const& extra_headers)
{
  if (responding || done)
    return;
  responding = true;

  auto const out = new std::string;
  *out = "HTTP/1.1 " + std::to_string(status) + " " + reason + "\r\n";
  if (!content_type.empty())
    *out += "Content-Type: " + content_type + (content_type == "application/json" ? "\r\n" : "; charset=utf-8\r\n");
  *out += "Content-Length: " + std::to_string(body.size()) + "\r\n";
  *out += "Cache-Control: no-store\r\n";
  *out += "X-Content-Type-Options: nosniff\r\n";
  *out += "Connection: close\r\n";
  *out += extra_headers;
  *out += "\r\n";
  *out += body;

  g_output_stream_write_all_async(g_io_stream_get_output_stream(G_IO_STREAM(sock)),
                                  out->data(), out->size(), G_PRIORITY_DEFAULT, cancel,
                                  write_cb, new std::pair<Conn*, std::string*>(ref(), out));
}

void
HttpTransport::Conn::write_cb(GObject* source, GAsyncResult* res, gpointer data)
{
  auto const pair = static_cast<std::pair<Conn*, std::string*>*>(data);
  auto const c = pair->first;

  GError* error = nullptr;
  gsize written = 0;
  g_output_stream_write_all_finish(G_OUTPUT_STREAM(source), res, &written, &error);
  g_clear_error(&error);

  delete pair->second;
  delete pair;

  c->finish();
  c->unref();
}

/* HttpTransport */

HttpTransport::HttpTransport(Server& server, std::string token)
  : m_server(server),
    m_token(std::move(token))
{
}

HttpTransport::~HttpTransport()
{
  stop();
}

std::string
HttpTransport::generate_token()
{
  unsigned char raw[32];
  auto const f = fopen("/dev/urandom", "rb");
  if (!f)
    return {};
  bool const ok = fread(raw, 1, sizeof raw, f) == sizeof raw;
  fclose(f);
  if (!ok)
    return {};

  std::string token;
  for (auto b : raw) {
    char hex[3];
    g_snprintf(hex, sizeof hex, "%02x", b);
    token += hex;
  }
  return token;
}

bool
HttpTransport::start(guint16 port, GError** error)
{
  if (m_service)
    return true;
  if (m_token.empty()) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                        "Could not generate an access token");
    return false;
  }

  auto service = g_socket_service_new();

  GInetAddress* loopback = g_inet_address_new_loopback(G_SOCKET_FAMILY_IPV4);
  GSocketAddress* address = g_inet_socket_address_new(loopback, port);
  g_object_unref(loopback);

  GSocketAddress* effective = nullptr;
  bool const ok = g_socket_listener_add_address(G_SOCKET_LISTENER(service), address,
                                                G_SOCKET_TYPE_STREAM,
                                                G_SOCKET_PROTOCOL_DEFAULT,
                                                nullptr, &effective, error);
  g_object_unref(address);
  if (!ok) {
    g_object_unref(service);
    return false;
  }

  m_port = g_inet_socket_address_get_port(G_INET_SOCKET_ADDRESS(effective));
  g_object_unref(effective);

  g_signal_connect(service, "incoming", G_CALLBACK(incoming_cb), this);
  g_socket_service_start(service);
  m_service = service;
  return true;
}

void
HttpTransport::stop()
{
  if (m_service) {
    g_socket_service_stop(m_service);
    g_socket_listener_close(G_SOCKET_LISTENER(m_service));
    g_signal_handlers_disconnect_by_data(m_service, this);
    g_object_unref(m_service);
    m_service = nullptr;
  }
  m_port = 0;

  /* detach() erases from m_conns, so iterate over a copy. */
  auto const conns = m_conns;
  for (auto c : conns) {
    c->ref();
    c->detach();
    c->unref();
  }
}

gboolean
HttpTransport::incoming_cb(GSocketService*, GSocketConnection* connection,
                           GObject*, gpointer data)
{
  auto const self = static_cast<HttpTransport*>(data);

  if (self->m_conns.size() >= max_connections)
    return TRUE; /* handled: the signal's own reference closes the socket */

  auto const c = new Conn(self, connection);
  c->timeout_id = g_timeout_add_seconds_full(G_PRIORITY_DEFAULT, request_timeout_seconds,
                                             Conn::timeout_cb, c->ref(),
                                             [](gpointer d) { static_cast<Conn*>(d)->unref(); });
  c->start_read();
  c->unref(); /* the initial reference */
  return TRUE;
}

} // namespace terminal_mcp
