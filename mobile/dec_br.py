import os, sys, brotli

d = open(os.path.join(os.environ['TEMP'], 'eas_build_68_body.bin'), 'rb').read()
t = brotli.decompress(d).decode('utf-8', 'replace')
lines = t.splitlines()
with open('eas_build_68_full.txt', 'w', encoding='utf-8') as f:
    f.write(t)
out = []
out.append('lines: %d' % len(lines))
out += lines[-8:]
with open('eas_log_tail.txt', 'w', encoding='utf-8') as f:
    f.write('\n'.join(out))
print('written eas_log_tail.txt')
