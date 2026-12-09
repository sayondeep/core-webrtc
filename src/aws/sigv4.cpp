// sigv4.cpp — AWS Signature Version 4 (Step R2). See sigv4.h for the recipe.

#include "aws/sigv4.h"

#include <algorithm>
#include <cstdio>

#include "core/bytes.h"
#include "crypto/hmac.h"

namespace wr::aws {

namespace {

constexpr const char* kAlgorithm = "AWS4-HMAC-SHA256";

std::string lower(std::string s) {
  for (char& c : s) {
    if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
  }
  return s;
}

// A header value as SigV4 compares it: no spaces at either end, and every run
// of spaces inside reduced to one ("a   b" -> "a b"). Proxies may re-space a
// header on the way; the signature must not depend on that.
std::string trim_and_collapse(const std::string& v) {
  std::string out;
  bool in_space = false;
  for (char c : v) {
    if (c == ' ' || c == '\t') {
      in_space = true;
      continue;
    }
    if (in_space && !out.empty()) out.push_back(' ');
    in_space = false;
    out.push_back(c);
  }
  return out;
}

std::string sha256_hex(const std::string& s) {
  Sha256::Digest d{};
  if (!Sha256::hash(reinterpret_cast<const uint8_t*>(s.data()), s.size(), d)) return {};
  return to_hex(d.data(), d.size());
}

bool hmac(const uint8_t* key, size_t key_len, const std::string& msg, Sha256::Digest& out) {
  return hmac_sha256(key, key_len, reinterpret_cast<const uint8_t*>(msg.data()), msg.size(), out);
}

// "20150830/us-east-1/service/aws4_request"
std::string credential_scope(const std::string& amz_date, const Scope& scope) {
  return amz_date.substr(0, 8) + "/" + scope.region + "/" + scope.service + "/aws4_request";
}

// The signed headers' names, lower case, sorted, ';'-joined: "host;x-amz-date".
std::string signed_header_names(const std::vector<Field>& headers) {
  std::vector<std::string> names;
  for (const auto& h : headers) names.push_back(lower(h.first));
  std::sort(names.begin(), names.end());
  names.erase(std::unique(names.begin(), names.end()), names.end());
  std::string out;
  for (const auto& n : names) {
    if (!out.empty()) out += ';';
    out += n;
  }
  return out;
}

}  // namespace

// Seconds since 1970 -> civil date, without gmtime() (no time zone, no locale,
// the same on every platform): Howard Hinnant's days-to-civil algorithm.
std::string amz_date(int64_t unix_seconds) {
  int64_t days = unix_seconds / 86400;
  int64_t secs = unix_seconds % 86400;
  if (secs < 0) {
    secs += 86400;
    days -= 1;
  }
  days += 719468;  // shift the epoch to 0000-03-01: leap days fall at the end of a "year"
  const int64_t era = (days >= 0 ? days : days - 146096) / 146097;
  const int64_t doe = days - era * 146097;                                 // day of 400-year era
  const int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;  // year of era
  const int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);             // day of year (from March)
  const int64_t mp = (5 * doy + 2) / 153;                                  // month, March = 0
  const int64_t day = doy - (153 * mp + 2) / 5 + 1;
  const int64_t month = mp < 10 ? mp + 3 : mp - 9;
  const int64_t year = yoe + era * 400 + (month <= 2 ? 1 : 0);
  char buf[20];
  std::snprintf(buf, sizeof buf, "%04d%02d%02dT%02d%02d%02dZ", int(year), int(month), int(day),
                int(secs / 3600), int(secs / 60 % 60), int(secs % 60));
  return buf;
}

std::string uri_encode(const std::string& s, bool keep_slash) {
  static const char* hex = "0123456789ABCDEF";
  std::string out;
  for (unsigned char c : s) {
    const bool unreserved = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                            c == '-' || c == '_' || c == '.' || c == '~';
    if (unreserved || (keep_slash && c == '/')) {
      out.push_back(char(c));
    } else {
      out.push_back('%');
      out.push_back(hex[c >> 4]);
      out.push_back(hex[c & 0x0f]);
    }
  }
  return out;
}

std::string canonical_query(const std::vector<Field>& query) {
  std::vector<Field> encoded;
  for (const auto& q : query) encoded.emplace_back(uri_encode(q.first), uri_encode(q.second));
  // Sorted by the ENCODED name (byte order: upper case before lower case),
  // then by value for a repeated name.
  std::sort(encoded.begin(), encoded.end());
  std::string out;
  for (const auto& q : encoded) {
    if (!out.empty()) out += '&';
    out += q.first + "=" + q.second;
  }
  return out;
}

std::string canonical_request(const Request& r, std::string* signed_headers) {
  // Headers: lower-case names, sorted; a name that appears twice becomes one
  // line, its values joined by ',' in the order they were sent.
  std::vector<Field> headers;
  for (const auto& h : r.headers) headers.emplace_back(lower(h.first), trim_and_collapse(h.second));
  std::stable_sort(headers.begin(), headers.end(),
                   [](const Field& a, const Field& b) { return a.first < b.first; });
  std::string header_lines;
  for (size_t i = 0; i < headers.size(); i++) {
    if (i > 0 && headers[i].first == headers[i - 1].first) {
      header_lines.back() = ',';  // replaces the previous line's '\n'
    } else {
      header_lines += headers[i].first + ":";
    }
    header_lines += headers[i].second + "\n";
  }
  const std::string names = signed_header_names(r.headers);
  if (signed_headers) *signed_headers = names;

  // Six lines. The path is encoded once more, as AWS does for every service
  // but S3: the server encodes the path it received, which was already encoded.
  return r.method + "\n" +                               //
         uri_encode(r.path.empty() ? "/" : r.path, true) + "\n" +  //
         canonical_query(r.query) + "\n" +               //
         header_lines + "\n" +                           // (the headers end with their own '\n')
         names + "\n" +                                  //
         sha256_hex(r.body);
}

std::string string_to_sign(const std::string& amz_date, const std::string& credential_scope,
                           const std::string& canonical_request) {
  return std::string(kAlgorithm) + "\n" + amz_date + "\n" + credential_scope + "\n" +
         sha256_hex(canonical_request);
}

bool signing_key(const std::string& secret_access_key, const std::string& date, const Scope& scope,
                 Sha256::Digest& out) {
  // Each HMAC's result is the next one's key. The secret itself is used once,
  // prefixed with "AWS4"; what comes out can sign only for this day, region
  // and service.
  const std::string k_secret = "AWS4" + secret_access_key;
  Sha256::Digest k_date{}, k_region{}, k_service{};
  return hmac(reinterpret_cast<const uint8_t*>(k_secret.data()), k_secret.size(), date, k_date) &&
         hmac(k_date.data(), k_date.size(), scope.region, k_region) &&
         hmac(k_region.data(), k_region.size(), scope.service, k_service) &&
         hmac(k_service.data(), k_service.size(), "aws4_request", out);
}

std::string signature(const Sha256::Digest& key, const std::string& string_to_sign) {
  Sha256::Digest sig{};
  if (!hmac(key.data(), key.size(), string_to_sign, sig)) return {};
  return to_hex(sig.data(), sig.size());
}

bool sign_headers(Request& r, const Credentials& c, const Scope& scope, const std::string& date) {
  // The time and the token are signed like any other header.
  r.headers.emplace_back("X-Amz-Date", date);
  if (!c.session_token.empty()) r.headers.emplace_back("X-Amz-Security-Token", c.session_token);

  std::string names;
  const std::string scope_str = credential_scope(date, scope);
  const std::string to_sign = string_to_sign(date, scope_str, canonical_request(r, &names));
  Sha256::Digest key{};
  if (!signing_key(c.secret_access_key, date.substr(0, 8), scope, key)) return false;
  const std::string sig = signature(key, to_sign);
  if (sig.empty()) return false;

  // Not signed itself: it carries the signature.
  r.headers.emplace_back("Authorization", std::string(kAlgorithm) + " Credential=" + c.access_key_id + "/" +
                                              scope_str + ", SignedHeaders=" + names + ", Signature=" + sig);
  return true;
}

bool presign(Request& r, const Credentials& c, const Scope& scope, const std::string& date,
             int expires_seconds) {
  // In a URL there are no headers to carry these, so they become query
  // parameters, and the query (unlike in the header form) is full of them.
  const std::string scope_str = credential_scope(date, scope);
  r.query.emplace_back("X-Amz-Algorithm", kAlgorithm);
  r.query.emplace_back("X-Amz-Credential", c.access_key_id + "/" + scope_str);
  r.query.emplace_back("X-Amz-Date", date);
  r.query.emplace_back("X-Amz-Expires", std::to_string(expires_seconds));
  if (!c.session_token.empty()) r.query.emplace_back("X-Amz-Security-Token", c.session_token);
  r.query.emplace_back("X-Amz-SignedHeaders", signed_header_names(r.headers));

  const std::string to_sign = string_to_sign(date, scope_str, canonical_request(r, nullptr));
  Sha256::Digest key{};
  if (!signing_key(c.secret_access_key, date.substr(0, 8), scope, key)) return false;
  const std::string sig = signature(key, to_sign);
  if (sig.empty()) return false;
  r.query.emplace_back("X-Amz-Signature", sig);  // last, not signed: it is the signature
  return true;
}

}  // namespace wr::aws
