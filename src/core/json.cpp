#include "core/json.h"

#include <cstdint>
#include <cstdlib>

namespace wr::json {

const Value* Value::get(const std::string& key) const {
  if (type != Type::Object) return nullptr;
  for (const auto& member : object)
    if (member.first == key) return &member.second;
  return nullptr;
}

std::string Value::str(const std::string& key, const std::string& fallback) const {
  const Value* v = get(key);
  return v && v->is_string() ? v->string : fallback;
}

// ---------------------------------------------------------------------------
// Parser: one function per kind of value, each consuming from `pos`.
// (Recursive descent — the grammar of JSON written directly as code.)
// ---------------------------------------------------------------------------

namespace {

struct Parser {
  const std::string& text;
  size_t pos = 0;

  void skip_space() {
    while (pos < text.size() && (text[pos] == ' ' || text[pos] == '\t' || text[pos] == '\n' || text[pos] == '\r')) pos++;
  }

  bool literal(const char* word) {
    size_t n = std::char_traits<char>::length(word);
    if (text.compare(pos, n, word) != 0) return false;
    pos += n;
    return true;
  }

  bool hex4(uint32_t& out) {
    if (pos + 4 > text.size()) return false;
    out = 0;
    for (int i = 0; i < 4; i++) {
      char c = text[pos++];
      uint32_t d = (c >= '0' && c <= '9') ? uint32_t(c - '0')
                 : (c >= 'a' && c <= 'f') ? uint32_t(c - 'a' + 10)
                 : (c >= 'A' && c <= 'F') ? uint32_t(c - 'A' + 10)
                 : 16;
      if (d == 16) return false;
      out = out << 4 | d;
    }
    return true;
  }

  static void append_utf8(std::string& out, uint32_t cp) {
    if (cp < 0x80) {
      out += char(cp);
    } else if (cp < 0x800) {
      out += char(0xC0 | cp >> 6);
      out += char(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
      out += char(0xE0 | cp >> 12);
      out += char(0x80 | ((cp >> 6) & 0x3F));
      out += char(0x80 | (cp & 0x3F));
    } else {
      out += char(0xF0 | cp >> 18);
      out += char(0x80 | ((cp >> 12) & 0x3F));
      out += char(0x80 | ((cp >> 6) & 0x3F));
      out += char(0x80 | (cp & 0x3F));
    }
  }

  // "..." with escapes. This is where "\r\n" (4 characters) becomes CR LF (2 bytes).
  bool string(std::string& out) {
    if (pos >= text.size() || text[pos] != '"') return false;
    pos++;
    while (pos < text.size()) {
      char c = text[pos++];
      if (c == '"') return true;
      if (static_cast<unsigned char>(c) < 0x20) return false;  // raw control characters are not allowed
      if (c != '\\') {
        out += c;
        continue;
      }
      if (pos >= text.size()) return false;
      char e = text[pos++];
      switch (e) {
        case '"': out += '"'; break;
        case '\\': out += '\\'; break;
        case '/': out += '/'; break;
        case 'b': out += '\b'; break;
        case 'f': out += '\f'; break;
        case 'n': out += '\n'; break;
        case 'r': out += '\r'; break;
        case 't': out += '\t'; break;
        case 'u': {
          uint32_t cp;
          if (!hex4(cp)) return false;
          // Characters beyond U+FFFF are written as a surrogate pair: 😀
          if (cp >= 0xD800 && cp <= 0xDBFF) {
            uint32_t low;
            if (!literal("\\u") || !hex4(low) || low < 0xDC00 || low > 0xDFFF) return false;
            cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
          } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
            return false;  // a low surrogate on its own
          }
          append_utf8(out, cp);
          break;
        }
        default:
          return false;
      }
    }
    return false;  // no closing quote
  }

  bool number(double& out) {
    // Check the shape ourselves (strtod alone would also accept "inf", "0x10", ...).
    size_t start = pos;
    if (pos < text.size() && text[pos] == '-') pos++;
    size_t digits = pos;
    while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') pos++;
    if (pos == digits) return false;
    if (pos < text.size() && text[pos] == '.') {
      size_t frac = ++pos;
      while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') pos++;
      if (pos == frac) return false;
    }
    if (pos < text.size() && (text[pos] == 'e' || text[pos] == 'E')) {
      pos++;
      if (pos < text.size() && (text[pos] == '+' || text[pos] == '-')) pos++;
      size_t exp = pos;
      while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') pos++;
      if (pos == exp) return false;
    }
    out = std::strtod(text.substr(start, pos - start).c_str(), nullptr);
    return true;
  }

  bool value(Value& out, size_t depth) {
    if (depth > kMaxDepth) return false;  // "[[[[[[..." must not exhaust the stack
    skip_space();
    if (pos >= text.size()) return false;
    char c = text[pos];

    if (c == '{') {
      out.type = Value::Type::Object;
      pos++;
      skip_space();
      if (pos < text.size() && text[pos] == '}') { pos++; return true; }
      for (;;) {
        skip_space();
        std::string key;
        if (!string(key)) return false;
        skip_space();
        if (pos >= text.size() || text[pos++] != ':') return false;
        Value member;
        if (!value(member, depth + 1)) return false;
        out.object.emplace_back(std::move(key), std::move(member));
        skip_space();
        if (pos >= text.size()) return false;
        if (text[pos] == ',') { pos++; continue; }
        if (text[pos] == '}') { pos++; return true; }
        return false;
      }
    }
    if (c == '[') {
      out.type = Value::Type::Array;
      pos++;
      skip_space();
      if (pos < text.size() && text[pos] == ']') { pos++; return true; }
      for (;;) {
        Value element;
        if (!value(element, depth + 1)) return false;
        out.array.push_back(std::move(element));
        skip_space();
        if (pos >= text.size()) return false;
        if (text[pos] == ',') { pos++; continue; }
        if (text[pos] == ']') { pos++; return true; }
        return false;
      }
    }
    if (c == '"') {
      out.type = Value::Type::String;
      return string(out.string);
    }
    if (c == 't') { out.type = Value::Type::Bool; out.boolean = true; return literal("true"); }
    if (c == 'f') { out.type = Value::Type::Bool; out.boolean = false; return literal("false"); }
    if (c == 'n') { out.type = Value::Type::Null; return literal("null"); }
    out.type = Value::Type::Number;
    return number(out.number);
  }
};

}  // namespace

std::optional<Value> parse(const std::string& text) {
  Parser p{text};
  Value v;
  if (!p.value(v, 0)) return std::nullopt;
  p.skip_space();
  if (p.pos != text.size()) return std::nullopt;  // something after the value
  return v;
}

std::string quote(const std::string& s) {
  static const char* kHex = "0123456789abcdef";
  std::string out = "\"";
  for (char c : s) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (static_cast<unsigned char>(c) < 0x20) {  // other control characters: \u00XX
          out += "\\u00";
          out += kHex[(c >> 4) & 0xF];
          out += kHex[c & 0xF];
        } else {
          out += c;
        }
    }
  }
  return out + "\"";
}

}  // namespace wr::json
