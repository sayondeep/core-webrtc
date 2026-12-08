#!/usr/bin/env python3
"""gen_test_certs.py — Step C1.19a: certificates and keys FOR TESTS ONLY, made with the openssl CLI.

    python3 apps/gen_test_certs.py --inc tests/tls_test_certs.inc   # the unit tests' set (committed)
    python3 apps/gen_test_certs.py --pem build-cmaf/tls             # PEM files for the tools (h2_receiver, h2_upload)
    python3 apps/gen_test_certs.py --pem-from-inc tests/tls_test_certs.inc build-cmaf/tls_inc
                    # PEM files of the COMMITTED set (C1.24a: the board embeds it; the Mac's receiver must match)

The set, valid 2025-2045 unless said otherwise:
  rsa_root          RSA-2048 CA — like push_av_server's own root
  rsa_server        RSA-2048, signed by rsa_root; names localhost, ingest.test, 127.0.0.1
  ec_root           P-256 CA
  ec_intermediate   P-256 CA, signed by ec_root (pathlen 0)
  ec_server         P-256, signed by ec_root; the same names
  client            P-256 (Matter's key type), signed by ec_intermediate — the chain needs the
                    intermediate: our identity carries it, as Matter's IntermediateCertificates do
  other_root        P-256 CA nobody trusts; other_client is signed by it
  expired_server    P-256, signed by ec_root, valid 2020-2021 only

Keys are PKCS#8 DER in the .inc, PEM in --pem. These keys are public test fixtures: never use
them for anything else. Tooling, not product.
"""

import argparse
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path

VALID = ("20250101000000Z", "20450101000000Z")
NAMES = "subjectAltName=DNS:localhost,DNS:ingest.test,IP:127.0.0.1"


def openssl(*args):
    r = subprocess.run(["openssl", *args], capture_output=True, text=True)
    if r.returncode:
        sys.exit(f"openssl {' '.join(args)}:\n{r.stderr}")
    return r.stdout


def make(d: Path):
    def key(name, kind):
        opts = ["-algorithm", "EC", "-pkeyopt", "ec_paramgen_curve:P-256"] if kind == "ec" else \
               ["-algorithm", "RSA", "-pkeyopt", "rsa_keygen_bits:2048"]
        openssl("genpkey", *opts, "-out", str(d / f"{name}.key"))

    def root(name, kind, cn):
        key(name, kind)
        openssl("req", "-x509", "-new", "-key", str(d / f"{name}.key"), "-subj", f"/O=wr test/CN={cn}",
                "-not_before", VALID[0], "-not_after", VALID[1],
                "-addext", "basicConstraints=critical,CA:TRUE", "-addext", "keyUsage=critical,keyCertSign,cRLSign",
                "-out", str(d / f"{name}.pem"))

    def leaf(name, kind, cn, issuer, ext, valid=VALID):
        key(name, kind)
        openssl("req", "-new", "-key", str(d / f"{name}.key"), "-subj", f"/O=wr test/CN={cn}", "-out", str(d / f"{name}.csr"))
        (d / f"{name}.ext").write_text("[v3]\n" + "\n".join(ext) + "\n")
        openssl("x509", "-req", "-in", str(d / f"{name}.csr"), "-CA", str(d / f"{issuer}.pem"), "-CAkey", str(d / f"{issuer}.key"),
                "-set_serial", str(zlib.crc32(name.encode()) + 1), "-not_before", valid[0], "-not_after", valid[1],
                "-extfile", str(d / f"{name}.ext"), "-extensions", "v3", "-out", str(d / f"{name}.pem"))

    server = ["basicConstraints=CA:FALSE", "extendedKeyUsage=serverAuth", NAMES]
    client = ["basicConstraints=CA:FALSE", "keyUsage=critical,digitalSignature", "extendedKeyUsage=clientAuth"]
    root("rsa_root", "rsa", "test RSA root")
    leaf("rsa_server", "rsa", "ingest.test", "rsa_root", ["keyUsage=critical,digitalSignature,keyEncipherment", *server])
    root("ec_root", "ec", "test EC root")
    leaf("ec_intermediate", "ec", "test EC intermediate", "ec_root",
         ["basicConstraints=critical,CA:TRUE,pathlen:0", "keyUsage=critical,keyCertSign,cRLSign"])
    leaf("ec_server", "ec", "ingest.test", "ec_root", ["keyUsage=critical,digitalSignature", *server])
    leaf("client", "ec", "camera-1", "ec_intermediate", client)
    root("other_root", "ec", "untrusted root")
    leaf("other_client", "ec", "camera-2", "other_root", client)
    leaf("expired_server", "ec", "ingest.test", "ec_root", ["keyUsage=critical,digitalSignature", *server],
         ("20200101000000Z", "20210101000000Z"))
    return ["rsa_root", "rsa_server", "ec_root", "ec_intermediate", "ec_server", "client", "other_root", "other_client",
            "expired_server"]


def c_array(name, data):
    rows = [", ".join(f"0x{b:02x}" for b in data[i:i + 16]) for i in range(0, len(data), 16)]
    return f"const uint8_t {name}[] = {{\n  " + ",\n  ".join(rows) + "\n};\n"


def pem_from_inc(inc: Path, out: Path):
    """The .inc's arrays (kEcRootCert, kEcServerKey ...) back to PEM files: ec_root.pem, ec_server.key ..."""
    import base64, re
    out.mkdir(parents=True, exist_ok=True)
    for ident, kind, body in re.findall(r"const uint8_t k(\w+?)(Cert|Key)\[\] = \{([^}]*)\}", inc.read_text()):
        der = bytes(int(x, 16) for x in re.findall(r"0x([0-9a-f]{2})", body))
        stem = re.sub(r"(?<!^)([A-Z])", r"_\1", ident).lower()  # EcServer -> ec_server
        label = "PRIVATE KEY" if kind == "Key" else "CERTIFICATE"
        b64 = base64.b64encode(der).decode()
        text = f"-----BEGIN {label}-----\n" + "\n".join(b64[i:i + 64] for i in range(0, len(b64), 64)) + f"\n-----END {label}-----\n"
        (out / (stem + (".key" if kind == "Key" else ".pem"))).write_text(text)
    (out / "client_chain.pem").write_text((out / "client.pem").read_text() + (out / "ec_intermediate.pem").read_text())
    print(f"wrote {out}/ from {inc}")


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--inc", type=Path)
    p.add_argument("--pem", type=Path)
    p.add_argument("--pem-from-inc", nargs=2, type=Path, metavar=("INC", "DIR"))
    a = p.parse_args()
    if a.pem_from_inc:
        return pem_from_inc(*a.pem_from_inc)
    if not a.inc and not a.pem:
        p.error("--inc and/or --pem (or --pem-from-inc)")
    with tempfile.TemporaryDirectory() as tmp:
        d = Path(tmp)
        names = make(d)
        if a.inc:
            out = ["// tls_test_certs.inc — generated by apps/gen_test_certs.py; do not edit.\n"
                   "// Certificates (DER) and PKCS#8 keys FOR TESTS ONLY — public fixtures, never trust them.\n"]
            for n in names:
                ident = "".join(w.capitalize() for w in n.split("_"))
                cert = subprocess.run(["openssl", "x509", "-in", str(d / f"{n}.pem"), "-outform", "DER"], capture_output=True).stdout
                k = subprocess.run(["openssl", "pkey", "-in", str(d / f"{n}.key"), "-outform", "DER"], capture_output=True).stdout
                out.append(c_array(f"k{ident}Cert", cert))
                out.append(c_array(f"k{ident}Key", k))
            a.inc.write_text("\n".join(out))
            print(f"wrote {a.inc}")
        if a.pem:
            a.pem.mkdir(parents=True, exist_ok=True)
            for n in names:
                (a.pem / f"{n}.pem").write_text((d / f"{n}.pem").read_text())
                (a.pem / f"{n}.key").write_text((d / f"{n}.key").read_text())
            # The client's chain as one file: its certificate, then the intermediate (how curl and openssl take it).
            (a.pem / "client_chain.pem").write_text((d / "client.pem").read_text() + (d / "ec_intermediate.pem").read_text())
            print(f"wrote {a.pem}/")


if __name__ == "__main__":
    main()
