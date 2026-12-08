import json, subprocess, sys, os, gzip, io

build_id = sys.argv[1] if len(sys.argv) > 1 else 'a884e8a6-0678-4077-a0fa-bb4298c897e5'
sys.stdout = io.TextIOWrapper(sys.stdout.buffer, encoding='utf-8', errors='replace')

raw = subprocess.run(['cmd', '/c', 'eas build:view %s --json 2>nul' % build_id],
                     capture_output=True, text=True, cwd=os.path.dirname(os.path.abspath(__file__))).stdout
data = json.loads(raw[raw.index('{'):])
url = data['logFiles'][0]

import urllib.request, brotli
req = urllib.request.Request(url, headers={'User-Agent': 'Mozilla/5.0'})
with urllib.request.urlopen(req) as r:
    body = r.read()
if body[:2] == b'\x1f\x8b':
    body = gzip.decompress(body)
try:
    body = brotli.decompress(body)
except Exception:
    pass
text = body.decode('utf-8', 'replace')
lines = text.splitlines()
out_path = 'eas_build_%s_full.txt' % data['appBuildVersion']
open(out_path, 'w', encoding='utf-8').write(text)
print('saved', out_path, 'lines:', len(lines))
for ln in lines:
    try:
        o = json.loads(ln)
    except Exception:
        continue
    m = o.get('msg', '')
    lvl = o.get('level')
    if lvl == 50 or '@GOOGLE_SERVICES_JSON' in m or 'google-services' in m or (o.get('phase') == 'READ_APP_CONFIG' and m.startswith('{')):
        if o.get('phase') == 'READ_APP_CONFIG':
            i = m.find('googleServicesFile')
            if i >= 0:
                print('[CONFIG]', m[max(0, i-60):i+80])
            continue
        print('[%s/%s]' % (o.get('phase'), o.get('source', 'worker')), m[:300])
