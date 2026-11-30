// json.h — a small JSON reader (RFC 8259), Step 14.
//
// Signaling messages are JSON:
//
//   {"type":"offer","sdp":"v=0\r\no=- 46117 2 IN IP4 127.0.0.1\r\n..."}
//   {"type":"candidate","candidate":{"candidate":"candidate:1 1 udp ...","sdpMid":"0","sdpMLineIndex":0}}
//
// Until now the browser on the other side read them. From this step our own
// C++ peer does, so it needs a parser. The one thing worth noticing: inside
// JSON an SDP is ONE string, and its line endings travel as the two-character
// escapes \r and \n. parse() turns them back into real CR LF bytes; quote()
// does the reverse when we send.
//
// This is only needed for the test harness (JSON over WebSocket). On a Matter
// camera the same SDP arrives as a plain string field of a Matter command.

#pragma once

#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace wr::json {

struct Value {
  enum class Type { Null, Bool, Number, String, Array, Object };
  Type type = Type::Null;

  bool boolean = false;
  double number = 0;
  std::string string;
  std::vector<Value> array;
  std::vector<std::pair<std::string, Value>> object;  // members in the order written

  bool is_null() const { return type == Type::Null; }
  bool is_string() const { return type == Type::String; }
  bool is_object() const { return type == Type::Object; }

  // Member of an object, or nullptr (also when this is not an object).
  const Value* get(const std::string& key) const;
  // String member, or `fallback` if absent or not a string.
  std::string str(const std::string& key, const std::string& fallback = "") const;
};

// Limits for untrusted input.
constexpr size_t kMaxDepth = 16;  // nesting of [ ] and { }

// Parse exactly one JSON value (surrounding whitespace allowed).
// nullopt on any syntax error.
std::optional<Value> parse(const std::string& text);

// A C++ string as a JSON string literal, quotes included:
//   v=0<CR><LF>  ->  "v=0\r\n"
std::string quote(const std::string& s);

}  // namespace wr::json
