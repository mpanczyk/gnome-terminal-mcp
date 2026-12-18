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

#include "terminal-mcp-json.hh"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <glib.h>

namespace terminal_mcp {

/* Construction & access */

Json Json::boolean(bool b)
{
  Json j;
  j.m_type = Type::Bool;
  j.m_bool = b;
  return j;
}

Json Json::number(double d)
{
  Json j;
  j.m_type = Type::Number;
  j.m_number = d;
  return j;
}

Json Json::string(std::string s)
{
  Json j;
  j.m_type = Type::String;
  j.m_string = std::move(s);
  return j;
}

Json Json::array()
{
  Json j;
  j.m_type = Type::Array;
  return j;
}

Json Json::object()
{
  Json j;
  j.m_type = Type::Object;
  return j;
}

Json const* Json::find(std::string_view key) const noexcept
{
  if (m_type != Type::Object)
    return nullptr;
  for (auto const& m : m_object)
    if (m.first == key)
      return &m.second;
  return nullptr;
}

Json& Json::push(Json v)
{
  if (m_type == Type::Array)
    m_array.push_back(std::move(v));
  return *this;
}

Json& Json::set(std::string key, Json v)
{
  if (m_type != Type::Object)
    return *this;
  for (auto& m : m_object) {
    if (m.first == key) {
      m.second = std::move(v);
      return *this;
    }
  }
  m_object.emplace_back(std::move(key), std::move(v));
  return *this;
}

std::string Json::get_string(std::string_view key, std::string def) const
{
  auto const v = find(key);
  return (v && v->is_string()) ? v->as_string() : def;
}

double Json::get_number(std::string_view key, double def) const
{
  auto const v = find(key);
  return (v && v->is_number()) ? v->as_number() : def;
}

bool Json::get_bool(std::string_view key, bool def) const
{
  auto const v = find(key);
  return (v && v->is_bool()) ? v->as_bool() : def;
}

/* Serialisation */

static void
append_escaped(std::string& out, std::string const& s)
{
  char* valid = nullptr;
  char const* p = s.c_str();
  char const* end = p + s.size();
  if (!g_utf8_validate(p, s.size(), nullptr)) {
    valid = g_utf8_make_valid(p, s.size());
    p = valid;
    end = p + strlen(valid);
  }

  out.push_back('"');
  for (; p < end; ++p) {
    auto const c = static_cast<unsigned char>(*p);
    switch (c) {
    case '"':  out += "\\\""; break;
    case '\\': out += "\\\\"; break;
    case '\b': out += "\\b"; break;
    case '\f': out += "\\f"; break;
    case '\n': out += "\\n"; break;
    case '\r': out += "\\r"; break;
    case '\t': out += "\\t"; break;
    default:
      if (c < 0x20 || c == 0x7f) {
        char buf[8];
        g_snprintf(buf, sizeof buf, "\\u%04x", c);
        out += buf;
      } else {
        out.push_back(static_cast<char>(c));
      }
    }
  }
  out.push_back('"');

  g_free(valid);
}

void Json::dump_to(std::string& out) const
{
  switch (m_type) {
  case Type::Null:
    out += "null";
    break;
  case Type::Bool:
    out += m_bool ? "true" : "false";
    break;
  case Type::Number: {
    char buf[40];
    if (!std::isfinite(m_number)) {
      out += "null"; /* JSON has no NaN/Inf */
    } else if (m_number == std::floor(m_number) && std::fabs(m_number) < 1e15) {
      g_snprintf(buf, sizeof buf, "%lld", static_cast<long long>(m_number));
      out += buf;
    } else {
      /* Locale-independent */
      g_ascii_formatd(buf, sizeof buf, "%.17g", m_number);
      out += buf;
    }
    break;
  }
  case Type::String:
    append_escaped(out, m_string);
    break;
  case Type::Array: {
    out.push_back('[');
    bool first = true;
    for (auto const& v : m_array) {
      if (!first)
        out.push_back(',');
      first = false;
      v.dump_to(out);
    }
    out.push_back(']');
    break;
  }
  case Type::Object: {
    out.push_back('{');
    bool first = true;
    for (auto const& m : m_object) {
      if (!first)
        out.push_back(',');
      first = false;
      append_escaped(out, m.first);
      out.push_back(':');
      m.second.dump_to(out);
    }
    out.push_back('}');
    break;
  }
  }
}

std::string Json::dump() const
{
  std::string out;
  dump_to(out);
  return out;
}

/* Parsing */

namespace {

constexpr int max_depth = 64;

class Parser {
public:
  explicit Parser(std::string_view t) : m_text(t) {}

  bool parse_document(Json& out, std::string& error)
  {
    skip_ws();
    if (!parse_value(out, 0)) {
      error = m_error;
      return false;
    }
    skip_ws();
    if (m_pos != m_text.size()) {
      error = fail("trailing characters");
      return false;
    }
    return true;
  }

private:
  std::string_view m_text;
  size_t m_pos{0};
  std::string m_error;

  std::string const& fail(char const* msg)
  {
    m_error = std::string(msg) + " at offset " + std::to_string(m_pos);
    return m_error;
  }

  bool eof() const { return m_pos >= m_text.size(); }
  char peek() const { return m_text[m_pos]; }

  void skip_ws()
  {
    while (!eof()) {
      char const c = peek();
      if (c == ' ' || c == '\t' || c == '\n' || c == '\r')
        ++m_pos;
      else
        break;
    }
  }

  bool consume_literal(char const* lit)
  {
    auto const n = strlen(lit);
    if (m_text.compare(m_pos, n, lit) != 0)
      return false;
    m_pos += n;
    return true;
  }

  bool parse_value(Json& out, int depth)
  {
    if (depth > max_depth) {
      fail("nesting too deep");
      return false;
    }
    if (eof()) {
      fail("unexpected end of input");
      return false;
    }

    switch (peek()) {
    case 'n':
      if (!consume_literal("null")) break;
      out = Json::null();
      return true;
    case 't':
      if (!consume_literal("true")) break;
      out = Json::boolean(true);
      return true;
    case 'f':
      if (!consume_literal("false")) break;
      out = Json::boolean(false);
      return true;
    case '"': {
      std::string s;
      if (!parse_string(s))
        return false;
      out = Json::string(std::move(s));
      return true;
    }
    case '[':
      return parse_array(out, depth);
    case '{':
      return parse_object(out, depth);
    default:
      if (peek() == '-' || (peek() >= '0' && peek() <= '9'))
        return parse_number(out);
      break;
    }

    fail("unexpected token");
    return false;
  }

  bool parse_number(Json& out)
  {
    /* Validate against the JSON grammar, then use strtod on a copy. */
    size_t const start = m_pos;
    if (peek() == '-')
      ++m_pos;
    if (eof()) { fail("bad number"); return false; }
    if (peek() == '0') {
      ++m_pos;
    } else if (peek() >= '1' && peek() <= '9') {
      while (!eof() && peek() >= '0' && peek() <= '9') ++m_pos;
    } else {
      fail("bad number");
      return false;
    }
    if (!eof() && peek() == '.') {
      ++m_pos;
      size_t const d = m_pos;
      while (!eof() && peek() >= '0' && peek() <= '9') ++m_pos;
      if (m_pos == d) { fail("bad number"); return false; }
    }
    if (!eof() && (peek() == 'e' || peek() == 'E')) {
      ++m_pos;
      if (!eof() && (peek() == '+' || peek() == '-')) ++m_pos;
      size_t const d = m_pos;
      while (!eof() && peek() >= '0' && peek() <= '9') ++m_pos;
      if (m_pos == d) { fail("bad number"); return false; }
    }

    std::string const tmp(m_text.substr(start, m_pos - start));
    out = Json::number(g_ascii_strtod(tmp.c_str(), nullptr));
    return true;
  }

  bool parse_hex4(unsigned& v)
  {
    if (m_pos + 4 > m_text.size())
      return false;
    v = 0;
    for (int i = 0; i < 4; ++i) {
      char const c = m_text[m_pos++];
      v <<= 4;
      if (c >= '0' && c <= '9') v |= static_cast<unsigned>(c - '0');
      else if (c >= 'a' && c <= 'f') v |= static_cast<unsigned>(c - 'a' + 10);
      else if (c >= 'A' && c <= 'F') v |= static_cast<unsigned>(c - 'A' + 10);
      else return false;
    }
    return true;
  }

  static void append_utf8(std::string& s, gunichar c)
  {
    char buf[8];
    auto const n = g_unichar_to_utf8(c, buf);
    s.append(buf, static_cast<size_t>(n));
  }

  bool parse_string(std::string& out)
  {
    ++m_pos; /* opening quote */
    for (;;) {
      if (eof()) { fail("unterminated string"); return false; }
      auto const c = static_cast<unsigned char>(m_text[m_pos++]);
      if (c == '"')
        break;
      if (c < 0x20) { fail("control character in string"); return false; }
      if (c != '\\') {
        out.push_back(static_cast<char>(c));
        continue;
      }
      if (eof()) { fail("bad escape"); return false; }
      char const e = m_text[m_pos++];
      switch (e) {
      case '"':  out.push_back('"'); break;
      case '\\': out.push_back('\\'); break;
      case '/':  out.push_back('/'); break;
      case 'b':  out.push_back('\b'); break;
      case 'f':  out.push_back('\f'); break;
      case 'n':  out.push_back('\n'); break;
      case 'r':  out.push_back('\r'); break;
      case 't':  out.push_back('\t'); break;
      case 'u': {
        unsigned u;
        if (!parse_hex4(u)) { fail("bad \\u escape"); return false; }
        if (u >= 0xD800 && u <= 0xDBFF) {
          unsigned lo;
          if (m_pos + 2 > m_text.size() || m_text[m_pos] != '\\' || m_text[m_pos + 1] != 'u') {
            fail("lone surrogate"); return false;
          }
          m_pos += 2;
          if (!parse_hex4(lo) || lo < 0xDC00 || lo > 0xDFFF) {
            fail("bad surrogate pair"); return false;
          }
          u = 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00);
        } else if (u >= 0xDC00 && u <= 0xDFFF) {
          fail("lone surrogate"); return false;
        }
        if (u == 0) { fail("NUL in string"); return false; }
        append_utf8(out, u);
        break;
      }
      default:
        fail("bad escape");
        return false;
      }
    }

    if (!g_utf8_validate(out.data(), static_cast<gssize>(out.size()), nullptr)) {
      fail("invalid UTF-8");
      return false;
    }
    return true;
  }

  bool parse_array(Json& out, int depth)
  {
    ++m_pos; /* [ */
    out = Json::array();
    skip_ws();
    if (!eof() && peek() == ']') {
      ++m_pos;
      return true;
    }
    for (;;) {
      skip_ws();
      Json v;
      if (!parse_value(v, depth + 1))
        return false;
      out.push(std::move(v));
      skip_ws();
      if (eof()) { fail("unterminated array"); return false; }
      char const c = m_text[m_pos++];
      if (c == ']')
        return true;
      if (c != ',') { --m_pos; fail("expected ',' or ']'"); return false; }
    }
  }

  bool parse_object(Json& out, int depth)
  {
    ++m_pos; /* { */
    out = Json::object();
    skip_ws();
    if (!eof() && peek() == '}') {
      ++m_pos;
      return true;
    }
    for (;;) {
      skip_ws();
      if (eof() || peek() != '"') { fail("expected object key"); return false; }
      std::string key;
      if (!parse_string(key))
        return false;
      skip_ws();
      if (eof() || m_text[m_pos] != ':') { fail("expected ':'"); return false; }
      ++m_pos;
      skip_ws();
      Json v;
      if (!parse_value(v, depth + 1))
        return false;
      out.set(std::move(key), std::move(v));
      skip_ws();
      if (eof()) { fail("unterminated object"); return false; }
      char const c = m_text[m_pos++];
      if (c == '}')
        return true;
      if (c != ',') { --m_pos; fail("expected ',' or '}'"); return false; }
    }
  }
};

} // anonymous namespace

bool Json::parse(std::string_view text, Json& out, std::string& error)
{
  Parser p(text);
  Json tmp;
  if (!p.parse_document(tmp, error))
    return false;
  out = std::move(tmp);
  return true;
}

} // namespace terminal_mcp
