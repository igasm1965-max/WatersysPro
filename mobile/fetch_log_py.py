import json, subprocess, sys, os, gzip

raw = subprocess.run(['cmd', '/c', 'eas build:view e5774fb5-68cd-4e08-9856-7fec8c335bbf --json 2>nul'],
                     capture_output=True, text=True, cwd=os.path.dirname(os.path.abspath(__file__))).stdout
data = json.loads(raw[raw.index('{'):])
url = data['logFiles'][0]

import urllib.request
req = urllib.request.Request(url, headers={'User-Agent': 'Mozilla/5.0', 'Accept-Encoding': 'identity'})
with urllib.request.urlopen(req) as r:
    print('Content-Encoding:', r.headers.get('Content-Encoding'))
    print('Content-Type:', r.headers.get('Content-Type'))
    body = r.read()
print('len', len(body), 'magic', body[:4].hex())
path = os.path.join(os.environ.get('TEMP', '.'), 'eas_build_68_body.bin')
open(path, 'wb').write(body)
if body[:2] == b'\x1f\x8b':
    body = gzip.decompress(body)
text = body.decode('utf-8', 'replace')
lines = text.splitlines()
print('lines:', len(lines))
sys.stdout.reconfigure(encoding='utf-8', errors='replace')
for ln in lines[-5:]:
    print(ln[:500])
