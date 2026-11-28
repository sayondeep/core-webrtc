#include "http/http.h"

#include <cctype>
#include <cstdio>
#include <cstdlib>

namespace wr::http {

static bool iequals(const std::string& a, const std::string& b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); i++)
    if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i])))
      return false;
  return true;
}

static std::string trim(const std::string& s) {
  size_t b = 0, e = s.size();
  while (b < e && (s[b] == ' ' || s[b] == '\t')) b++;
  while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t')) e--;
  return s.substr(b, e - b);
}

// ---------------------------------------------------------------------------
// Request
// ---------------------------------------------------------------------------

const std::string* Request::header(const std::string& name) const {
  for (auto& h : headers)
    if (iequals(h.first, name)) return &h.second;
  return nullptr;
}

std::string Request::path() const { return target.substr(0, target.find('?')); }

std::string Request::query(const std::string& name) const {
  size_t q = target.find('?');
  if (q == std::string::npos) return "";
  // "a=1&room=demo&b" -> walk the '&'-separated pairs.
  size_t pos = q + 1;
  while (pos <= target.size()) {
    size_t amp = target.find('&', pos);
    if (amp == std::string::npos) amp = target.size();
    std::string pair = target.substr(pos, amp - pos);
    size_t eq = pair.find('=');
    if (pair.substr(0, eq) == name) return eq == std::string::npos ? "" : pair.substr(eq + 1);
    pos = amp + 1;
  }
  return "";
}

// ---------------------------------------------------------------------------
// RequestParser
// ---------------------------------------------------------------------------

void RequestParser::reset() {
  buf_.clear();
  req_ = Request{};
  head_done_ = false;
  body_len_ = 0;
  status_ = ParseStatus::NeedMore;
}

std::string RequestParser::take_leftover() {
  std::string out = std::move(buf_);
  buf_.clear();
  return out;
}

ParseStatus RequestParser::feed(const uint8_t* data, size_t len) {
  if (status_ != ParseStatus::NeedMore) return status_;
  buf_.append(reinterpret_cast<const char*>(data), len);

  if (!head_done_) {
    // The head ends at the first empty line. It may not have fully arrived yet —
    // or it may have arrived together with the body and even the next request.
    size_t end = buf_.find("\r\n\r\n");
    if (end == std::string::npos) {
      if (buf_.size() > kMaxHeaderBytes) return status_ = ParseStatus::Error;
      return ParseStatus::NeedMore;
    }
    if (end > kMaxHeaderBytes) return status_ = ParseStatus::Error;
    if (!parse_head(buf_.substr(0, end))) return status_ = ParseStatus::Error;
    buf_.erase(0, end + 4);  // keep only what follows the head
    head_done_ = true;

    if (const std::string* cl = req_.header("Content-Length")) {
      // Digits only: reject "-1", "12abc", "" — never trust a length field.
      if (cl->empty()) return status_ = ParseStatus::Error;
      for (char c : *cl)
        if (c < '0' || c > '9') return status_ = ParseStatus::Error;
      body_len_ = std::strtoul(cl->c_str(), nullptr, 10);
      if (body_len_ > kMaxBodyBytes) return status_ = ParseStatus::Error;
    }
  }

  if (buf_.size() < body_len_) return ParseStatus::NeedMore;  // body still arriving
  req_.body = buf_.substr(0, body_len_);
  buf_.erase(0, body_len_);  // whatever remains belongs to the NEXT message
  return status_ = ParseStatus::Complete;
}

bool RequestParser::parse_head(const std::string& head) {
  // Split into lines on CRLF.
  std::vector<std::string> lines;
  size_t pos = 0;
  while (pos <= head.size()) {
    size_t eol = head.find("\r\n", pos);
    if (eol == std::string::npos) eol = head.size();
    lines.push_back(head.substr(pos, eol - pos));
    pos = eol + 2;
  }
  if (lines.empty()) return false;

  // Request line: METHOD SP TARGET SP VERSION
  const std::string& rl = lines[0];
  size_t sp1 = rl.find(' ');
  size_t sp2 = (sp1 == std::string::npos) ? std::string::npos : rl.find(' ', sp1 + 1);
  if (sp1 == std::string::npos || sp2 == std::string::npos) return false;
  req_.method = rl.substr(0, sp1);
  req_.target = rl.substr(sp1 + 1, sp2 - sp1 - 1);
  req_.version = rl.substr(sp2 + 1);
  if (req_.method.empty() || req_.target.empty() || req_.target[0] != '/') return false;
  if (req_.version.compare(0, 7, "HTTP/1.") != 0) return false;

  // Header lines: NAME ":" optional-space VALUE
  for (size_t i = 1; i < lines.size(); i++) {
    size_t colon = lines[i].find(':');
    if (colon == std::string::npos || colon == 0) return false;
    req_.headers.emplace_back(lines[i].substr(0, colon), trim(lines[i].substr(colon + 1)));
  }
  return true;
}

// ---------------------------------------------------------------------------
// Response
// ---------------------------------------------------------------------------

std::string Response::serialize() const {
  std::string out = "HTTP/1.1 " + std::to_string(status) + " " + reason + "\r\n";
  for (auto& h : headers) out += h.first + ": " + h.second + "\r\n";
  // 1xx (e.g. 101 Switching Protocols) and 204 have no body and no Content-Length.
  bool bodyless = status < 200 || status == 204;
  if (!bodyless) out += "Content-Length: " + std::to_string(body.size()) + "\r\n";
  out += "\r\n";
  if (!bodyless) out += body;
  return out;
}

Response text_response(int status, const std::string& reason, const std::string& text) {
  Response r;
  r.status = status;
  r.reason = reason;
  r.headers.emplace_back("Content-Type", "text/plain; charset=utf-8");
  r.body = text;
  return r;
}

const char* mime_type(const std::string& path) {
  auto ends_with = [&](const char* ext) {
    std::string e(ext);
    return path.size() >= e.size() && path.compare(path.size() - e.size(), e.size(), e) == 0;
  };
  if (ends_with(".html")) return "text/html; charset=utf-8";
  if (ends_with(".js")) return "text/javascript; charset=utf-8";
  if (ends_with(".css")) return "text/css; charset=utf-8";
  if (ends_with(".json")) return "application/json";
  if (ends_with(".png")) return "image/png";
  if (ends_with(".svg")) return "image/svg+xml";
  return "application/octet-stream";
}

Response file_response(const std::string& root, const std::string& url_path) {
  // Never let a request climb out of the web root ("/../../etc/passwd").
  if (url_path.find("..") != std::string::npos) return text_response(400, "Bad Request", "bad path\n");
  std::string path = url_path == "/" ? "/index.html" : url_path;

  std::FILE* f = std::fopen((root + path).c_str(), "rb");
  if (!f) return text_response(404, "Not Found", "no such file\n");
  Response r;
  char buf[4096];
  size_t n;
  while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) r.body.append(buf, n);
  std::fclose(f);
  r.headers.emplace_back("Content-Type", mime_type(path));
  return r;
}

}  // namespace wr::http
