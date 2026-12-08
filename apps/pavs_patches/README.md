# Patches for Matter's Push AV reference server (testing only)

Matter's reference server, `push_av_server` (connectedhomeip `src/tools/push_av_server`), is
what certification uses to check a camera's uploads. Testing our Matter output against it
(C1.15f) found two issues that make **every HLS upload fail, for every camera**. The two patches
here fix them, so we can test our HLS end to end until upstream does.

| Patch | Fixes | Kind |
|---|---|---|
| `0001-extinf-header-case-insensitive.patch` | every HLS segment refused: `X-EXTINF-duration` looked up case-sensitively | a bug |
| `0002-hls-playlists-current-spec.patch` | the spec's `#EXT-X-PLAYLIST-TYPE:EVENT` refused; `VOD` demanded | a rule older than the spec |

Interface-1 (what certification covers today; Interface-2 DASH and HLS are still provisional,
"P, M", in the spec) and DASH pass the **unchanged** server. The patches only matter for HLS.

## Rules

- **Never in the server's own tree.** `apps/pavs_check.py --patched` copies the server into the
  git-ignored `build-cmaf/receivers/pavs_check/server-src/` and patches that copy. Neither the
  connectedhomeip checkout nor this repository ever holds a modified server.
- **Certification-like runs use the unchanged server.** `python3 apps/pavs_check.py` (no
  option) is the run that says what a test lab would see today.
- **Expected results are written down** (`expected()` in `pavs_check.py`), for every combination:

  | Run | Our HLS (the spec, default) | HLS in the server's older style (`--reference-server`) |
  |---|---|---|
  | unchanged server | refused at its first media playlist (rule) | refused at segment 1001 (header) |
  | `--patch 0001` | refused at its first media playlist (rule) | passes |
  | `--patch 0002` | refused at segment 1001 (header) | refused at its first media playlist (spec rule) |
  | `--patched` (both) | **passes**, one and two streams, three sessions | refused at its first media playlist (spec rule) |

  Interface-1 and DASH pass in every run. Checked on the checkout (58e9b772ce9) and on
  `master` (d1c0f42, 2026-12-08).
- **When a patch no longer applies**, upstream changed that code — perhaps fixed it. The
  script stops and says so. Check upstream, then drop the patch (and its case in `expected()`).
  When both are fixed upstream, this folder goes away, and so may `--reference-server`.

## Running

```
python3 apps/pavs_check.py                  # unchanged server, from ~/chip/connectedhomeip
python3 apps/pavs_check.py --patched        # both patches, on a throwaway copy
python3 apps/pavs_check.py --patch 0001     # one patch only
python3 apps/pavs_check.py --master ...     # the server from connectedhomeip master (shallow clone)
```

The venv (with Hypercorn's own patch, which the server needs to see client certificates),
certificates and outputs are made in `build-cmaf/receivers/`.

---

# The two issues, for upstream

Written so it can be filed in project-chip/connectedhomeip as it is. Filing is a decision of
the person filing. The spec repository is CSA-member-only: in a public issue, quote the spec
text and the Matter version it is in, not internal commit hashes.

**Where.** `src/tools/push_av_server`. Found at 58e9b772ce9 (2026-10-28), re-checked on
`master` d1c0f42 (2026-12-08): both unchanged (the header lookup is now `validation.py:425`).
No issue or PR mentions `X-EXTINF-duration`.

**Why CI has not caught them.** The Linux camera-app (`examples/camera-app/linux`) supports only
Interface-1 and DASH — `IsCMAFInterfaceSupported(kInterface2HLS)` returns false — and the
`TC_PAVST_*` tests set `CMAFInterface` to Interface-1 or DASH, never HLS. So no HLS upload ever
reaches the server in CI.

**Setup.** Python 3.12, Hypercorn 0.17.3 with `hypercorn.patch`, `--strict-mode`, uploads with
`curl --http2` and a device certificate from `POST /certs/dev/keypair`.

## Issue 1 — Every HLS segment is rejected: `X-EXTINF-duration` is looked up case-sensitively

**What happens.** With `?interface=hls`, every media segment upload gets
`400 {"errors":["HLS media segments must include X-EXTINF-duration header"]}`, although the
header is sent.

**Reproduce** (after the multivariant playlist, the initial media playlist and the init):

```
$ curl -v --http2 --cacert root.pem --cert dev.pem --key dev.key -X PUT \
    -H "Content-Type: video/iso.segment" -H "X-EXTINF-duration: 2.00000" \
    --data-binary @segment_1001.m4s https://localhost:1234/streams/4/session_1/video/segment_1001.m4s
* ALPN: server accepted h2
* [HTTP/2] [1] [x-extinf-duration: 2.00000]
< HTTP/2 400
{"errors":["HLS media segments must include X-EXTINF-duration header"]}
```

**Cause** (line numbers of 58e9b772ce9):
- HTTP/2 sends header names in lowercase (RFC 9113 §8.2.1: field names MUST be lowercase), and
  Starlette stores them lowercase for HTTP/1.1 too.
- `src/api.py:143` passes `dict(req.headers)` to the validator: a plain dict with lowercase keys.
- `src/validation.py:371` looks up `headers.get('X-EXTINF-duration')` — mixed case, never found.
- `test/test_hls_validation.py` (lines 383, 410, 423, 436) calls the validator with a hand-made
  dict `{"X-EXTINF-duration": "10.5"}`, so the tests pass while real uploads fail.

**Fix (one line)** — patch 0001:

```python
extinf_duration = {k.lower(): v for k, v in headers.items()}.get('x-extinf-duration')
```

(or pass `req.headers`, Starlette's case-insensitive `Headers`, instead of `dict(req.headers)`).
A test through the HTTP layer (e.g. FastAPI's `TestClient`) would catch it.

## Issue 2 — The HLS playlist check contradicts the spec (`EVENT` is required; the server refuses it)

**Spec** (PushAVStreamTransport, CMAF Ingestion, Interface-2 HLS):
- the initial media playlist "SHALL contain a `#EXT-X-PLAYLIST-TYPE:EVENT` tag and SHALL NOT
  contain `#EXT-X-ENDLIST`, `#EXTINF`, or segment lines";
- the final one is uploaded again "adding all #EXTINF and Segment lines, and adding a
  `#EXT-X-ENDLIST` tag as the last line" — no change of playlist type.

**Server** (`src/validation.py`, 58e9b772ce9):
- lines 226-228: the initial playlist must NOT contain any `#EXT-X-PLAYLIST-TYPE`;
- lines 198-202: the final playlist must contain exactly `#EXT-X-PLAYLIST-TYPE:VOD`;
- `#EXT-X-ENDLIST` in the final playlist is not checked;
- `test/test_hls_validation.py:230-240` asserts that `EVENT` is rejected.

So a camera that follows the spec is refused at its first media playlist, and one that passes
the server does not follow the spec. History: the server's HLS checks (PR #43057, February 2026)
implemented the spec text of that time — initial playlist without a type, `VOD` at the end. A few
days later the spec was corrected ("Fix incorrect usage of PLAYLIST type VOD. Initial uploads
shall be EVENT without EXT-X-ENDLIST"), and the server was not updated.

**Fix** — patch 0002: require `#EXT-X-PLAYLIST-TYPE:EVENT` in the initial playlist; in the final
playlist require `#EXT-X-ENDLIST` as the last line instead of `VOD`. (The server's unit tests for
these rules would change with it.)

**Verified.** With both patches, a spec-conformant camera's HLS passes strict mode: one and two
video tracks over three sessions (17 and 31 uploads), no errors — on 58e9b772ce9 and on master.
