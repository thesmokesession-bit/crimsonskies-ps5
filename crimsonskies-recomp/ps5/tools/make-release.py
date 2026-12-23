#!/usr/bin/env python3
"""Build and sign a Crimson Skies PS5 release.

  CS_UPDATE_KEY=/path/to/crimsonskies-update.key \\
      python3 ps5/tools/make-release.py <PPSA53021 folder> <output folder>

Writes CrimsonSkies-PS5-<version>.zip (the PPSA53021/ folder at its root),
<zip>.ed25519 (Ed25519 signature over the ZIP's SHA-256, what the in-game
updater checks) and <zip>.sha256, then verifies the signature with
ps5/update-key.pub. The version is CS_VERSION in ps5/ps5_update.h.
The ZIP never takes dump/, ROM/ or HD Textures/ contents (README.txt only),
saves, logs, env.txt or a game file. The private key stays off GitHub.
"""
import hashlib, os, re, subprocess, sys, tempfile, zipfile

here = os.path.dirname(os.path.abspath(__file__))
ps5 = os.path.dirname(here)
title, out = sys.argv[1], sys.argv[2]
key = os.environ.get('CS_UPDATE_KEY') or sys.exit('set CS_UPDATE_KEY to the private update key')
version = re.search(r'#define CS_VERSION "([^"]+)"', open(os.path.join(ps5, 'ps5_update.h')).read()).group(1)
skip = re.compile(r'^(dump|dump\.part|save|saves)(/|$)|^(ROM|HD Textures)/(?!README\.txt$)|'
                  r'^(dirs\.txt|env\.txt|startup\.cmd|settings\.ini)$|\.(log|ini|iso|xiso|xbe|bak)$|(^|/)\.')
os.makedirs(out, exist_ok=True)
zpath = os.path.join(out, f'CrimsonSkies-PS5-{version}.zip')
names = []
with zipfile.ZipFile(zpath, 'w', zipfile.ZIP_DEFLATED) as z:
    for root, dirs, files in os.walk(title):
        dirs.sort()
        for f in sorted(files):
            rel = os.path.relpath(os.path.join(root, f), title).replace(os.sep, '/')
            if skip.search(rel):
                continue
            z.write(os.path.join(root, f), 'PPSA53021/' + rel)
            names.append(rel)
for need in ('eboot.bin', 'sce_sys/param.json', 'sce_module/libc.prx', 'cacert.pem'):
    if need not in names:
        os.remove(zpath); sys.exit(f'refusing: {need} missing from {title}')
digest = hashlib.sha256(open(zpath, 'rb').read()).digest()
with tempfile.NamedTemporaryFile() as d:
    d.write(digest); d.flush()
    subprocess.run(['openssl', 'pkeyutl', '-sign', '-inkey', key, '-rawin', '-in', d.name,
                    '-out', zpath + '.ed25519'], check=True)
    subprocess.run(['openssl', 'pkeyutl', '-verify', '-pubin', '-inkey', os.path.join(ps5, 'update-key.pub'),
                    '-rawin', '-in', d.name, '-sigfile', zpath + '.ed25519'], check=True, stdout=subprocess.DEVNULL)
open(zpath + '.sha256', 'w').write(f'{digest.hex()}  {os.path.basename(zpath)}\n')
print(f'{zpath}: {len(names)} files, sha256 {digest.hex()}, signature verified')
