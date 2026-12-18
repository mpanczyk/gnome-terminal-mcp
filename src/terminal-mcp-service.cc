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

#include <memory>
#include <string>
#include <vector>

#include <unistd.h>

#include <glib.h>
#include <glib/gstdio.h>
#include <gio/gio.h>
#include <gtk/gtk.h>
#include <vte/vte.h>

#include "terminal-mcp-service.hh"

#include "terminal-mcp-http.hh"
#include "terminal-mcp-json.hh"
#include "terminal-mcp-server.hh"

#include "terminal-screen.hh"
#include "terminal-tab.hh"
#include "terminal-window.hh"

#define TERMINAL_SETTING_MCP_SERVER_ENABLED_KEY "mcp-server-enabled"
#define TERMINAL_SETTING_MCP_SERVER_PORT_KEY    "mcp-server-port"

#define MCP_INFO_FILE_NAME "gnome-terminal-mcp.json"

namespace {

/* Exposes the open TerminalScreens to the MCP server. Main thread only. */
class ScreenBackend final : public terminal_mcp::Backend {
public:
  explicit ScreenBackend(TerminalApp* app) : m_app(app) {}

  std::vector<terminal_mcp::TerminalInfo> list_terminals() override
  {
    std::vector<terminal_mcp::TerminalInfo> infos;

    for (auto l = gtk_application_get_windows(GTK_APPLICATION(m_app)); l; l = l->next) {
      if (!TERMINAL_IS_WINDOW(l->data))
        continue;

      auto const window = TERMINAL_WINDOW(l->data);
      auto const window_active = gtk_window_is_active(GTK_WINDOW(window));

      auto const tabs = terminal_window_list_tabs(window);
      for (auto t = tabs; t; t = t->next) {
        auto const screen = terminal_tab_get_screen(TERMINAL_TAB(t->data));
        if (!screen)
          continue;

        auto const terminal = VTE_TERMINAL(screen);
        auto const uuid = terminal_screen_get_uuid(screen);
        auto const title = terminal_screen_get_title(screen);
        auto const cwd = terminal_screen_get_current_dir(screen);

        terminal_mcp::TerminalInfo info;
        info.id = uuid ? uuid : "";
        info.title = title ? title : "";
        info.cwd = cwd ? cwd : "";
        info.columns = vte_terminal_get_column_count(terminal);
        info.rows = vte_terminal_get_row_count(terminal);
        info.visible = gtk_widget_get_mapped(GTK_WIDGET(screen));
        info.active = info.visible && window_active;
        infos.push_back(std::move(info));

        g_free(cwd);
      }
      g_list_free(tabs);
    }

    return infos;
  }

  bool get_text(std::string const& id,
                bool visible_only,
                std::string& text,
                std::string& error) override
  {
    auto const screen = terminal_app_get_screen_by_uuid(m_app, id.c_str());
    if (!screen) {
      error = "Terminal no longer exists: " + id;
      return false;
    }

    auto const terminal = VTE_TERMINAL(screen);

    if (visible_only) {
      auto const t = vte_terminal_get_text_format(terminal, VTE_FORMAT_TEXT);
      text = t ? t : "";
      g_free(t);
      return true;
    }

    /* The full record, scrollback included. This is the same data that
     * "Save Contents" writes. */
    auto const stream = g_memory_output_stream_new_resizable();
    GError* gerror = nullptr;
    bool ok = vte_terminal_write_contents_sync(terminal, stream, VTE_WRITE_DEFAULT,
                                               nullptr, &gerror);
    if (ok)
      ok = g_output_stream_close(stream, nullptr, &gerror);

    if (ok) {
      text.assign(static_cast<char const*>(g_memory_output_stream_get_data(G_MEMORY_OUTPUT_STREAM(stream))),
                  g_memory_output_stream_get_data_size(G_MEMORY_OUTPUT_STREAM(stream)));
    } else {
      error = std::string("Could not read terminal contents: ") +
              (gerror ? gerror->message : "unknown error");
    }
    g_clear_error(&gerror);
    g_object_unref(stream);
    return ok;
  }

private:
  TerminalApp* m_app;
};

} // anonymous namespace

struct _TerminalMcpService {
  TerminalApp* app;
  GSettings* settings;

  ScreenBackend backend;
  std::unique_ptr<terminal_mcp::Server> server;
  std::unique_ptr<terminal_mcp::HttpTransport> transport;
  std::string info_path;

  _TerminalMcpService(TerminalApp* a, GSettings* s)
    : app(a),
      settings(G_SETTINGS(g_object_ref(s))),
      backend(a)
  {
  }

  ~_TerminalMcpService()
  {
    g_signal_handlers_disconnect_by_data(settings, this);
    stop();
    g_object_unref(settings);
  }

  void stop()
  {
    if (transport) {
      transport.reset();
      server.reset();
      g_message("MCP server stopped");
    }
    if (!info_path.empty()) {
      g_unlink(info_path.c_str());
      info_path.clear();
    }
  }

  /* Publish the URL and token where only this user can read them. */
  bool write_info_file(guint16 port, std::string const& token)
  {
    auto const dir = g_get_user_runtime_dir();
    g_mkdir_with_parents(dir, 0700);
    auto const path = g_build_filename(dir, MCP_INFO_FILE_NAME, nullptr);

    auto info = terminal_mcp::Json::object();
    info.set("url", terminal_mcp::Json::string("http://127.0.0.1:" + std::to_string(port) + "/mcp"));
    info.set("token", terminal_mcp::Json::string(token));
    info.set("pid", terminal_mcp::Json::number(getpid()));
    auto const data = info.dump() + "\n";

    GError* error = nullptr;
    bool const ok = g_file_set_contents_full(path, data.data(), static_cast<gssize>(data.size()),
                                             G_FILE_SET_CONTENTS_CONSISTENT, 0600, &error);
    if (ok) {
      info_path = path;
    } else {
      g_warning("MCP server: could not write %s: %s", path, error->message);
      g_clear_error(&error);
    }
    g_free(path);
    return ok;
  }

  void update()
  {
    stop();

    if (!g_settings_get_boolean(settings, TERMINAL_SETTING_MCP_SERVER_ENABLED_KEY))
      return;

    auto const port = static_cast<guint16>(g_settings_get_uint(settings, TERMINAL_SETTING_MCP_SERVER_PORT_KEY));

    server = std::make_unique<terminal_mcp::Server>(backend, VERSION);
    transport = std::make_unique<terminal_mcp::HttpTransport>(
      *server, terminal_mcp::HttpTransport::generate_token());

    GError* error = nullptr;
    if (!transport->start(port, &error)) {
      g_warning("MCP server: could not listen on 127.0.0.1:%u: %s",
                static_cast<unsigned>(port), error->message);
      g_clear_error(&error);
      transport.reset();
      server.reset();
      return;
    }

    if (!write_info_file(transport->port(), transport->token())) {
      transport.reset();
      server.reset();
      return;
    }

    g_message("MCP server listening on http://127.0.0.1:%u/mcp (connection details in %s)",
              static_cast<unsigned>(transport->port()), info_path.c_str());
  }
};

static void
settings_changed_cb(GSettings* settings,
                    char const* key,
                    TerminalMcpService* service)
{
  service->update();
}

TerminalMcpService*
terminal_mcp_service_new(TerminalApp* app,
                         GSettings* settings)
{
  auto const service = new _TerminalMcpService(app, settings);

  g_signal_connect(settings, "changed::" TERMINAL_SETTING_MCP_SERVER_ENABLED_KEY,
                   G_CALLBACK(settings_changed_cb), service);
  g_signal_connect(settings, "changed::" TERMINAL_SETTING_MCP_SERVER_PORT_KEY,
                   G_CALLBACK(settings_changed_cb), service);

  service->update();
  return service;
}

void
terminal_mcp_service_free(TerminalMcpService* service)
{
  delete service;
}
