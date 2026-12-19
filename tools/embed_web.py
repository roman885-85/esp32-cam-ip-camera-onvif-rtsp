#!/usr/bin/env python3
"""Стискає файли веб-меню (web/) у gzip і вбудовує в прошивку як src/web_assets.c.
Файл перезаписується лише коли вміст змінився (щоб не перезбирати зайве)."""
import gzip, os, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import bridge_zip

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
WEB = os.path.join(ROOT, 'web')
OUT = os.path.join(ROOT, 'src', 'web_assets.c')
TYPES = {'.html': 'text/html; charset=utf-8', '.js': 'text/javascript; charset=utf-8',
         '.css': 'text/css; charset=utf-8', '.svg': 'image/svg+xml', '.png': 'image/png', '.ico': 'image/x-icon', '.zip': 'application/zip'}


def main():
    files = [f for f in sorted(os.listdir(WEB)) if os.path.splitext(f)[1] in TYPES] + ['bridge.zip']  # архів моста — з теки bridge/
    out = ['// Породжено tools/embed_web.py з тек web/ — не редагувати вручну.', '#include "web.h"', '']
    table, total_raw, total_gz = [], 0, 0
    for i, name in enumerate(files):
        packed = name == 'bridge.zip'  # вже стиснений — віддається як є
        raw = bridge_zip.build() if packed else open(os.path.join(WEB, name), 'rb').read()
        gz = raw if packed else gzip.compress(raw, 9, mtime=0)
        total_raw += len(raw)
        total_gz += len(gz)
        rows = [', '.join('0x%02x' % b for b in gz[j:j + 20]) for j in range(0, len(gz), 20)]
        out.append('static const uint8_t A%d[%d] = {\n    %s};' % (i, len(gz), ',\n    '.join(rows)))
        table.append('    {"/%s", "%s", A%d, %d, %s},' % (name, TYPES[os.path.splitext(name)[1]], i, len(gz), 'false' if packed else 'true'))
    out.append('')
    out.append('const web_asset_t WEB_ASSETS[] = {')
    out += table
    out.append('};')
    out.append('const int WEB_ASSET_COUNT = %d;' % len(files))
    text = '\n'.join(out) + '\n'
    old = open(OUT).read() if os.path.exists(OUT) else ''
    if old != text:
        open(OUT, 'w').write(text)
        print('web_assets.c: %d файли, %d → %d байт (gzip)' % (len(files), total_raw, total_gz))
    return 0


if __name__ == '__main__':
    sys.exit(main())
