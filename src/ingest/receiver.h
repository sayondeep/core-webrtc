// receiver.h — Step C1.18c: the receiving side of DASH-IF Live Media Ingest —
// what a receiver checks and answers (§5.3, §6, §7), sans I/O.
//
// A request goes in (method, path, content type, body); a verdict comes out:
// an HTTP status, why, and what to do with the body (store it at a path, or
// remove one). The HTTP server around it (apps/h2_receiver) moves bytes; this
// decides. Test tooling for our own uploads — strict where the standard is —
// that runs in unit tests too, on the Mac and the P4.
//
//   404  the path is under no publishing point we serve (§5.3: "unavailable")
//   403  a path no receiver should take ('..', empty parts)
//   415  a content type that is not the one Table 6 gives the extension, or none
//   412  a segment whose track has no CMAF header yet (§5.3: "missing or
//        incorrect initialization fragment")
//   400  a header or segment the CMAF checks (C1.5) refuse; a manifest our HLS
//        or DASH reader (C1.6, C1.7) cannot read; a method other than PUT,
//        POST, DELETE
//   201  stored, a new path      200  stored over an older upload of the path;
//                                     or removed (DELETE, §7.1.1)
//
// A header or a segment is told by its CONTENT, not its name: ftyp + moov is a
// CMAF header, styp / moof a segment. A track is the folder its files are in —
// so DASH-IF's default names and Matter's session_N/<track>/ both work.
// Decode times that jump between a track's segments (a gap, an overlap) are
// reported as a problem, not refused: an ingest may resume after an outage.

#pragma once

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "core/bytes.h"

namespace wr::ingest {

struct ReceiverConfig {
  // URL paths we receive under, each ending in '/': "/ingest/cam1/". Empty: any path.
  std::vector<std::string> publishing_points;
};

struct Verdict {
  int status = 400;
  std::string reason;  // one line for humans
  enum class Action { none, store, remove } action = Action::none;
  std::string path;    // what to store or remove: the request path without its leading '/'
};

class Receiver {
 public:
  explicit Receiver(ReceiverConfig config) : config_(std::move(config)) {}
  Verdict handle(const std::string& method, const std::string& path, const std::string& content_type, const Bytes& body);
  // What was accepted but looks wrong (a jump in a track's decode times).
  const std::vector<std::string>& problems() const { return problems_; }

 private:
  struct Track {
    Bytes header;
    uint64_t next_decode = 0;  // where the next segment should start
    uint64_t last_start = 0;   // where the last one started: the same again is a retry (§5.3)
    bool have_next = false;
  };
  Verdict media(const std::string& path, const std::string& track_key, const Bytes& body);
  std::map<std::string, Track> tracks_;  // by folder
  std::set<std::string> stored_;
  std::vector<std::string> problems_;
  ReceiverConfig config_;
};

}  // namespace wr::ingest
