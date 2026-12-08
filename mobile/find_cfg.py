import json, io, sys
sys.stdout = io.TextIOWrapper(sys.stdout.buffer, encoding='utf-8', errors='replace')

for ln in open('eas_build_68_full.txt', encoding='utf-8'):
    try:
        o = json.loads(ln)
    except Exception:
        continue
    if o.get('phase') == 'READ_APP_CONFIG' and o.get('msg', '').startswith('{'):
        msg = o['msg']
        i = msg.find('googleServicesFile')
        print('FOUND at', i)
        print(msg[max(0, i-100):i+200])
        break
else:
    print('READ_APP_CONFIG dump not found')
    for ln in open('eas_build_68_full.txt', encoding='utf-8'):
        if 'googleServicesFile' in ln:
            o = json.loads(ln)
            print(o.get('phase'), '|', o.get('msg', '')[:200])
