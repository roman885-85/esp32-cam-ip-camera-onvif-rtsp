#!/usr/bin/env python3
"""Архів моста для роздачі з камери (/bridge.zip): програма, мастер установлення, README. Однаковий вміст — однаковий файл
(час у архіві сталий), тож прошивка без потреби не перезбирається.
Запуск: python3 tools/bridge_zip.py вихід.zip"""
import io, os, sys, zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
# ім'я, чи виконуваний, чи потрібні кінці рядків Windows
FILES = [('README.txt', 0, 1), ('install-windows.cmd', 0, 1), ('install.ps1', 0, 1), ('install-mac.command', 1, 0), ('install.sh', 1, 0),
         ('bridge.py', 0, 0), ('page.html', 0, 0), ('Dockerfile', 0, 0), ('docker-compose.yml', 0, 0)]


def build():
    out = io.BytesIO()
    with zipfile.ZipFile(out, 'w', zipfile.ZIP_DEFLATED, compresslevel=9) as z:
        for name, ex, crlf in FILES:
            d = open(os.path.join(ROOT, 'bridge', name), 'rb').read()
            if b'\r' in d:
                raise SystemExit('bridge/%s: кінці рядків мають бути LF' % name)
            if crlf:
                d = d.replace(b'\n', b'\r\n')
            if name.endswith('.txt') and not d.startswith(b'\xef\xbb\xbf'):
                d = b'\xef\xbb\xbf' + d  # «Блокнот» Windows
            i = zipfile.ZipInfo('ipcam-bridge/' + name, (2026, 1, 1, 0, 0, 0))
            i.compress_type, i.create_system = zipfile.ZIP_DEFLATED, 3
            i.external_attr = (0o100755 if ex else 0o100644) << 16
            z.writestr(i, d)
    return out.getvalue()


if __name__ == '__main__':
    d = build()
    open(sys.argv[1], 'wb').write(d)
    print('%s: %d байт' % (sys.argv[1], len(d)))
