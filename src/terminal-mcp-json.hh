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
 * A minimal JSON value type with parser and serialiser, just enough for
 * the MCP (JSON-RPC 2.0) server. Depends only on the C++ standard library
 * and GLib (for UTF-8 validation).
 */

#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace terminal_mcp {

class Json {
public:
  enum class Type { Null, Bool, Number, String, Array, Object };

  using Array = std::vector<Json>;
  using Member = std::pair<std::string, Json>;
  using Object = std::vector<Member>; /* insertion-ordered */

  Json() = default;

  static Json null() { return Json(); }
  static Json boolean(bool b);
  static Json number(double d);
  static Json string(std::string s);
  static Json array();
  static Json object();

  Type type() const noexcept { return m_type; }
  bool is_null() const noexcept { return m_type == Type::Null; }
  bool is_bool() const noexcept { return m_type == Type::Bool; }
  bool is_number() const noexcept { return m_type == Type::Number; }
  bool is_string() const noexcept { return m_type == Type::String; }
  bool is_array() const noexcept { return m_type == Type::Array; }
  bool is_object() const noexcept { return m_type == Type::Object; }

  bool as_bool() const noexcept { return m_bool; }
  double as_number() const noexcept { return m_number; }
  std::string const& as_string() const noexcept { return m_string; }
  Array const& items() const noexcept { return m_array; }
  Object const& members() const noexcept { return m_object; }

  /* Object access. Returns nullptr if not an object or key is missing. */
  Json const* find(std::string_view key) const noexcept;

  /* Builders (only valid on arrays / objects respectively). */
  Json& push(Json v);
  Json& set(std::string key, Json v); /* replaces an existing key */

  /* Typed lookups with defaults; a wrong type yields the default. */
  std::string get_string(std::string_view key, std::string def = {}) const;
  double get_number(std::string_view key, double def) const;
  bool get_bool(std::string_view key, bool def) const;

  /* Serialise to compact JSON. Invalid UTF-8 in strings is replaced. */
  std::string dump() const;

  /* Parse. Returns false and sets @error on failure. Nesting limited. */
  static bool parse(std::string_view text, Json& out, std::string& error);

private:
  void dump_to(std::string& out) const;

  Type m_type{Type::Null};
  bool m_bool{false};
  double m_number{0};
  std::string m_string;
  Array m_array;
  Object m_object;
};

} // namespace terminal_mcp
