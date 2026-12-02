// xml.cpp — Step C1.7: a small XML reader. See xml.h.

#include "dash/xml.h"

#include <cstdint>

namespace wr::dash {

const std::string* XmlElement::attribute(std::string_view n) const {
  for (const auto& a : attributes)
    if (a.first == n) return &a.second;
  return nullptr;
}

const XmlElement* XmlElement::child(std::string_view n) const {
  for (const XmlElement& c : children)
    if (c.name == n) return &c;
  return nullptr;
}

namespace {

constexpr int kMaxDepth = 32;

struct Parser {
  std::string_view s;
  size_t i = 0;
  std::string error;

  bool fail(const std::string& what) {
    if (error.empty()) {
      size_t line = 1;
      for (size_t k = 0; k < i && k < s.size(); k++) line += s[k] == '\n';
      error = "line " + std::to_string(line) + ": " + what;
    }
    return false;
  }
  bool at(std::string_view word) const { return s.substr(i, word.size()) == word; }
  static bool space(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }
  void skip_space() {
    while (i < s.size() && space(s[i])) i++;
  }
  static bool name_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.' || c == ':';
  }
  bool name(std::string& out) {
    size_t start = i;
    while (i < s.size() && name_char(s[i])) i++;
    if (i == start) return fail("a name was expected");
    out = std::string(s.substr(start, i - start));
    return true;
  }

  // Text with entities replaced: &amp; -> &   &#x26; -> &
  bool unescape(std::string_view raw, std::string& out) {
    out.clear();
    for (size_t k = 0; k < raw.size(); k++) {
      if (raw[k] != '&') {
        out += raw[k];
        continue;
      }
      size_t end = raw.find(';', k);
      if (end == std::string_view::npos) return fail("'&' without ';'");
      std::string_view e = raw.substr(k + 1, end - k - 1);
      if (e == "amp") out += '&';
      else if (e == "lt") out += '<';
      else if (e == "gt") out += '>';
      else if (e == "quot") out += '"';
      else if (e == "apos") out += '\'';
      else if (e.size() >= 2 && e[0] == '#') {
        bool hex = e[1] == 'x';
        uint32_t code = 0;
        std::string_view digits = e.substr(hex ? 2 : 1);
        if (digits.empty() || digits.size() > 6) return fail("bad character reference");
        for (char c : digits) {
          uint32_t d = c >= '0' && c <= '9' ? uint32_t(c - '0') : hex && c >= 'a' && c <= 'f' ? uint32_t(c - 'a' + 10)
                                                                : hex && c >= 'A' && c <= 'F' ? uint32_t(c - 'A' + 10) : 99;
          if (d == 99) return fail("bad character reference");
          code = code * (hex ? 16 : 10) + d;
        }
        if (code == 0 || code > 0x7f) return fail("character reference outside ASCII");  // URLs and numbers need no more
        out += char(code);
      } else {
        return fail("unknown entity &" + std::string(e) + ";");  // would need a DOCTYPE, which we refuse
      }
      k = end;
    }
    return true;
  }

  // Comments between elements. False (with an error) for what we refuse.
  bool skip_misc() {
    for (;;) {
      skip_space();
      if (at("<!--")) {
        size_t end = s.find("-->", i + 4);
        if (end == std::string_view::npos) return fail("comment never closed");
        i = end + 3;
      } else if (at("<!DOCTYPE")) {
        return fail("<!DOCTYPE> is not accepted");
      } else if (at("<![CDATA[")) {
        return fail("CDATA is not accepted");
      } else if (at("<?")) {
        return fail("processing instructions are not accepted");
      } else {
        return true;
      }
    }
  }

  bool element(XmlElement& e, int depth) {
    if (depth > kMaxDepth) return fail("elements nested too deep");
    if (i >= s.size() || s[i] != '<') return fail("'<' was expected");
    i++;
    if (!name(e.name)) return false;

    // attributes
    for (;;) {
      size_t before = i;
      skip_space();
      if (i >= s.size()) return fail("element <" + e.name + "> never closed");
      if (s[i] == '>' || at("/>")) break;
      if (i == before) return fail("space expected between attributes");
      std::string key, value;
      if (!name(key)) return false;
      skip_space();
      if (i >= s.size() || s[i] != '=') return fail("attribute " + key + " has no value");
      i++;
      skip_space();
      if (i >= s.size() || (s[i] != '"' && s[i] != '\'')) return fail("attribute values are quoted");
      char quote = s[i++];
      size_t end = s.find(quote, i);
      if (end == std::string_view::npos) return fail("attribute " + key + ": quote never closed");
      std::string_view raw = s.substr(i, end - i);
      if (raw.find('<') != std::string_view::npos) return fail("'<' inside an attribute value");
      if (!unescape(raw, value)) return false;
      if (e.attribute(key)) return fail("attribute " + key + " twice");
      e.attributes.emplace_back(std::move(key), std::move(value));
      i = end + 1;
    }
    if (at("/>")) {  // <Representation .../>
      i += 2;
      return true;
    }
    i++;  // '>'

    // content: text and child elements, up to </name>
    std::string raw_text;
    for (;;) {
      size_t lt = s.find('<', i);
      if (lt == std::string_view::npos) return fail("element <" + e.name + "> never closed");
      raw_text += std::string(s.substr(i, lt - i));
      i = lt;
      if (at("</")) {
        i += 2;
        std::string closing;
        if (!name(closing)) return false;
        if (closing != e.name) return fail("</" + closing + "> closes <" + e.name + ">");
        skip_space();
        if (i >= s.size() || s[i] != '>') return fail("'>' was expected");
        i++;
        break;
      }
      if (at("<!") || at("<?")) {
        if (!skip_misc()) return false;
        continue;
      }
      XmlElement child;
      if (!element(child, depth + 1)) return false;
      e.children.push_back(std::move(child));
    }
    // trim, then unescape
    size_t a = 0, b = raw_text.size();
    while (a < b && space(raw_text[a])) a++;
    while (b > a && space(raw_text[b - 1])) b--;
    return unescape(std::string_view(raw_text).substr(a, b - a), e.text);
  }
};

}  // namespace

std::optional<XmlElement> parse_xml(std::string_view text, std::string* error) {
  Parser p;
  p.s = text;
  if (p.at("\xef\xbb\xbf")) p.i = 3;  // UTF-8 byte order mark
  p.skip_space();
  if (p.at("<?xml")) {  // the declaration: only allowed here, at the start
    size_t end = text.find("?>", p.i);
    if (end == std::string_view::npos) {
      if (error) *error = "line 1: XML declaration never closed";
      return std::nullopt;
    }
    p.i = end + 2;
  }
  XmlElement root;
  bool ok = p.skip_misc() && p.element(root, 0) && p.skip_misc();
  if (ok && p.i != text.size()) ok = p.fail("something after the root element");
  if (!ok) {
    if (error) *error = p.error;
    return std::nullopt;
  }
  return root;
}

}  // namespace wr::dash
