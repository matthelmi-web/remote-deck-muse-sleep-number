"""Verify the release in the current checkout. No connection to a board is needed."""
import hashlib
import json
from pathlib import Path
import subprocess
import sys

root = Path(__file__).resolve().parent
meta = json.loads((root / 'firmware.json').read_text(encoding='utf-8'))
for line in (root / 'SHA256SUMS').read_text(encoding='utf-8').splitlines():
    digest, filename = line.split('  ', 1)
    path = root / filename
    if path.parent != root or hashlib.sha256(path.read_bytes()).hexdigest() != digest:
        raise SystemExit(f'Checksum mismatch for {filename}')
    print('SHA-256 OK', filename, flush=True)
for image, (name, slot, offset) in zip(meta['images'], (
        ('muse-gadget', 'ota_0', 0x20000), ('ag-codex-remote', 'ota_1', 0x420000)), strict=True):
    path = root / image['file']
    b = path.read_bytes()
    if not (b[0] == 0xe9 and int.from_bytes(b[12:14], 'little') == 9 and
            len(b) == image['bytes'] <= 4194304 and image['slot'] == slot and
            int(image['offset'], 0) == offset and
            b[48:80].rstrip(b'\0').decode() == image['version'] and
            b[80:112].rstrip(b'\0').decode() == name and
            hashlib.sha256(b).hexdigest() == image['sha256']):
        raise SystemExit(f'Bad image or layout for {path.name}')
    subprocess.run([sys.executable, '-m', 'espsecure', 'verify-signature', '--version', '2',
                    '--keyfile', str(root / 'dev-public.pem'), str(path)], check=True)
    print('Verified', image['version'], slot, hex(offset))
