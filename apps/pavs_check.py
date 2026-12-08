#!/usr/bin/env python3
"""pavs_check.py — Step C1.15g: our Matter output against Matter's reference server, repeatably.

    python3 apps/pavs_check.py              the server from ~/chip/connectedhomeip
    python3 apps/pavs_check.py --master     the server from connectedhomeip master (a shallow
                                            clone in build-cmaf/receivers/, never your checkout)
    python3 apps/pavs_check.py --server-src DIR
    python3 apps/pavs_check.py --patched    a THROWAWAY copy of the server with our patches
                                            (apps/pavs_patches/, see its README.md)
    python3 apps/pavs_check.py --patch 0001 only the patches whose names start like this
    python3 apps/pavs_check.py --client ours   push with OUR client (build-cmaf/h2_upload: our TLS 1.3,
                                            HTTP/2 and HPACK, C1.16-C1.19a) instead of curl
    python3 apps/pavs_check.py --client pushav [--device-key]
                                            the RECORDER (C1.20b): build-cmaf/pushav, plain C over
                                            cmaf_recorder.h with Matter's profile, plays the clip as a
                                            camera (x4) — one stream, so the two-stream case is skipped
    python3 apps/pavs_check.py --client ours --device-key
                                            Matter's certificate flow (C1.19b): a P-256 key made in
                                            PSA by build-cmaf/tls_device, its CSR signed by the
                                            server (/certs/{name}/sign), every upload with that
                                            certificate and the key still inside PSA

What it does, all in the git-ignored build-cmaf/receivers/:
  1. a Python 3.12 venv with the server's requirements and its Hypercorn patch (the server
     cannot see client certificates without it) — made once, reused;
  2. the server, UNCHANGED, on localhost, strict mode; a device certificate from it;
  3. Matter uploads made by build-cmaf/matter_push_av from a clip (default
     build-cmaf/base720.h264), pushed with apps/ingest_push.sh over HTTP/2 with the
     client certificate, one server stream per case;
  4. the server's own verdict (its stream.json) compared with what we EXPECT.

The expectations are the point. Interface-1 and DASH must pass. HLS on the unchanged server
must fail, and in a known way, because of two server issues found in C1.15f:
  - it refuses the spec's #EXT-X-PLAYLIST-TYPE:EVENT (its rule predates a spec fix);
  - it refuses every segment: X-EXTINF-duration is looked up case-sensitively.
With --patched (C1.15h) the copy carries one patch per issue, and our spec-conformant HLS
must pass completely. If anything comes out differently, the server (or our output)
changed: look, then update expected().

The patches never touch your checkout or this repo's tree: the server is copied into
build-cmaf/receivers/pavs_check/server-src and patched there. A patch that no longer
applies most likely means upstream changed that code — perhaps fixed it: check, and drop it.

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

PATCHES = Path(__file__).resolve().parent / "pavs_patches"
HEADER_FIX, SPEC_RULE = "0001", "0002"  # the patch for each server issue (see pavs_patches/README.md)

# name, matter_push_av options, server interface
CASES = [
    ("interface1_sessions", ["--interface", "1"], "cmaf-ingest"),
    ("interface1_chunks", ["--interface", "1", "--chunk-ms", "500"], "cmaf-ingest"),
    ("dash_sessions", ["--interface", "dash"], "dash"),
    ("hls_spec", ["--interface", "hls"], "hls"),                                    # our default: the spec
    ("hls_spec_two_streams", ["--interface", "hls", "--streams", "2"], "hls"),
    ("hls_reference_playlists", ["--interface", "hls", "--reference-server"], "hls"),  # the server's older rule
]
# The recorder only (C1.22): two triggered clips = two sessions (Matter: a trigger activation starts one).
# C1.23b: a clip stopped by Inactive (cmr_abort_clip): cancelled uploads, a closing MPD naming what
# arrived, then a new clip — the server must take the closing upload and the next session.
PUSHAV_CLIPS = [("dash_two_clips", ["--interface", "dash", "--triggered", "--clip", "1.5:2", "--clip", "6.2:2.5"], "dash"),
                ("dash_abort_then_clip", ["--interface", "dash", "--triggered", "--clip", "0:-1", "--abort-at", "5",
                                          "--clip", "6.2:2.5"], "dash")]
COMMON = ["--segment-ms", "2000", "--session-seconds", "4"]  # a 10 s clip: three sessions

PLAYLIST_RULE = "Initial media playlist must NOT contain #EXT-X-PLAYLIST-TYPE"     # unchanged server
SPEC_PLAYLIST = "Initial media playlist must contain #EXT-X-PLAYLIST-TYPE:EVENT"   # patched (0002)
HEADER_BUG = "HLS media segments must include X-EXTINF-duration header"


def expected(name, applied):
    """("pass",) — every upload accepted; ("refused", path_end, message) — the first refusal."""
    if not name.startswith("hls"):
        return ("pass",)
    first = "session_1/video1/" if "two_streams" in name else "session_1/video/"
    header_fixed, spec_rule = HEADER_FIX in applied, SPEC_RULE in applied
    spec_style = name != "hls_reference_playlists"
    if spec_style != spec_rule:  # the playlists and the server's rule disagree: the first media playlist fails
        return ("refused", first + "index.m3u8", SPEC_PLAYLIST if spec_rule else PLAYLIST_RULE)
    return ("pass",) if header_fixed else ("refused", first + "segment_1001.m4s", HEADER_BUG)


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
    ap.add_argument("--patched", action="store_true", help="a throwaway copy with all of apps/pavs_patches/")
    ap.add_argument("--patch", action="append", default=[], help="only the patches whose names start with this")
    ap.add_argument("--client", choices=["curl", "ours", "pushav"], default="curl",
                    help="who pushes: curl, our h2_upload, or the recorder (pushav)")
    ap.add_argument("--device-key", action="store_true", help="our own key and CSR, signed by the server (needs --client ours)")
    args = ap.parse_args()
    if args.device_key and args.client == "curl":
        sys.exit("--device-key needs --client ours or pushav")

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

    # Our patches, on a throwaway copy only (C1.15h).
    patches = sorted(PATCHES.glob("*.patch"))
    if args.patch:
        patches = [p for p in patches if any(p.name.startswith(x) for x in args.patch)]
    elif not args.patched:
        patches = []
    applied = [p.name[:4] for p in patches]
    if patches:
        copy = work / "server-src"
        shutil.copytree(src, copy, ignore=shutil.ignore_patterns("__pycache__", ".git"))
        for p in patches:
            with open(p) as f:
                r = subprocess.run(["patch", "-d", str(copy), "-p1", "-s"], stdin=f, capture_output=True, text=True)
            if r.returncode:
                sys.exit(f"{p.name} does not apply to {src}: upstream changed that code — perhaps fixed it. "
                         f"Check, then drop or refresh the patch.\n{r.stdout}{r.stderr}")
        src = copy
        print("server: a throwaway copy with " + ", ".join(p.name for p in patches))
    else:
        print("server: unchanged")
    print("client: " + {"ours": "ours (h2_upload: TLS 1.3, HTTP/2, HPACK)", "curl": "curl",
                        "pushav": "the recorder (pushav: C interface, Matter profile)"}[args.client])

    # The uploads, as the Matter example makes them.
    for name, opts, _ in CASES:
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
        identity = ["--cert", str(dev / "dev.pem"), "--key", str(dev / "dev.key")]
        if args.device_key:
            # The device makes its key in PSA and a CSR; the server signs it (Matter: the controller
            # has it signed and sends ProvisionClientCertificate); we upload with it.
            keys = work / "device_key"
            keys.mkdir()
            r = run([str(BUILD / "tls_device"), "csr", str(keys), "1", str(work / "device.csr.pem"), "--subject", "O=wr test,CN=camera-psa"])
            if r.returncode:
                sys.exit(f"tls_device: {r.stderr or r.stdout}")
            csr = (work / "device.csr.pem").read_text()
            out = run(["curl", "-sS", "--http2", "--cacert", str(ca), "-X", "POST", "-H", "Content-Type: application/json",
                       "--data-binary", json.dumps({"csr": csr}), f"{base}/certs/devpsa/sign"]).stdout
            try:
                cert_path = Path(json.loads(out)["cert"])
            except (ValueError, KeyError):
                sys.exit(f"the server did not sign the CSR: {out}")
            if not cert_path.is_absolute():
                cert_path = src / "src" / cert_path
            subject = run(["openssl", "x509", "-in", str(cert_path), "-noout", "-subject", "-issuer", "-enddate"]).stdout.split("\n")
            print("device key: P-256 in PSA (tls_device); CSR signed by the server: " + "; ".join(x for x in subject if x))
            identity = ["--cert", str(cert_path), "--psa-key", "1", "--psa-dir", str(keys)]
            if args.client == "pushav":
                identity = ["--cert", str(cert_path), "--psa-key", "1", "--psa-dir", str(keys)]

        results = []
        for name, case_opts, interface in CASES:
            if args.client == "pushav" and "--streams" in case_opts:
                print(f"skip  {name:26} (pushav records one stream)")
                continue
            want_ = expected(name, applied)
            out = run(["curl", "-sS", *tls, "-X", "POST", f"{base}/streams?interface={interface}"]).stdout
            stream = json.loads(out)["id"]
            if args.client == "pushav":
                iface = {"1": "cmaf", "dash": "dash", "hls": "hls"}[case_opts[1]]
                extra = (["--chunk-ms", "500"] if "--chunk-ms" in case_opts else []) + \
                        (["--reference-server"] if "--reference-server" in case_opts else [])
                push = run([str(BUILD / "pushav"), args.clip, f"https://localhost:{port}/streams/{stream}/", "--matter",
                            "--interface", iface, "--segment-ms", "2000", "--speed", "4", *extra, "--ca", str(ca), *identity])
                if "FAILED" in push.stdout:
                    print("      pushav: " + [l for l in push.stdout.splitlines() if "FAILED" in l][0].strip())
            elif args.client == "ours":
                push = run([str(BUILD / "h2_upload"), "replay", str(work / name), "127.0.0.1", str(port), "--prefix",
                            f"/streams/{stream}/", "--tls", "--ca", str(ca), *identity, "--name", "localhost"])
                if "TLS FAILED" in push.stdout:
                    print(push.stdout.strip().splitlines()[-1])
            else:
                push = run([str(REPO / "apps" / "ingest_push.sh"), str(work / name), f"{base}/streams/{stream}/", *tls])
            state = json.load(open(work / "server" / "streams" / str(stream) / "stream.json"))
            errors = state.get("error_uploads", [])
            requests = len(state.get("valid_uploads", [])) + len(errors) if args.client == "pushav" else \
                sum(1 for _ in open(work / name / "uploads.txt"))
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
        if args.client == "pushav":
            for name, opts, interface in PUSHAV_CLIPS:
                out = run(["curl", "-sS", *tls, "-X", "POST", f"{base}/streams?interface={interface}"]).stdout
                stream = json.loads(out)["id"]
                push = run([str(BUILD / "pushav"), args.clip, f"https://localhost:{port}/streams/{stream}/", "--matter",
                            *opts, "--segment-ms", "2000", "--speed", "4", "--ca", str(ca), *identity])
                state = json.load(open(work / "server" / "streams" / str(stream) / "stream.json"))
                errors = state.get("error_uploads", [])
                sessions = sorted({u["file_path"].split("/")[0] for u in state.get("valid_uploads", [])})
                ok = push.returncode == 0 and not errors and sessions == ["session_1", "session_2"]
                if "--abort-at" in opts:  # the aborted session ended with a closing (static) MPD the server took
                    stored = list((work / "server" / "streams" / str(stream)).rglob("session_1/index.mpd"))
                    closing = bool(stored) and 'type="static"' in stored[0].read_text()
                    ok = ok and closing and "aborted" in push.stdout
                results.append(ok)
                if not ok:
                    print("      pushav (exit %d): %s" % (push.returncode, " | ".join(
                        l.strip() for l in push.stdout.splitlines() if not l.strip().split("  ")[-1][:3].isdigit())[-600:]))
                print(f"{'ok  ' if ok else 'FAIL'}  {name:26} {interface:12} two clips → {', '.join(sessions) or 'nothing'}"
                      f"{'' if not errors else ' — refused: ' + errors[0]['file_path']}")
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
