#!/usr/bin/env python3
"""Pulls the PNG a koibl kvg run printed in hex (between PNG-BEGIN and
PNG-END) out of its console log. Usage: png-from-log.py LOG OUT.png [N]
(N: the Nth image in the log, from 0)."""
import sys
log, out = sys.argv[1], sys.argv[2]
want = int(sys.argv[3]) if len(sys.argv) > 3 else 0
images, cur = [], None
for line in open(log, errors='replace'):
    s = line.strip()
    if s.endswith('PNG-BEGIN'): cur = []
    elif s.endswith('PNG-END') and cur is not None: images.append(''.join(cur)); cur = None
    elif cur is not None: cur.append(s)
if len(images) <= want: sys.exit('png-from-log: no image %d in %s' % (want, log))
open(out, 'wb').write(bytes.fromhex(images[want]))
