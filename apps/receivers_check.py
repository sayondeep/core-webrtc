#!/usr/bin/env python3
"""receivers_check.py — Steps C1.15g, C1.18c: our uploads against the standard receivers, repeatably.

    python3 apps/receivers_check.py

The receivers (built from source in C1.15d, rebuilt here if missing):
  livesim2 cmaf-ingest-receiver   DASH-IF Interface-1 (the DASH-IF reference)
  nagare-media ingest             DASH-IF Interface-2 (HLS, DASH)
  ours: build-cmaf/h2_receiver     both interfaces, over HTTP/2 (C1.18c), on the host's 127.0.0.1

Both listen on every interface, so they run in Docker (Colima) on a private network, and
the pushes run from a container on that network; nothing is opened on the host. Storage is
mounted into the git-ignored build-cmaf/receivers/check/.

What must hold:
  livesim2 — generic Interface-1 output (plain, with a gap, chunked): every upload accepted,
    "lsmg" logged once per channel, the stored track decodes to the same frames as ours.
  nagare — generic HLS and DASH (manifests every segment / start and end) and MATTER HLS
    (the spec's EVENT playlists, three sessions; two streams): every upload accepted, the
    stored tree byte-identical to ours, every Matter session decoding to the source's frames.
  ours — every case, sent by h2_upload replay over HTTP/2: every upload accepted, no problem
    reported, the stored tree byte-identical to ours (so to nagare's), and for Interface-1 the
    stored track decoding to livesim2's frames.
  ours over TLS (C1.19a) — the same cases over TLS 1.3 with a client certificate (test set from
    apps/gen_test_certs.py): the same trees; without a client certificate every upload 403.
  the recorder (C1.20b) — build-cmaf/pushav (plain C over cmaf_recorder.h, generic profile) plays the
    clip as a camera into our receiver over TLS, every interface: the stored track decodes to exactly
    the source's frames. (livesim2 and nagare speak HTTP/1.1 only; the recorder speaks HTTP/2 —
    the same library bytes reached them through curl above.)
  invalid uploads — a segment before its header, a wrong content type, a truncated segment, a
    '..' path, an unreadable MPD, an unknown extension: ours must answer what DASH-IF §5.3 says
    (412, 415, 400, 403, 400, 415); what livesim2 and nagare answer is printed beside it — a
    record of how they differ, not a check.

Matter's own HLS rules (sessions, numbering, playlist contents, X-EXTINF-duration) are not a
generic receiver's business: our unit tests check them against the spec (C1.15e).

Exit status 0: everything held. Tooling, not product.
"""

import filecmp
import glob
import hashlib
import json
import shutil
import socket
import subprocess
import sys
import time
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
BUILD = REPO / "build-cmaf"
RECEIVERS = BUILD / "receivers"
CHECK = RECEIVERS / "check"
CLIP = BUILD / "base720.h264"
NETWORK = "c15g"
IMAGE = "dash-if-conformance:local"  # any image with bash and curl; this one exists since C1.15c
FRAME = 1280 * 720 * 3 // 2

failures = []


def run(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, **kw)


def must(r, what):
    if r.returncode:
        sys.exit(f"{what} failed:\n{r.stdout}{r.stderr}")
    return r


def check(ok, text):
    print(f"{'ok  ' if ok else 'FAIL'}  {text}")
    if not ok:
        failures.append(text)


def binaries():
    """The receivers as static linux/arm64 binaries (Colima's VM), built from shallow clones."""
    out = RECEIVERS / "bin"
    out.mkdir(parents=True, exist_ok=True)
    wanted = {
        "cmaf-ingest-receiver": ("https://github.com/Dash-Industry-Forum/livesim2.git", "./cmd/cmaf-ingest-receiver"),
        "nagare-ingest": ("https://github.com/nagare-media/ingest.git", "./cmd/ingest"),
    }
    for name, (url, pkg) in wanted.items():
        if (out / name).exists():
            continue
        src = RECEIVERS / "src" / name
        if not src.exists():
            print(f"cloning {url} ...")
            must(run(["git", "clone", "-q", "--depth", "1", url, str(src)]), f"clone {url}")
        print(f"building {name} ...")
        must(run(["go", "build", "-o", str(out / name), pkg], cwd=src,
                 env={**__import__("os").environ, "GOOS": "linux", "GOARCH": "arm64", "CGO_ENABLED": "0"}), f"go build {name}")


def outputs():
    """What we push: the generic tool's and the Matter example's output."""
    gen, matter = BUILD / "cmaf_ingest", BUILD / "matter_push_av"
    cases = {
        "i1_plain": [gen, "--interface", "cmaf"],
        "i1_gap": [gen, "--interface", "cmaf", "--gap", "3.5:6.2"],
        "i1_chunks": [gen, "--interface", "cmaf", "--chunk-ms", "500"],
        "hls_every": [gen, "--interface", "hls"],
        "hls_ends": [gen, "--interface", "hls", "--manifests", "ends"],
        "dash_every": [gen, "--interface", "dash"],
        "dash_ends": [gen, "--interface", "dash", "--manifests", "ends"],
        "matter_hls": [matter, "--interface", "hls", "--segment-ms", "2000", "--session-seconds", "4"],
        "matter_hls_two": [matter, "--interface", "hls", "--segment-ms", "2000", "--session-seconds", "4", "--streams", "2"],
    }
    for name, (tool, *opts) in cases.items():
        must(run([str(tool), str(CLIP), str(CHECK / "in" / name), *opts]), f"{tool.name} {name}")


def push(name, url):
    """Push one output folder from a container on the private network."""
    return run(["docker", "run", "--rm", "--network", NETWORK, "-v", f"{CHECK / 'in'}:/data:ro",
                "-v", f"{REPO / 'apps'}:/apps:ro", "--entrypoint", "bash", IMAGE, "/apps/ingest_push.sh", f"/data/{name}", url])


def frames_ffmpeg(path, *extra):
    r = run(["ffmpeg", "-v", "error", *extra, "-i", str(path), "-f", "framemd5", "-"])
    return [l.split(",")[-1].strip() for l in r.stdout.splitlines() if l and not l.startswith("#")], r.stderr.strip()


def joined(files, out):
    with open(out, "wb") as f:
        for p in files:
            f.write(Path(p).read_bytes())
    return out


# The invalid-upload matrix: (what, method, path below the publishing point, content type, file, ours).
# In this order, on a fresh publishing point: the header comes second, so the first segment has none.
INVALID = [
    ("segment before its header", "video/segment-1.cmfv", "video/mp4", "segment", 412),
    ("the header (valid)", "video/init.cmfv", "video/mp4", "header", 201),
    ("wrong content type", "video/segment-1.cmfv", "application/octet-stream", "segment", 415),
    ("truncated segment", "video/segment-1.cmfv", "video/mp4", "half", 400),
    ("'..' in the path", "../other/video/init.cmfv", "video/mp4", "header", 403),
    ("unreadable MPD", "manifest.mpd", "application/dash+xml", "bad.mpd", 400),
    ("unknown extension", "video/x.bin", "application/octet-stream", "segment", 415),
]


def invalid_files():
    d = CHECK / "in" / "invalid"
    d.mkdir()
    tree = CHECK / "in" / "i1_plain" / "tree" / "video"
    (d / "header").write_bytes((tree / "init.cmfv").read_bytes())
    seg = (tree / "segment-1.cmfv").read_bytes()
    (d / "segment").write_bytes(seg)
    (d / "half").write_bytes(seg[:len(seg) // 2])
    (d / "bad.mpd").write_text("not xml")


def curl_lines(base, files, extra=""):
    """One curl per invalid upload, printing its status — as a bash script."""
    return "; ".join(f"curl -s -o /dev/null -w '%{{http_code}}\\n' --path-as-is {extra} -X PUT -H 'Content-Type: {t}' "
                     f"--data-binary @{files}/{f} '{base}{p}'" for _, p, t, f, _ in INVALID)


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def main():
    for tool in ("cmaf_ingest", "matter_push_av", "h2_receiver", "h2_upload"):
        if not (BUILD / tool).exists():
            sys.exit(f"build-cmaf/{tool} missing: build the recorder first")
    if not CLIP.exists():
        sys.exit(f"{CLIP} missing (see apps/pavs_check.py for the ffmpeg line)")
    if run(["docker", "info"]).returncode:
        sys.exit("Docker is not running (colima start)")
    binaries()
    if CHECK.exists():
        shutil.rmtree(CHECK)
    (CHECK / "in").mkdir(parents=True)
    outputs()
    invalid_files()
    source, _ = frames_ffmpeg(CLIP)

    # Receiver settings: livesim2 numbers from mfhd 1 (ours), nagare stores every app on disk.
    (CHECK / "livesim2.json").write_text(json.dumps({"channels": [{"name": n, "startNr": 1} for n in ("plain", "gap", "chunks")]}))
    (CHECK / "nagare.yaml").write_text("""apiVersion: ingest.nagare.media/v1alpha1
kind: Config
servers:
  - name: default
    address: :8080
    http: {}
    apps:
      - name: dash
        http: { host: "**", path: /dash }
        dashAndHlsIngest: { volumeRef: { name: dashFs } }
      - name: hls
        http: { host: "**", path: /hls }
        dashAndHlsIngest: { volumeRef: { name: hlsFs } }
volumes:
  - name: dashFs
    fs: { path: /r/check/nagare/dash }
  - name: hlsFs
    fs: { path: /r/check/nagare/hls }
""")
    run(["docker", "rm", "-f", "c15g-livesim2", "c15g-nagare"])
    run(["docker", "network", "rm", NETWORK])
    must(run(["docker", "network", "create", NETWORK]), "docker network create")
    try:
        must(run(["docker", "run", "-d", "--name", "c15g-livesim2", "--network", NETWORK, "-v", f"{RECEIVERS}:/r",
                  "--entrypoint", "/r/bin/cmaf-ingest-receiver", IMAGE, "-port", "8080", "-storage", "/r/check/livesim2",
                  "-prefix", "/upload", "-config", "/r/check/livesim2.json"]), "start livesim2")
        must(run(["docker", "run", "-d", "--name", "c15g-nagare", "--network", NETWORK, "-v", f"{RECEIVERS}:/r",
                  "--entrypoint", "/r/bin/nagare-ingest", IMAGE, "-c", "/r/check/nagare.yaml"]), "start nagare")
        time.sleep(2)

        print("== livesim2 (DASH-IF Interface-1)")
        for case, channel in (("i1_plain", "plain"), ("i1_gap", "gap"), ("i1_chunks", "chunks")):
            r = push(case, f"http://c15g-livesim2:8080/upload/{channel}/")
            check(r.returncode == 0, f"{case}: every upload accepted")
            stored = CHECK / "livesim2" / channel / "video"
            parts = sorted(glob.glob(str(stored / "[0-9]*.cmfv")), key=lambda p: int(Path(p).stem))
            theirs, _ = frames_ffmpeg(joined([stored / "init.cmfv", *parts], CHECK / f"{case}_livesim2.mp4"))
            tree = CHECK / "in" / case / "tree" / "video"
            ours, _ = frames_ffmpeg(joined([tree / "init.cmfv", *sorted(glob.glob(str(tree / "segment-*.cmfv")),
                                                key=lambda p: int(Path(p).stem.split("-")[1]))], CHECK / f"{case}_ours.mp4"))
            check(theirs == ours and len(ours) == len(source), f"{case}: livesim2's stored track decodes to our {len(ours)} frames")
        logs = run(["docker", "logs", "c15g-livesim2"]).stderr + run(["docker", "logs", "c15g-livesim2"]).stdout
        for channel in ("plain", "gap", "chunks"):
            n = sum(1 for l in logs.splitlines() if "lsmg indicating last segment" in l and f"chName={channel} " in l)
            check(n == 1, f"livesim2 logged lmsg once for channel {channel} ({n})")

        print("== nagare-media (DASH-IF Interface-2)")
        for case in ("hls_every", "hls_ends", "dash_every", "dash_ends", "matter_hls", "matter_hls_two"):
            app = "dash" if case.startswith("dash") else "hls"
            r = push(case, f"http://c15g-nagare:8080/{app}/{case}.str/")
            check(r.returncode == 0, f"{case}: every upload accepted")
            stored = next(Path(CHECK / "nagare" / app).rglob(f"{case}.str"), None)
            same = stored is not None and not filecmp.dircmp(CHECK / "in" / case / "tree", stored).diff_files and \
                run(["diff", "-r", str(CHECK / "in" / case / "tree"), str(stored)]).returncode == 0
            check(same, f"{case}: nagare's stored tree byte-identical to ours")
        # Every Matter session, joined, must give the source's frames. A player plays ONE variant: with
        # two streams each variant's own playlist is decoded (ffmpeg, which blocks .init unless allowed),
        # and the multivariant playlist through GPAC — ffmpeg's demuxer prints parser messages while it
        # probes two fMP4 variants at once, though each alone is clean and its frames are right (C1.15g).
        for case, variants in (("matter_hls", ["video"]), ("matter_hls_two", ["video1", "video2"])):
            stored = next(Path(CHECK / "nagare" / "hls").rglob(f"{case}.str"))
            sessions = sorted(stored.glob("session_*"), key=lambda p: int(p.name.split("_")[1]))
            for v in variants:
                got, errs = [], []
                for session in sessions:
                    playlist = session / "index.m3u8" if len(variants) == 1 else session / v / "index.m3u8"
                    f, e = frames_ffmpeg(playlist, "-allowed_extensions", "ALL")
                    got += f
                    errs += [e] if e else []
                check(got == source and not errs, f"{case} {v}: {len(sessions)} sessions decode to the source's {len(source)} frames (ffmpeg)")
            if len(variants) > 1:
                got = []
                for i, session in enumerate(sessions):
                    out = CHECK / f"{case}_{i}.yuv"
                    r = run(["gpac", "-i", str(session / "index.m3u8"), "-o", str(out)])
                    data = out.read_bytes() if out.exists() else b""
                    got += [hashlib.md5(data[k:k + FRAME]).hexdigest() for k in range(0, len(data), FRAME)]
                    errs += [l for l in r.stderr.splitlines() if "error" in l.lower()]
                check(got == source and not errs, f"{case}: the multivariant playlists decode to the source's frames (GPAC)")

        print("== ours (h2_receiver, HTTP/2)")
        port = free_port()
        log = open(CHECK / "ours.log", "w")
        ours_proc = subprocess.Popen([str(BUILD / "h2_receiver"), str(port), "--out", str(CHECK / "ours"), "--point", "/up/"],
                                     stdout=log, stderr=subprocess.STDOUT)
        try:
            time.sleep(0.5)
            for case in ("i1_plain", "i1_gap", "i1_chunks", "hls_every", "hls_ends", "dash_every", "dash_ends",
                         "matter_hls", "matter_hls_two"):
                r = run([str(BUILD / "h2_upload"), "replay", str(CHECK / "in" / case), "127.0.0.1", str(port), "--prefix", f"/up/{case}/"])
                check(r.returncode == 0, f"{case}: every upload accepted")
                stored = CHECK / "ours" / "up" / case
                check(run(["diff", "-r", str(CHECK / "in" / case / "tree"), str(stored)]).returncode == 0,
                      f"{case}: our stored tree byte-identical to ours")
                if case.startswith("i1_"):
                    mine, _ = frames_ffmpeg(joined([stored / "video" / "init.cmfv", *sorted(glob.glob(str(stored / "video" / "segment-*.cmfv")),
                                                    key=lambda p: int(Path(p).stem.split("-")[1]))], CHECK / f"{case}_h2.mp4"))
                    theirs, _ = frames_ffmpeg(CHECK / f"{case}_livesim2.mp4")
                    check(mine == theirs and mine, f"{case}: our stored track decodes to livesim2's {len(theirs)} frames")
            mine = [int(x) for x in run(["bash", "-c", curl_lines(f"http://127.0.0.1:{port}/up/invalid/", CHECK / "in" / "invalid",
                                                                  "--http2-prior-knowledge")]).stdout.split()]
        finally:
            ours_proc.terminate()
            ours_proc.wait()
            log.close()
        problems = [l for l in (CHECK / "ours.log").read_text().splitlines() if l.startswith("problem:")]
        check(not problems, f"no problem reported ({len(problems)})")

        print("== ours over TLS 1.3 (h2_receiver --tls, client certificates required)")
        certs = CHECK / "tls"
        must(run([sys.executable, "-I", str(REPO / "apps" / "gen_test_certs.py"), "--pem", str(certs)]), "gen_test_certs")
        port = free_port()
        log = open(CHECK / "ours_tls.log", "w")
        tls_proc = subprocess.Popen([str(BUILD / "h2_receiver"), str(port), "--out", str(CHECK / "ours_tls"), "--point", "/up/",
                                     "--tls", "--cert", str(certs / "ec_server.pem"), "--key", str(certs / "ec_server.key"),
                                     "--client-ca", str(certs / "ec_root.pem")], stdout=log, stderr=subprocess.STDOUT)
        client_tls = ["--tls", "--ca", str(certs / "ec_root.pem"), "--name", "ingest.test"]
        identity = ["--cert", str(certs / "client_chain.pem"), "--key", str(certs / "client.key")]
        try:
            time.sleep(0.5)
            for case in ("i1_plain", "i1_gap", "i1_chunks", "hls_every", "hls_ends", "dash_every", "dash_ends",
                         "matter_hls", "matter_hls_two"):
                r = run([str(BUILD / "h2_upload"), "replay", str(CHECK / "in" / case), "127.0.0.1", str(port),
                         "--prefix", f"/up/{case}/", *client_tls, *identity])
                same = run(["diff", "-r", str(CHECK / "in" / case / "tree"), str(CHECK / "ours_tls" / "up" / case)]).returncode == 0
                check(r.returncode == 0 and "TLSv1.3" in r.stdout and same, f"{case}: accepted over TLS 1.3, stored tree byte-identical")
            r = run([str(BUILD / "h2_upload"), "replay", str(CHECK / "in" / "i1_plain"), "127.0.0.1", str(port),
                     "--prefix", "/up/nocert/", *client_tls])
            check(r.returncode != 0 and ": 403" in r.stdout and not (CHECK / "ours_tls" / "up" / "nocert").exists(),
                  "without a client certificate: 403, nothing stored")
            print("== the recorder (pushav, generic profile) into ours over TLS")
            for iface in ("cmaf", "dash", "hls"):
                r = run([str(BUILD / "pushav"), str(CLIP), f"https://127.0.0.1:{port}/up/pushav_{iface}/", "--interface", iface,
                         "--segment-ms", "2000", "--speed", "4", "--ca", str(certs / "ec_root.pem"),
                         "--cert", str(certs / "client_chain.pem"), "--key", str(certs / "client.key")])
                stored = CHECK / "ours_tls" / "up" / f"pushav_{iface}" / "video"
                parts = sorted(glob.glob(str(stored / "segment-*.cmfv")), key=lambda p: int(Path(p).stem.split("-")[1]))
                frames = []
                if (stored / "init.cmfv").exists():
                    frames, _ = frames_ffmpeg(joined([stored / "init.cmfv", *parts], CHECK / f"pushav_{iface}.mp4"))
                check(r.returncode == 0 and frames == source,
                      f"pushav {iface}: {len(parts)} segments, the stored track decodes to the source's {len(source)} frames ({len(frames)})")
        finally:
            tls_proc.terminate()
            tls_proc.wait()
            log.close()

        print("== invalid uploads (DASH-IF §5.3)")
        def theirs(base):
            r = run(["docker", "run", "--rm", "--network", NETWORK, "-v", f"{CHECK / 'in'}:/data:ro", "--entrypoint", "bash", IMAGE,
                     "-c", curl_lines(base, "/data/invalid")])
            return [int(x) for x in r.stdout.split()]
        livesim2 = theirs("http://c15g-livesim2:8080/upload/invalid/")
        nagare = theirs("http://c15g-nagare:8080/dash/invalid.str/")
        print(f"      {'upload':<28} {'ours':>4} {'livesim2':>9} {'nagare':>7}")
        for i, (what, _, _, _, expected) in enumerate(INVALID):
            got = mine[i] if i < len(mine) else 0
            row = f"{what:<28} {got:>4} {livesim2[i] if i < len(livesim2) else '-':>9} {nagare[i] if i < len(nagare) else '-':>7}"
            check(got == expected, row)
    finally:
        run(["docker", "rm", "-f", "c15g-livesim2", "c15g-nagare"])
        run(["docker", "network", "rm", NETWORK])

    if failures:
        print(f"\n{len(failures)} check(s) failed")
        return 1
    print("\neverything held")
    return 0


if __name__ == "__main__":
    sys.exit(main())
