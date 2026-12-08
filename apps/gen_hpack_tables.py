#!/usr/bin/env python3
"""gen_hpack_tables.py — Step C1.17: HPACK's tables and test vectors, generated from RFC 7541 itself.

    curl -sS -o rfc7541.txt https://www.rfc-editor.org/rfc/rfc7541.txt
    python3 apps/gen_hpack_tables.py rfc7541.txt

writes
    src/http2/hpack_tables.inc           Appendix A (the 61-entry static table) and
                                         Appendix B (the 257-symbol Huffman code)
    tests/hpack_rfc7541_examples.inc     Appendix C (every example: bytes, headers, table after)

Nothing typed by hand. The parse checks itself: 61 static entries in order, 257 Huffman
codes whose bit strings match their hex, a canonical code, and in Appendix C every table
entry's stated size equal to name + value + 32 and every table total equal to their sum.
"""

import re
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent


def clean(lines):
    """The RFC without its page breaks (footer, header, form feed)."""
    out = []
    for l in lines:
        if l.startswith("\f") or re.match(r"^Peon & Ruellan .*\[Page \d+\]$", l) or re.match(r"^RFC 7541 +HPACK +May 2015$", l):
            continue
        out.append(l)
    return out


def static_table(lines):
    entries = []
    for l in lines:
        m = re.match(r"^\s+\| (\d+)\s+\| (\S+)\s+\| (.*?)\s*\|$", l)
        if m and int(m.group(1)) == len(entries) + 1:
            entries.append((m.group(2), m.group(3)))
    assert len(entries) == 61, f"static table: {len(entries)} entries"
    assert entries[0] == (":authority", "") and entries[1] == (":method", "GET") and entries[60] == ("www-authenticate", "")
    return entries


def huffman(lines):
    codes = {}
    for l in lines:
        m = re.match(r"^\s+(?:'.'|EOS)?\s*\(\s*(\d+)\)\s+([|01]+)\s+([0-9a-f]+)\s+\[\s*(\d+)\]$", l)
        if m:
            sym, bits, hexv, n = int(m.group(1)), m.group(2).replace("|", ""), int(m.group(3), 16), int(m.group(4))
            assert len(bits) == n and int(bits, 2) == hexv, f"symbol {sym}: bits and hex disagree"
            codes[sym] = (hexv, n)
    assert sorted(codes) == list(range(257)), f"huffman: {len(codes)} symbols"
    # Canonical: sorted by (length, symbol), each code is the previous + 1, shifted when the length grows.
    order = sorted(codes, key=lambda s: (codes[s][1], s))
    code, length = 0, codes[order[0]][1]
    for i, s in enumerate(order):
        c, n = codes[s]
        if i:
            code = (code + 1) << (n - length)
        length = n
        assert c == code, f"symbol {s}: not canonical"
    return codes


def examples(lines):
    """Appendix C, sections C.2.1 .. C.6.3."""
    text = lines[next(i for i, l in enumerate(lines) if l.startswith("Appendix C.")):]
    sections, cur = [], None
    for l in text:
        m = re.match(r"^(C\.[2-6]\.\d)\.\s+(.*)$", l)
        if m:
            cur = {"id": m.group(1), "title": m.group(2), "lines": []}
            sections.append(cur)
        elif re.match(r"^(C\.\d\.|Appendix D|Authors' Addresses|Acknowledgments)", l):
            cur = None
        elif cur:
            cur["lines"].append(l)
    out = []
    for s in sections:
        ls = s["lines"]

        def block(title):
            # (the RFC writes both "Dynamic Table" and "Dynamic table")
            at = next(k for k, l in enumerate(ls) if l.strip().lower().startswith(title.lower()))
            if "empty" in ls[at]:
                return [], ls[at]
            i = at + 1
            while i < len(ls) and not ls[i].strip():
                i += 1
            got = []
            while i < len(ls) and ls[i].strip():
                got.append(ls[i])
                i += 1
            return got, ls[at]

        def header_list(rows):
            joined = []
            for r in rows:
                r = r.strip()
                if joined and not re.match(r"^:?[a-z][a-z0-9-]*: ", r) and not re.match(r"^:?[a-z][a-z0-9-]*:$", r):
                    joined[-1] += " " + r  # a value wrapped onto the next line
                else:
                    joined.append(r)
            return [tuple(h.split(": ", 1)) if ": " in h else (h.rstrip(":"), "") for h in joined]

        headers = header_list(block("Header list to encode:")[0])
        hexdump = "".join(r.split("|")[0].replace(" ", "") for r in block("Hex dump of encoded data:")[0])
        rows, title = block("Dynamic Table (after decoding):")
        table, size = [], 0
        if "empty" in title:
            pass
        else:
            entries = []
            for r in rows:
                m = re.match(r"^\s+\[\s*\d+\] \(s =\s*(\d+)\) (.*)$", r)
                t = re.match(r"^\s+Table size:\s*(\d+)$", r)
                if m:
                    entries.append([int(m.group(1)), m.group(2)])
                elif t:
                    size = int(t.group(1))
                else:
                    entries[-1][1] += " " + r.strip()  # wrapped
            for s_, h in entries:
                name, value = h.split(": ", 1) if ": " in h else (h.rstrip(":"), "")
                assert len(name) + len(value) + 32 == s_, f"{s['id']}: entry size {s_} for {name}"
                table.append((name, value))
            assert size == sum(len(n) + len(v) + 32 for n, v in table), f"{s['id']}: table size"
        out.append({"id": s["id"], "title": s["title"], "hex": hexdump, "headers": headers, "table": table, "size": size})
    assert [e["id"] for e in out][:4] == ["C.2.1", "C.2.2", "C.2.3", "C.2.4"] and len(out) == 16, [e["id"] for e in out]
    return out


def c_string(s):
    return '"' + s.replace("\\", "\\\\").replace('"', '\\"') + '"'


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    lines = clean(Path(sys.argv[1]).read_text().splitlines())
    st = static_table(lines)
    hf = huffman(lines)
    ex = examples(lines)

    t = ["// hpack_tables.inc — GENERATED by apps/gen_hpack_tables.py from RFC 7541. Do not edit.", "",
         "// Appendix A: the static table, entries 1 .. 61 (index 0 is unused).",
         "const StaticEntry kStaticTable[62] = {", '    {"", ""},']
    t += [f"    {{{c_string(n)}, {c_string(v)}}},  // {i + 1}" for i, (n, v) in enumerate(st)]
    t += ["};", "", "// Appendix B: the Huffman code of each symbol (0 .. 255, 256 = EOS): code and length in bits.",
          "const HuffmanCode kHuffmanCodes[257] = {"]
    t += [f"    {{0x{hf[s][0]:08x}, {hf[s][1]:2}}},  // {s}" + (f" {chr(s)!r}" if 32 <= s < 127 else "") for s in range(257)]
    t += ["};", ""]
    (REPO / "src/http2/hpack_tables.inc").write_text("\n".join(t))

    v = ["// hpack_rfc7541_examples.inc — GENERATED by apps/gen_hpack_tables.py from RFC 7541", "// Appendix C. Do not edit.", "",
         "const Rfc7541Example kRfc7541Examples[] = {"]
    for e in ex:
        hs = ", ".join(f"{{{c_string(n)}, {c_string(x)}}}" for n, x in e["headers"])
        ts = ", ".join(f"{{{c_string(n)}, {c_string(x)}}}" for n, x in e["table"])
        v.append(f'    {{"{e["id"]}", {c_string(e["title"])}, "{e["hex"]}",\n     {{{hs}}},\n     {{{ts}}}, {e["size"]}}},')
    v += ["};", ""]
    (REPO / "tests/hpack_rfc7541_examples.inc").write_text("\n".join(v))
    print(f"static table 61, huffman 257 (canonical), {len(ex)} examples: " + " ".join(e["id"] for e in ex))


if __name__ == "__main__":
    main()
