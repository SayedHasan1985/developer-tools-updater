#!/usr/bin/env python3
"""Adds built .exe files to release/ and signs a new release/manifest.txt.

  python3 tools/publish.py KEY.pem [PowerProfileTray.exe ...]

  python3 tools/publish.py KEY.pem --withdraw power-profile-tray

Withdrawing takes a tool off the list: PCs that have it keep it, others don't get it for now.
Commit and push release/ afterwards. PCs pick it up within an hour. Needs: pip install cryptography.

manifest.txt:
  signature <r||s, hex>           ECDSA P-256 / SHA-256 over every byte after this line
  developer-tools-manifest 1
  serial <n>                      goes up by one each time; PCs refuse a lower one
  tool <id> <version> <size> <sha256>
"""
import hashlib, os, re, sys
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec
from cryptography.hazmat.primitives.asymmetric.utils import decode_dss_signature, encode_dss_signature

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
TOOLS = {"AccountSwitcher.exe": "account-switcher", "PowerProfileTray.exe": "power-profile-tray",
         "NotificationPipe.exe": "notification-pipe", 
         "WindowsMessagesPipe.exe": "windows-messages-pipe", "DevToolsUpdater.exe": "updater"}

def version(data):
    key = "FileVersion\0".encode("utf-16-le")
    m = re.compile(re.escape(key) + rb"(?:\0\0)*((?:[0-9.]\0)+)").search(data)
    if not m: sys.exit("no FileVersion in the .exe")
    return m.group(1).decode("utf-16-le")

def public_xy(key):
    n = key.public_key().public_numbers()
    return n.x.to_bytes(32, "big") + n.y.to_bytes(32, "big")

def main(key_path, exes, out):
    key = serialization.load_pem_private_key(open(key_path, "rb").read(), None)
    os.makedirs(out, exist_ok=True)
    path = os.path.join(out, "manifest.txt")
    serial, old = 0, {}
    if os.path.exists(path):
        head, body = open(path, "rb").read().split(b"\n", 1)
        raw = bytes.fromhex(head.decode().split()[1])
        key.public_key().verify(encode_dss_signature(int.from_bytes(raw[:32], "big"), int.from_bytes(raw[32:], "big")),
                                body, ec.ECDSA(hashes.SHA256()))
        for line in body.decode().splitlines():
            f = line.split()
            if f[0] == "serial": serial = int(f[1])
            if f[0] == "tool": old[f[1]] = f[2:]
    if exes[:1] == ["--withdraw"]:
        for i in exes[1:]:
            del old[i]
            os.remove(os.path.join(out, next(f for f, t in TOOLS.items() if t == i)))
        exes = []
    for exe in exes:
        name = os.path.basename(exe)
        if name not in TOOLS: sys.exit(f"unknown tool: {name}")
        data = open(exe, "rb").read()
        new = [version(data), str(len(data)), hashlib.sha256(data).hexdigest()]
        was = old.get(TOOLS[name])
        if was and was[0] == new[0] and was != new: sys.exit(f"{name} changed but is still version {new[0]}; raise the version")
        old[TOOLS[name]] = new
        with open(os.path.join(out, name), "wb") as f: f.write(data)
    body = f"developer-tools-manifest 1\nserial {serial + 1}\n"
    body += "".join(f"tool {i} {' '.join(v)}\n" for i, v in sorted(old.items()))
    r, s = decode_dss_signature(key.sign(body.encode(), ec.ECDSA(hashes.SHA256())))
    sig = (r.to_bytes(32, "big") + s.to_bytes(32, "big")).hex()
    with open(path, "wb") as f: f.write(f"signature {sig}\n{body}".encode())
    print(body, end="")

if __name__ == "__main__":
    if len(sys.argv) < 2: sys.exit(__doc__)
    main(sys.argv[1], sys.argv[2:], os.environ.get("RELEASE_DIR", os.path.join(ROOT, "release")))
