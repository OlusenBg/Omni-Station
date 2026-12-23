# Omni-Station release signing, shared by keygen and sign-eboot (Python 3, standard library only).
#
# Ed25519 (RFC 8032, pure), from the RFC's reference code (section 6). Slow but simple: signing one
# eboot.bin takes well under a second (the file itself is only hashed, with SHA-256).
#
# What gets signed (updater.cpp checks the same): the 32-byte SHA-256 of eboot.bin followed by the
# version text ("1.0.1"), so a signature can't be reused for another file or another version number.
import hashlib
import os
import re

KEY_FILE_DEFAULT = os.path.expanduser("~/.omni-station/release-key.txt")

p = 2**255 - 19
L = 2**252 + 27742317777372353535851937790883648493
d = -121665 * pow(121666, p - 2, p) % p
_I = pow(2, (p - 1) // 4, p)


def _sha512(b):
    return hashlib.sha512(b).digest()


def _add(P, Q):
    A, B = (P[1] - P[0]) * (Q[1] - Q[0]) % p, (P[1] + P[0]) * (Q[1] + Q[0]) % p
    C, D = 2 * P[3] * Q[3] * d % p, 2 * P[2] * Q[2] % p
    E, F, G, H = B - A, D - C, D + C, B + A
    return (E * F % p, G * H % p, F * G % p, E * H % p)


def _mul(s, P):
    Q = (0, 1, 1, 0)
    while s > 0:
        if s & 1:
            Q = _add(Q, P)
        P = _add(P, P)
        s >>= 1
    return Q


def _recover_x(y, sign):
    if y >= p:
        return None
    x2 = (y * y - 1) * pow(d * y * y + 1, p - 2, p)
    if x2 == 0:
        return None if sign else 0
    x = pow(x2, (p + 3) // 8, p)
    if (x * x - x2) % p != 0:
        x = x * _I % p
    if (x * x - x2) % p != 0:
        return None
    if (x & 1) != sign:
        x = p - x
    return x


_gy = 4 * pow(5, p - 2, p) % p
_gx = _recover_x(_gy, 0)
G = (_gx, _gy, 1, _gx * _gy % p)


def _compress(P):
    zinv = pow(P[2], p - 2, p)
    x, y = P[0] * zinv % p, P[1] * zinv % p
    return int.to_bytes(y | ((x & 1) << 255), 32, "little")


def _decompress(s):
    y = int.from_bytes(s, "little")
    sign = y >> 255
    y &= (1 << 255) - 1
    x = _recover_x(y, sign)
    return None if x is None else (x, y, 1, x * y % p)


def _expand(secret):
    h = _sha512(secret)
    a = int.from_bytes(h[:32], "little")
    a &= (1 << 254) - 8
    a |= 1 << 254
    return a, h[32:]


def public_key(secret):
    a, _ = _expand(secret)
    return _compress(_mul(a, G))


def sign(secret, msg):
    a, prefix = _expand(secret)
    A = _compress(_mul(a, G))
    r = int.from_bytes(_sha512(prefix + msg), "little") % L
    R = _compress(_mul(r, G))
    h = int.from_bytes(_sha512(R + A + msg), "little") % L
    s = (r + h * a) % L
    return R + int.to_bytes(s, 32, "little")


def verify(public, msg, signature):
    if len(public) != 32 or len(signature) != 64:
        return False
    A = _decompress(public)
    R = _decompress(signature[:32])
    if A is None or R is None:
        return False
    s = int.from_bytes(signature[32:], "little")
    if s >= L:
        return False
    h = int.from_bytes(_sha512(signature[:32] + public + msg), "little") % L
    sB = _mul(s, G)
    hA = _mul(h, A)
    return _compress(sB) == _compress(_add(R, hA))


# --- files ----------------------------------------------------------------------------------------

VERSION_RE = re.compile(r"^[0-9]+\.[0-9]+\.[0-9]+$")


def file_sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.digest()


def signed_message(digest, version):
    return digest + version.encode("ascii")


def read_key(path):
    secret = None
    with open(path) as f:
        for line in f:
            if line.startswith("secret "):
                secret = bytes.fromhex(line.split()[1])
    if secret is None or len(secret) != 32:
        raise SystemExit(f"{path}: no 'secret <64 hex digits>' line - not a key file from tools/release/keygen")
    return secret


def c_array(public):
    return ", ".join(f"0x{b:02x}" for b in public)


def sig_text(version, size, digest, signature):
    return (
        "omni-station-signature 1\n"
        f"version {version}\n"
        f"size {size}\n"
        f"sha256 {digest.hex()}\n"
        f"ed25519 {signature.hex()}\n"
    )


def parse_sig(text):
    fields = {}
    for line in text.splitlines():
        parts = line.split(" ", 1)
        if len(parts) == 2:
            fields[parts[0]] = parts[1].strip()
    return fields
