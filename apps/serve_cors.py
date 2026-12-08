#!/usr/bin/env python3
"""serve_cors.py — after C1.22: serve a receiver's output folder to a BROWSER player, on 127.0.0.1.

    python3 apps/serve_cors.py <folder> [--port 8090]

Then, e.g. with h2_receiver storing into <folder> and pushav recording to it, paste into the
DASH-IF reference player (https://reference.dashif.org/dash.js/nightly/samples/dash-if-reference-player/index.html):
    http://127.0.0.1:8090/up/manifest.mpd            a live recording (type="dynamic") while it runs
    http://127.0.0.1:8090/up/clip_1/manifest.mpd     a finished clip (type="static")
(Chrome lets an https page fetch from http://127.0.0.1; Safari may not.)

What a browser player needs that h2_receiver does not give: plain HTTP/1.1 (browsers speak HTTP/2
only over TLS, and would not trust our test CA), GET with CORS (Access-Control-Allow-Origin), the
Date header EXPOSED to scripts — the live MPD's UTCTiming (urn:mpeg:dash:utc:http-head:2014)
makes the player HEAD a URL and read Date — and no caching of manifests, which change while live.
Tooling, not product.
"""

import argparse
import functools
import http.server
import sys

TYPES = {
    ".mpd": "application/dash+xml",
    ".m3u8": "application/vnd.apple.mpegurl",
    ".cmfv": "video/mp4",
    ".cmfa": "audio/mp4",
    ".init": "video/mp4",
    ".mp4": "video/mp4",
    ".m4s": "video/iso.segment",
    ".header": "video/mp4",
}


class Handler(http.server.SimpleHTTPRequestHandler):
    # Persistent connections: the default HTTP/1.0 closes after every response, and players
    # (GPAC: "Connection to server closed") reuse them. Files are sent with Content-Length.
    protocol_version = "HTTP/1.1"
    extensions_map = {**http.server.SimpleHTTPRequestHandler.extensions_map, **TYPES}

    def end_headers(self):
        self.send_header("Access-Control-Allow-Origin", "*")
        self.send_header("Access-Control-Allow-Headers", "*")
        self.send_header("Access-Control-Expose-Headers", "Date, Content-Length")
        if self.path.split("?")[0].endswith((".mpd", ".m3u8")):
            self.send_header("Cache-Control", "no-cache")  # live manifests change
        super().end_headers()

    def do_OPTIONS(self):  # CORS preflight
        self.send_response(204)
        self.end_headers()

    def log_message(self, fmt, *args):
        sys.stdout.write("%s %s\n" % (self.log_date_time_string(), fmt % args))
        sys.stdout.flush()


def main():
    p = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    p.add_argument("folder")
    p.add_argument("--port", type=int, default=8090)
    a = p.parse_args()
    server = http.server.ThreadingHTTPServer(("127.0.0.1", a.port), functools.partial(Handler, directory=a.folder))
    print(f"serving {a.folder} on http://127.0.0.1:{a.port}/ (CORS, Date exposed, manifests not cached)", flush=True)
    server.serve_forever()


if __name__ == "__main__":
    main()
