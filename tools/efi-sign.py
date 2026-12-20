#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Signs an EFI application for UEFI Secure Boot (Authenticode, RSA/SHA-256).

    efi-sign.py <key.pem> <cert.pem> <in.efi> <out.efi> [--passin <openssl source>]

The loader's own signature, the one firmware checks before it starts it; what
the loader checks in turn is boot-sign.py's. OpenSSL makes the signature.
"""

import hashlib
import struct
import subprocess
import sys


def der(tag, *parts):
    body = b"".join(parts)
    n = len(body)
    if n < 0x80:
        size = bytes([n])
    else:
        raw = n.to_bytes((n.bit_length() + 7) // 8, "big")
        size = bytes([0x80 | len(raw)]) + raw
    return bytes([tag]) + size + body


def oid(text):
    n = [int(x) for x in text.split(".")]
    out = bytes([n[0] * 40 + n[1]])
    for v in n[2:]:
        part = [v & 0x7f]
        while v > 0x7f:
            v >>= 7
            part.insert(0, 0x80 | (v & 0x7f))
        out += bytes(part)
    return der(0x06, out)


def split(data):
    """The elements of a DER body, each with its tag and length."""
    out = []
    i = 0
    while i < len(data):
        n = data[i + 1]
        head = 2
        if n & 0x80:
            head += n & 0x7f
            n = int.from_bytes(data[i + 2:i + head], "big")
        out.append((data[i:i + head + n], data[i + head:i + head + n]))
        i += head + n
    return out


def pe_digest(pe):
    """The image's hash as firmware takes it: the headers but for the checksum
    and the certificate entry, each section in file order, then what is left."""
    opt = struct.unpack_from("<I", pe, 0x3c)[0] + 24
    if struct.unpack_from("<H", pe, opt)[0] != 0x20b:
        raise SystemExit("efi-sign: not a PE32+ image")
    entry = opt + 144
    if struct.unpack_from("<II", pe, entry) != (0, 0):
        raise SystemExit("efi-sign: already signed")
    headers = struct.unpack_from("<I", pe, opt + 60)[0]
    h = hashlib.sha256(pe[:opt + 64] + pe[opt + 68:entry] + pe[entry + 8:headers])
    done = headers
    table = opt + struct.unpack_from("<H", pe, opt - 4)[0]
    sections = [struct.unpack_from("<II", pe, table + 40 * i + 16)
                for i in range(struct.unpack_from("<H", pe, opt - 18)[0])]
    for size, at in sorted(sections, key=lambda s: s[1]):
        if size:
            h.update(pe[at:at + size])
            done += size
    h.update(pe[done:])
    return h.digest(), entry


def openssl(args, data=None):
    # The caller's own paths, as a list with no shell.
    r = subprocess.run(["openssl", *args], input=data, capture_output=True)  # nosemgrep: python.lang.security.audit.dangerous-subprocess-use-tainted-env-args.dangerous-subprocess-use-tainted-env-args
    if r.returncode != 0:
        raise SystemExit("efi-sign: openssl: " + r.stderr.decode(errors="replace").strip())
    return r.stdout


def pkcs7(digest, key, cert_pem, passin):
    null = der(0x05)
    sha256 = der(0x30, oid("2.16.840.1.101.3.4.2.1"), null)
    content_type = oid("1.3.6.1.4.1.311.2.1.4")     # SPC_INDIRECT_DATA
    # SPC_PE_IMAGE_DATA: no flags, and a file link nobody reads.
    image = der(0x30, oid("1.3.6.1.4.1.311.2.1.15"),
                der(0x30, der(0x03, b"\0"), der(0xa0, der(0xa2, der(0x80)))))
    body = image + der(0x30, sha256, der(0x04, digest))
    attributes = sorted([
        der(0x30, oid("1.2.840.113549.1.9.3"), der(0x31, content_type)),
        der(0x30, oid("1.2.840.113549.1.9.4"),
            der(0x31, der(0x04, hashlib.sha256(body).digest())))])
    args = ["dgst", "-sha256", "-sign", key]
    if passin:
        args += ["-passin", passin]
    signature = openssl(args, der(0x31, *attributes))
    cert = openssl(["x509", "-in", cert_pem, "-outform", "DER"])
    tbs = split(split(split(cert)[0][1])[0][1])
    serial, issuer = tbs[1][0], tbs[3][0]           # after the [0] version
    signer = der(0x30, der(0x02, b"\1"), der(0x30, issuer, serial), sha256,
                 der(0xa0, *attributes), der(0x30, oid("1.2.840.113549.1.1.1"), null),
                 der(0x04, signature))
    signed = der(0x30, der(0x02, b"\1"), der(0x31, sha256),
                 der(0x30, content_type, der(0xa0, der(0x30, body))),
                 der(0xa0, cert), der(0x31, signer))
    return der(0x30, oid("1.2.840.113549.1.7.2"), der(0xa0, signed))


def main():
    args = sys.argv[1:]
    passin = None
    if "--passin" in args:
        i = args.index("--passin")
        passin = args[i + 1]
        del args[i:i + 2]
    if len(args) != 4:
        print(__doc__.strip())
        return 2
    key, cert, src, dst = args
    with open(src, "rb") as f:
        pe = bytearray(f.read())
    pe += bytes(-len(pe) % 8)
    digest, entry = pe_digest(pe)
    blob = pkcs7(digest, key, cert, passin)
    blob += bytes(-len(blob) % 8)
    # WIN_CERTIFICATE: length, revision 2.0, PKCS#7.
    record = struct.pack("<IHH", 8 + len(blob), 0x0200, 0x0002) + blob
    struct.pack_into("<II", pe, entry, len(pe), len(record))
    with open(dst, "wb") as f:
        f.write(pe + record)
    return 0


if __name__ == "__main__":
    sys.exit(main())
