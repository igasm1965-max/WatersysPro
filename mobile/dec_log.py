import zlib, os, glob, sys

candidates = [
    os.path.join(os.environ.get('TEMP', ''), 'eas_build_68.bin'),
    'eas_build_68.log',
    'eas_build_68.bin',
]
data = None
for c in candidates:
    if os.path.exists(c):
        data = open(c, 'rb').read()
        print('using', c, 'size', len(data))
        break
if data is None:
    print('no file found'); sys.exit(1)

print('magic', data[:4].hex())
out = None
for name, wbits in [('gzip', 47), ('deflate', 15), ('raw', -15)]:
    try:
        out = zlib.decompress(data, wbits)
        print(name, 'OK', len(out))
        break
    except Exception as e:
        print(name, 'fail', e)
if out:
    open('eas_build_68_dec.txt', 'wb').write(out)
    lines = out.decode('utf-8', 'replace').splitlines()
    print('total lines', len(lines))
    for ln in lines[-6:]:
        print(ln[:400])
