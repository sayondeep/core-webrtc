#include "http/http.h"

#include <algorithm>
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

std::string Request::serialize() const {
  std::string out = method + " " + target + " " + (version.empty() ? "HTTP/1.1" : version) + "\r\n";
  for (auto& h : headers) out += h.first + ": " + h.second + "\r\n";
  // A body needs its length; so does a POST/PUT without one (some servers
  // refuse a POST with neither length nor chunks: 411 Length Required).
  if (!header("Content-Length") && (!body.empty() || method == "POST" || method == "PUT")) {
    out += "Content-Length: " + std::to_string(body.size()) + "\r\n";
  }
  out += "\r\n";
  return out + body;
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

const std::string* Response::header(const std::string& name) const {
  for (auto& h : headers)
    if (iequals(h.first, name)) return &h.second;
  return nullptr;
}

// ---------------------------------------------------------------------------
// ResponseParser (Step R3a)
// ---------------------------------------------------------------------------

void ResponseParser::reset() {
  buf_.clear();
  res_ = Response{};
  head_done_ = false;
  body_ = Body::none;
  body_len_ = 0;
  chunk_ = Chunk::size_line;
  chunk_left_ = 0;
  status_ = ParseStatus::NeedMore;
}

std::string ResponseParser::take_leftover() {
  std::string out = std::move(buf_);
  buf_.clear();
  return out;
}

ParseStatus ResponseParser::feed(const uint8_t* data, size_t len) {
  if (status_ != ParseStatus::NeedMore) return status_;
  buf_.append(reinterpret_cast<const char*>(data), len);

  if (!head_done_) {
    size_t end = buf_.find("\r\n\r\n");
    if (end == std::string::npos) {
      if (buf_.size() > kMaxHeaderBytes) return status_ = ParseStatus::Error;
      return ParseStatus::NeedMore;
    }
    if (end > kMaxHeaderBytes || !parse_head(buf_.substr(0, end))) return status_ = ParseStatus::Error;
    buf_.erase(0, end + 4);
    head_done_ = true;

    // Where does the body end? RFC 9112 §6.3, in this order.
    const std::string* te = res_.header("Transfer-Encoding");
    const std::string* cl = res_.header("Content-Length");
    if (res_.status < 200 || res_.status == 204 || res_.status == 304) {
      body_ = Body::none;  // 101: what follows is no longer HTTP (take_leftover())
    } else if (te) {
      // Chunked must be the last coding; we take no other (gzip etc.: we never
      // ask for them). Transfer-Encoding wins over a Content-Length sent with it.
      if (!iequals(trim(*te), "chunked")) return status_ = ParseStatus::Error;
      body_ = Body::chunked;
    } else if (cl) {
      if (cl->empty()) return status_ = ParseStatus::Error;
      for (char c : *cl)
        if (c < '0' || c > '9') return status_ = ParseStatus::Error;
      if (cl->size() > 9) return status_ = ParseStatus::Error;  // > 999 MB: no
      body_len_ = std::strtoul(cl->c_str(), nullptr, 10);
      if (body_len_ > kMaxBodyBytes) return status_ = ParseStatus::Error;
      body_ = Body::length;
    } else {
      body_ = Body::until_close;
    }
  }

  switch (body_) {
    case Body::none:
      return status_ = ParseStatus::Complete;
    case Body::length:
      if (buf_.size() < body_len_) return ParseStatus::NeedMore;
      res_.body = buf_.substr(0, body_len_);
      buf_.erase(0, body_len_);
      return status_ = ParseStatus::Complete;
    case Body::chunked:
      return status_ = parse_chunks();
    case Body::until_close:
      res_.body += buf_;
      buf_.clear();
      if (res_.body.size() > kMaxBodyBytes) return status_ = ParseStatus::Error;
      return ParseStatus::NeedMore;  // until finish()
  }
  return status_ = ParseStatus::Error;
}

ParseStatus ResponseParser::finish() {
  if (status_ != ParseStatus::NeedMore) return status_;
  // Only a body defined as "until the close" may end this way. Anything else
  // cut short (headers, a Content-Length body, a chunk) is a broken response.
  return status_ = (head_done_ && body_ == Body::until_close) ? ParseStatus::Complete : ParseStatus::Error;
}

// Chunks: "<hex size>[;extension]\r\n<data>\r\n" ... "0\r\n" [trailer lines] "\r\n".
// Consumes what it can from buf_; the state says where the next byte belongs.
ParseStatus ResponseParser::parse_chunks() {
  for (;;) {
    switch (chunk_) {
      case Chunk::size_line: {
        size_t eol = buf_.find("\r\n");
        if (eol == std::string::npos) return buf_.size() > 256 ? ParseStatus::Error : ParseStatus::NeedMore;
        std::string line = buf_.substr(0, eol);
        buf_.erase(0, eol + 2);
        line = trim(line.substr(0, line.find(';')));  // chunk extensions: ignored
        if (line.empty() || line.size() > 8) return ParseStatus::Error;
        size_t size = 0;
        for (char c : line) {
          int v = c >= '0' && c <= '9' ? c - '0'
                  : c >= 'a' && c <= 'f' ? c - 'a' + 10
                  : c >= 'A' && c <= 'F' ? c - 'A' + 10
                                         : -1;
          if (v < 0) return ParseStatus::Error;
          size = size * 16 + size_t(v);
        }
        if (size == 0) {
          chunk_ = Chunk::trailers;
        } else {
          if (res_.body.size() + size > kMaxBodyBytes) return ParseStatus::Error;
          chunk_left_ = size;
          chunk_ = Chunk::data;
        }
        break;
      }
      case Chunk::data: {
        size_t take = std::min(chunk_left_, buf_.size());
        res_.body.append(buf_, 0, take);
        buf_.erase(0, take);
        chunk_left_ -= take;
        if (chunk_left_ > 0) return ParseStatus::NeedMore;
        chunk_ = Chunk::data_end;
        break;
      }
      case Chunk::data_end:  // every chunk's data is followed by CRLF
        if (buf_.size() < 2) return ParseStatus::NeedMore;
        if (buf_.compare(0, 2, "\r\n") != 0) return ParseStatus::Error;
        buf_.erase(0, 2);
        chunk_ = Chunk::size_line;
        break;
      case Chunk::trailers: {  // header-like lines after the last chunk, then an empty line
        size_t eol = buf_.find("\r\n");
        if (eol == std::string::npos) return buf_.size() > kMaxHeaderBytes ? ParseStatus::Error : ParseStatus::NeedMore;
        buf_.erase(0, eol + 2);
        if (eol == 0) return ParseStatus::Complete;  // the empty line: done (trailers ignored)
        break;
      }
    }
  }
}

bool ResponseParser::parse_head(const std::string& head) {
  // Status line: "HTTP/1.1 200 OK" (the reason may contain spaces, or be empty).
  size_t eol = head.find("\r\n");
  const std::string sl = head.substr(0, eol);
  if (sl.compare(0, 7, "HTTP/1.") != 0 || sl.size() < 12 || sl[8] != ' ') return false;
  for (size_t i = 9; i < 12; i++)
    if (sl[i] < '0' || sl[i] > '9') return false;
  if (sl.size() > 12 && sl[12] != ' ') return false;
  res_.status = std::atoi(sl.substr(9, 3).c_str());
  res_.reason = sl.size() > 13 ? sl.substr(13) : "";

  // Header lines, as in a request.
  size_t pos = eol == std::string::npos ? head.size() : eol + 2;
  while (pos < head.size()) {
    size_t e = head.find("\r\n", pos);
    if (e == std::string::npos) e = head.size();
    const std::string line = head.substr(pos, e - pos);
    size_t colon = line.find(':');
    if (colon == std::string::npos || colon == 0) return false;
    res_.headers.emplace_back(line.substr(0, colon), trim(line.substr(colon + 1)));
    pos = e + 2;
  }
  return true;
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
