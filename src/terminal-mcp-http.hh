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
 * MCP "Streamable HTTP" transport (POST-only subset) on top of GIO.
 *
 * Security model: the screen contents of a terminal are sensitive, so
 *  - the listener only binds to 127.0.0.1;
 *  - every request must carry "Authorization: Bearer <token>", where the
 *    token is random per start and only published in a 0600 file;
 *  - Host and Origin headers are validated to defeat DNS rebinding.
 *
 * Everything runs in the thread-default main context; the Backend is
 * therefore only ever called from the main thread.
 */

#pragma once

#include <set>
#include <string>

#include <gio/gio.h>

#include "terminal-mcp-server.hh"

namespace terminal_mcp {

class HttpTransport {
public:
  HttpTransport(Server& server, std::string token);
  ~HttpTransport();

  HttpTransport(HttpTransport const&) = delete;
  HttpTransport& operator=(HttpTransport const&) = delete;

  /* Start listening on 127.0.0.1:@port (0 = pick a free port). */
  bool start(guint16 port, GError** error);
  void stop();

  bool running() const noexcept { return m_service != nullptr; }
  guint16 port() const noexcept { return m_port; }
  std::string const& token() const noexcept { return m_token; }

  /* Random 256-bit token, hex encoded. Empty on failure. */
  static std::string generate_token();

  struct Conn; /* implementation detail */

private:
  static gboolean incoming_cb(GSocketService*, GSocketConnection*, GObject*, gpointer);

  Server& m_server;
  std::string m_token;
  GSocketService* m_service{nullptr};
  guint16 m_port{0};
  std::set<Conn*> m_conns;
};

} // namespace terminal_mcp
