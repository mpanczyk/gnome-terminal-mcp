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

#pragma once

#include <gio/gio.h>

#include "terminal-app.hh"

G_BEGIN_DECLS

typedef struct _TerminalMcpService TerminalMcpService;

/*
 * Creates the MCP service. It stays dormant unless the
 * "mcp-server-enabled" setting is true, and follows changes to that
 * setting and to "mcp-server-port" at runtime.
 */
TerminalMcpService* terminal_mcp_service_new (TerminalApp* app,
                                              GSettings* settings);

void terminal_mcp_service_free (TerminalMcpService* service);

G_END_DECLS
