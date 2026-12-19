#!/usr/bin/env python3
"""Signs a launcher update feed (sdk/launcher/core/feed.h). Python 3, standard library only.

  feed_sign.py keygen KEYFILE            a new signing key (keep KEYFILE private, out of any repository); prints the
                                         public key for the feed file (<short>-updates.txt: "key <hex>")
  feed_sign.py pub KEYFILE               the public key again
  feed_sign.py sign KEYFILE FOLDER [--version V] [--notes TEXT] [--package NAME] [--launcher NAME]
                                         writes FOLDER/latest.json and latest.json.sig for the files named in FOLDER
                                         (default: the only *-package.zip and *Launcher.exe there)
  feed_sign.py check PUBHEX FOLDER       checks FOLDER/latest.json's signature and the files' hashes

The signature is Monocypher's EdDSA (Ed25519 with BLAKE2b-512 in place of SHA-512), which the launcher checks with
crypto_eddsa_check.
"""
import glob
import hashlib
import json
import os
import secrets
import sys

P = 2**255 - 19
L = 2**252 + 27742317777372353535851937790883648493
D = -121665 * pow(121666, P - 2, P) % P
I = pow(2, (P - 1) // 4, P)


def H(m):
    return hashlib.blake2b(m, digest_size=64).digest()


def xrecover(y):
    xx = (y * y - 1) * pow(D * y * y + 1, P - 2, P)
    x = pow(xx, (P + 3) // 8, P)
    if (x * x - xx) % P:
        x = x * I % P
    if x % 2:
        x = P - x
    return x


BY = 4 * pow(5, P - 2, P) % P
B = (xrecover(BY), BY, 1, xrecover(BY) * BY % P)


def add(p, q):  # extended coordinates
    a = (p[1] - p[0]) * (q[1] - q[0]) % P
    b = (p[1] + p[0]) * (q[1] + q[0]) % P
    c = 2 * p[3] * q[3] * D % P
    d = 2 * p[2] * q[2] % P
    e, f, g, h = b - a, d - c, d + c, b + a
    return (e * f % P, g * h % P, f * g % P, e * h % P)


def mul(s, p):
    q = (0, 1, 1, 0)
    while s:
        if s & 1:
            q = add(q, p)
        p = add(p, p)
        s >>= 1
    return q


def encode(p):
    zi = pow(p[2], P - 2, P)
    x, y = p[0] * zi % P, p[1] * zi % P
    return (y | ((x & 1) << 255)).to_bytes(32, "little")


def secret_scalar(seed):
    h = H(seed)
    a = bytearray(h[:32])
    a[0] &= 248
    a[31] &= 127
    a[31] |= 64
    return int.from_bytes(a, "little"), h[32:]


def public_key(seed):
    return encode(mul(secret_scalar(seed)[0], B))


def sign(seed, msg):
    a, prefix = secret_scalar(seed)
    pub = encode(mul(a, B))
    r = int.from_bytes(H(prefix + msg), "little") % L
    R = encode(mul(r, B))
    k = int.from_bytes(H(R + pub + msg), "little") % L
    return R + ((r + k * a) % L).to_bytes(32, "little")


def read_seed(path):
    seed = bytes.fromhex(open(path, encoding="ascii").read().strip())
    if len(seed) != 32:
        sys.exit("%s: not a signing key" % path)
    return seed


def file_entry(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            h.update(block)
    return {"name": os.path.basename(path), "size": os.path.getsize(path), "sha256": h.hexdigest()}


def one(folder, pattern):
    found = glob.glob(os.path.join(folder, pattern))
    return os.path.basename(found[0]) if len(found) == 1 else None


def main(argv):
    if len(argv) >= 2 and argv[0] == "keygen":
        if os.path.exists(argv[1]):
            sys.exit("%s exists: not overwritten" % argv[1])
        seed = secrets.token_bytes(32)
        fd = os.open(argv[1], os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
        os.write(fd, (seed.hex() + "\n").encode())
        os.close(fd)
        print(public_key(seed).hex())
    elif len(argv) >= 2 and argv[0] == "pub":
        print(public_key(read_seed(argv[1])).hex())
    elif len(argv) >= 3 and argv[0] == "sign":
        seed, folder = read_seed(argv[1]), argv[2]
        opts = dict(zip(argv[3::2], argv[4::2]))
        latest = {"version": opts.get("--version", ""), "notes": opts.get("--notes", "")}
        for key, flag, pattern in (("package", "--package", "*-package.zip"), ("launcher", "--launcher", "*Launcher.exe")):
            name = opts.get(flag) or one(folder, pattern)
            if name:
                latest[key] = file_entry(os.path.join(folder, name))
        text = json.dumps(latest, indent=2).encode()
        open(os.path.join(folder, "latest.json"), "wb").write(text)
        open(os.path.join(folder, "latest.json.sig"), "w", encoding="ascii").write(sign(seed, text).hex() + "\n")
        print(text.decode())
    elif len(argv) >= 3 and argv[0] == "check":
        pub, folder = bytes.fromhex(argv[1]), argv[2]
        text = open(os.path.join(folder, "latest.json"), "rb").read()
        sig = bytes.fromhex(open(os.path.join(folder, "latest.json.sig"), encoding="ascii").read().strip())
        R, s = sig[:32], int.from_bytes(sig[32:], "little")
        k = int.from_bytes(H(R + pub + text), "little") % L
        y = int.from_bytes(pub, "little")
        x = xrecover(y & ((1 << 255) - 1))
        if x & 1 != y >> 255:
            x = P - x
        A = (x, y & ((1 << 255) - 1), 1, x * (y & ((1 << 255) - 1)) % P)
        ok = encode(mul(s, B)) == encode(add(decode_point(R), mul(k, A)))
        print("signature", "OK" if ok else "BAD")
        for key in ("package", "launcher"):
            e = json.loads(text).get(key)
            if e:
                have = file_entry(os.path.join(folder, e["name"]))
                print(key, e["name"], "OK" if have == e else "DIFFERS")
    else:
        sys.exit(__doc__)


def decode_point(b):
    y = int.from_bytes(b, "little")
    sign_bit, y = y >> 255, y & ((1 << 255) - 1)
    x = xrecover(y)
    if x & 1 != sign_bit:
        x = P - x
    return (x, y, 1, x * y % P)


if __name__ == "__main__":
    main(sys.argv[1:])
