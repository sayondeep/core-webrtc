// message.cpp — Step C1.18a: well-formed HTTP/2 messages. See message.h.

#include "http2/message.h"

#include <cctype>
#include <cstdlib>

namespace wr::http2 {

namespace {

bool fail(std::string* why, const std::string& text) {
  if (why) *why = text;
  return false;
}

// The rules every header list shares; `pseudo_ok` says which pseudo-headers this kind allows.
template <typename PseudoOk>
bool common(const hpack::HeaderList& headers, PseudoOk pseudo_ok, int64_t* content_length, std::string* why) {
  bool regular_seen = false;
  std::string seen;  // pseudo-headers so far, for duplicates
  for (const auto& h : headers) {
    if (h.name.empty()) return fail(why, "an empty field name");
    for (char c : h.name)
      if (std::isupper(static_cast<unsigned char>(c))) return fail(why, "an uppercase field name: " + h.name);
    if (h.name[0] == ':') {
      if (regular_seen) return fail(why, "a pseudo-header after a regular field: " + h.name);
      if (!pseudo_ok(h.name)) return fail(why, "a pseudo-header not allowed here: " + h.name);
      if (seen.find(" " + h.name + " ") != std::string::npos) return fail(why, "a pseudo-header twice: " + h.name);
      seen += " " + h.name + " ";
      continue;
    }
    regular_seen = true;
    if (h.name == "connection" || h.name == "keep-alive" || h.name == "proxy-connection" ||
        h.name == "transfer-encoding" || h.name == "upgrade")
      return fail(why, "a connection-specific field: " + h.name);
    if (h.name == "te" && h.value != "trailers") return fail(why, "te with a value other than \"trailers\"");
    if (h.name == "content-length" && content_length) {
      if (h.value.empty() || h.value.size() > 18) return fail(why, "a bad content-length");
      int64_t v = 0;
      for (char c : h.value) {
        if (!std::isdigit(static_cast<unsigned char>(c))) return fail(why, "a bad content-length");
        v = v * 10 + (c - '0');
      }
      if (*content_length >= 0 && *content_length != v) return fail(why, "two different content-lengths");
      *content_length = v;
    }
  }
  return true;
}

}  // namespace

bool check_request(const hpack::HeaderList& headers, RequestInfo* info, std::string* why) {
  RequestInfo r;
  auto pseudo = [](const std::string& n) { return n == ":method" || n == ":scheme" || n == ":authority" || n == ":path"; };
  if (!common(headers, pseudo, &r.content_length, why)) return false;
  for (const auto& h : headers) {
    if (h.name == ":method") r.method = h.value;
    else if (h.name == ":scheme") r.scheme = h.value;
    else if (h.name == ":authority") r.authority = h.value;
    else if (h.name == ":path") r.path = h.value;
  }
  bool has_method = false, has_scheme = false, has_path = false;
  for (const auto& h : headers) {
    has_method |= h.name == ":method";
    has_scheme |= h.name == ":scheme";
    has_path |= h.name == ":path";
  }
  if (!has_method) return fail(why, "no :method");
  if (r.method != "CONNECT") {  // §8.5: CONNECT has only :method and :authority
    if (!has_scheme) return fail(why, "no :scheme");
    if (!has_path) return fail(why, "no :path");
    if (r.path.empty()) return fail(why, "an empty :path");
  }
  if (info) *info = r;
  return true;
}

bool check_trailers(const hpack::HeaderList& headers, std::string* why) {
  return common(headers, [](const std::string&) { return false; }, nullptr, why);
}

bool check_response(const hpack::HeaderList& headers, int* status, int64_t* content_length, std::string* why) {
  int64_t length = -1;
  if (!common(headers, [](const std::string& n) { return n == ":status"; }, &length, why)) return false;
  int s = -1;
  for (const auto& h : headers)
    if (h.name == ":status") {
      if (h.value.size() != 3) return fail(why, "a bad :status");
      s = std::atoi(h.value.c_str());
    }
  if (s < 100 || s > 599) return fail(why, "no :status");
  if (status) *status = s;
  if (content_length) *content_length = length;
  return true;
}

}  // namespace wr::http2
