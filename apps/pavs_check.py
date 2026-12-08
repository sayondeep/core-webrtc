#!/usr/bin/env python3
"""pavs_check.py — Step C1.15g: our Matter output against Matter's reference server, repeatably.

    python3 apps/pavs_check.py              the server from ~/chip/connectedhomeip
    python3 apps/pavs_check.py --master     the server from connectedhomeip master (a shallow
                                            clone in build-cmaf/receivers/, never your checkout)
    python3 apps/pavs_check.py --server-src DIR

What it does, all in the git-ignored build-cmaf/receivers/:
  1. a Python 3.12 venv with the server's requirements and its Hypercorn patch (the server
     cannot see client certificates without it) — made once, reused;
  2. the server, UNCHANGED, on localhost, strict mode; a device certificate from it;
  3. Matter uploads made by build-cmaf/matter_push_av from a clip (default
     build-cmaf/base720.h264), pushed with apps/ingest_push.sh over HTTP/2 with the
     client certificate, one server stream per case;
  4. the server's own verdict (its stream.json) compared with what we EXPECT.

The expectations are the point. Interface-1 and DASH must pass. HLS must fail, and in a
known way, because of two server issues found in C1.15f (written up for upstream):
  - it refuses the spec's #EXT-X-PLAYLIST-TYPE:EVENT (its rule predates a spec fix);
  - it refuses every segment: X-EXTINF-duration is looked up case-sensitively.
If HLS ever fails differently, or passes, the server changed: look, then update CASES.

Exit status 0: every case as expected. Tooling, not product.
"""

import argparse
import hashlib
import json
import os
import shutil
import socket
import subprocess
import sys
import time
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
BUILD = REPO / "build-cmaf"
RECEIVERS = BUILD / "receivers"
DEFAULT_SRC = Path.home() / "chip" / "connectedhomeip" / "src" / "tools" / "push_av_server"

# name, matter_push_av options, server interface, expectation:
#   ("pass",)                         every upload accepted, no error in stream.json
#   ("refused", path_end, message)    the first refusal is this upload, for this reason
CASES = [
    ("interface1_sessions", ["--interface", "1"], "cmaf-ingest", ("pass",)),
    ("interface1_chunks", ["--interface", "1", "--chunk-ms", "500"], "cmaf-ingest", ("pass",)),
    ("dash_sessions", ["--interface", "dash"], "dash", ("pass",)),
    ("hls_spec", ["--interface", "hls"], "hls",
     ("refused", "session_1/video/index.m3u8", "Initial media playlist must NOT contain #EXT-X-PLAYLIST-TYPE")),
    ("hls_reference_playlists", ["--interface", "hls", "--reference-server"], "hls",
     ("refused", "session_1/video/segment_1001.m4s", "HLS media segments must include X-EXTINF-duration header")),
    ("hls_two_streams", ["--interface", "hls", "--reference-server", "--streams", "2"], "hls",
     ("refused", "session_1/video1/segment_1001.m4s", "HLS media segments must include X-EXTINF-duration header")),
]
COMMON = ["--segment-ms", "2000", "--session-seconds", "4"]  # a 10 s clip: three sessions


def run(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, **kw)


def server_source(args):
    if args.server_src:
        return Path(args.server_src)
    if not args.master:
        return DEFAULT_SRC
    clone = RECEIVERS / "chip-master"
    if not (clone / ".git").exists():
        print("cloning connectedhomeip master (shallow, sparse) ...")
        r = run(["git", "clone", "-q", "--depth", "1", "--filter=blob:none", "--sparse",
                 "https://github.com/project-chip/connectedhomeip.git", str(clone)])
        if r.returncode:
            sys.exit(r.stderr)
        run(["git", "-C", str(clone), "sparse-checkout", "set", "src/tools/push_av_server"])
    else:
        run(["git", "-C", str(clone), "fetch", "-q", "--depth", "1", "origin", "master"])
        run(["git", "-C", str(clone), "checkout", "-q", "FETCH_HEAD"])
    head = run(["git", "-C", str(clone), "log", "-1", "--format=%h %cd"]).stdout.strip()
    print(f"connectedhomeip master: {head}")
    return clone / "src" / "tools" / "push_av_server"


def venv(src):
    """The venv with the server's requirements and its Hypercorn patch; remade when they change."""
    reqs = (src / "requirements.txt").read_bytes()
    digest = hashlib.sha256(reqs + (src / "hypercorn.patch").read_bytes()).hexdigest()
    env = RECEIVERS / f"pavs-venv-{digest[:8]}"  # one per set of requirements: checkout and master differ
    py = env / "bin" / "python"
    marker = env / "requirements.sha256"
    if py.exists() and marker.exists() and marker.read_text() == digest:
        return py
    python312 = shutil.which("python3.12")
    if not python312:
        sys.exit("python3.12 not found (the server needs Python >= 3.12)")
    if env.exists():
        shutil.rmtree(env)
    print("making the venv (requirements + Hypercorn patch) ...")
    for cmd in ([python312, "-m", "venv", str(env)],
                [str(py), "-m", "pip", "install", "-q", "-r", str(src / "requirements.txt")]):
        r = run(cmd)
        if r.returncode:
            sys.exit(r.stderr)
    site = run([str(py), "-c", "import hypercorn, os; print(os.path.dirname(os.path.dirname(hypercorn.__file__)))"]).stdout.strip()
    with open(src / "hypercorn.patch") as patch:
        r = subprocess.run(["patch", "-d", site, "-p0"], stdin=patch, capture_output=True, text=True)
    if r.returncode:
        sys.exit("the Hypercorn patch did not apply:\n" + r.stdout + r.stderr)
    marker.write_text(digest)
    return py


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--master", action="store_true", help="test connectedhomeip master")
    ap.add_argument("--server-src", help="a push_av_server folder to use")
    ap.add_argument("--clip", default=str(BUILD / "base720.h264"), help="raw H.264 input")
    args = ap.parse_args()

    tool = BUILD / "matter_push_av"
    if not tool.exists():
        sys.exit(f"{tool} missing: build the recorder first (cmake --build build-cmaf)")
    if not Path(args.clip).exists():
        sys.exit(f"{args.clip} missing; e.g. ffmpeg -f lavfi -i testsrc2=size=1280x720:rate=25 -t 10 "
                 "-c:v libx264 -profile:v baseline -g 25 -bf 0 -pix_fmt yuv420p build-cmaf/base720.h264")
    src = server_source(args)
    if not (src / "src" / "server.py").exists():
        sys.exit(f"no push_av_server in {src}")
    py = venv(src)

    work = RECEIVERS / "pavs_check"
    if work.exists():
        shutil.rmtree(work)
    (work / "server").mkdir(parents=True)

    # The uploads, as the Matter example makes them.
    for name, opts, _, _ in CASES:
        r = run([str(tool), args.clip, str(work / name), *opts, *COMMON])
        if r.returncode:
            sys.exit(f"matter_push_av {name}: {r.stderr or r.stdout}")

    # The server, unchanged, on localhost only.
    port = free_port()
    log = open(work / "server.log", "w")
    server = subprocess.Popen([str(py), "server.py", "--port", str(port), "--working-directory", str(work / "server"),
                               "--strict-mode"], cwd=src / "src", stdout=log, stderr=subprocess.STDOUT)
    base = f"https://localhost:{port}"
    ca = work / "server" / "certs" / "server" / "root.pem"
    try:
        for _ in range(60):
            if ca.exists() and run(["curl", "-s", "-o", "/dev/null", "--cacert", str(ca), f"{base}/streams"]).returncode == 0:
                break
            time.sleep(0.5)
        else:
            sys.exit(f"the server did not come up; see {work / 'server.log'}")
        run(["curl", "-sS", "--http2", "--cacert", str(ca), "-X", "POST", f"{base}/certs/dev/keypair"])
        dev = work / "server" / "certs" / "device"
        tls = ["--http2", "--cacert", str(ca), "--cert", str(dev / "dev.pem"), "--key", str(dev / "dev.key")]

        results = []
        for name, _, interface, want_ in CASES:
            out = run(["curl", "-sS", *tls, "-X", "POST", f"{base}/streams?interface={interface}"]).stdout
            stream = json.loads(out)["id"]
            push = run([str(REPO / "apps" / "ingest_push.sh"), str(work / name), f"{base}/streams/{stream}/", *tls])
            state = json.load(open(work / "server" / "streams" / str(stream) / "stream.json"))
            errors = state.get("error_uploads", [])
            requests = sum(1 for _ in open(work / name / "uploads.txt"))
            if want_[0] == "pass":
                ok = push.returncode == 0 and not errors
                got = "all accepted" if ok else f"refused: {errors[0]['file_path'] if errors else '?'}: " \
                                                 f"{'; '.join(errors[0]['reasons']) if errors else push.stderr.strip()}"
            else:
                first = errors[0] if errors else None
                ok = bool(first) and first["file_path"].endswith(want_[1]) and any(want_[2] in r for r in first["reasons"])
                got = f"refused at {first['file_path']}: {'; '.join(first['reasons'])}" if first else "ALL ACCEPTED"
            results.append(ok)
            want = "pass" if want_[0] == "pass" else f"refused at {want_[1]}"
            print(f"{'ok  ' if ok else 'FAIL'}  {name:26} {interface:12} {requests:3} requests  expected {want}")
            if not ok or want_[0] != "pass":
                print(f"      server: {got}")
        if all(results):
            print(f"\nall {len(results)} cases as expected")
            return 0
        print("\nNOT as expected: the server (or our output) changed. Look before updating CASES.")
        return 1
    finally:
        server.terminate()
        server.wait(timeout=10)
        log.close()


if __name__ == "__main__":
    sys.exit(main())
