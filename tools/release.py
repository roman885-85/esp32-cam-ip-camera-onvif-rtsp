#!/usr/bin/env python3
"""Випуск на GitHub: файли для оновлення камер і мостів + latest.json, який вони читають.
  tools/build.sh && tools/mk_pdf.sh     зібрати прошивку й посібник (PDF)
  python3 tools/release.py              підготувати dist/release/v<версія>/
  python3 tools/release.py --publish    ще й викласти випуск (потрібен gh із доступом до проєкту)
Версії — з src/app.h (FW_VERSION) і bridge/bridge.py (VERSION), опис — розділ цієї версії в CHANGELOG.md."""
import datetime, hashlib, json, os, re, shutil, subprocess, sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tools'))
import bridge_zip

rd = lambda p: open(os.path.join(ROOT, p), encoding='utf-8').read()
ver = re.search(r'^#define FW_VERSION "([\d.]+)"', rd('src/app.h'), re.M).group(1)
bver = re.search(r"^VERSION = '([\d.]+)'", rd('bridge/bridge.py'), re.M).group(1)
repo = re.search(r'UPDATE_REPO "([^"]+)"', rd('src/update.h')).group(1)
m = re.search(r'^## %s\b[^\n]*\n(.*?)(?=^## |\Z)' % re.escape(ver), rd('CHANGELOG.md'), re.M | re.S)
if not m:
    sys.exit('У CHANGELOG.md немає розділу %s' % ver)
text = m.group(1).strip()
# коротко для меню камери: пункти списку без розмітки, до 590 байтів (поле notes у src/update.c — 600)
notes = ''
for p in re.findall(r'^- (.*?)(?=^- |\Z)', text, re.M | re.S):
    p = '— ' + re.sub(r'\s+', ' ', re.sub(r'[*`]', '', p)).strip()
    if len((notes + '\n' + p).encode()) > 590:
        break
    notes = (notes + '\n' + p).strip()

out = os.path.join(ROOT, 'dist/release/v' + ver)
shutil.rmtree(out, ignore_errors=True)
os.makedirs(out)
B = os.path.join(ROOT, '.pio/build/esp32cam')
fw = open(os.path.join(B, 'firmware.bin'), 'rb').read()
if fw[0] != 0xE9 or fw[48:80].rstrip(b'\0').decode() != ver:  # esp_app_desc_t.version
    sys.exit('firmware.bin — не версія %s: спершу tools/build.sh' % ver)
for bad in (b'/Users/', b'/home/'):
    if bad in fw:
        sys.exit('у прошивці є шлях %s… — зібрано з налагоджувальними шляхами' % bad.decode())
A = lambda n: os.path.join(out, n)
app, full, bz = 'esp32cam-ipcam-%s.bin' % ver, 'esp32cam-ipcam-%s-full.bin' % ver, 'ipcam-bridge-%s.zip' % bver
open(A(app), 'wb').write(fw)
open(A(bz), 'wb').write(bridge_zip.build())
py = os.path.expanduser('~/.platformio/penv/bin/python')
tool = os.path.expanduser('~/.platformio/packages/tool-esptoolpy/esptool.py')
subprocess.run([py, tool, '--chip', 'esp32', 'merge_bin', '-o', A(full), '--flash_mode', 'dio', '--flash_freq', '80m', '--flash_size', '4MB',
                '0x1000', os.path.join(B, 'bootloader.bin'), '0x8000', os.path.join(B, 'partitions.bin'), '0xf000', os.path.join(B, 'ota_data_initial.bin'),
                '0x20000', os.path.join(B, 'firmware.bin')], check=True, stdout=subprocess.DEVNULL)
pdf = os.path.join(ROOT, 'docs/ПОСІБНИК.pdf')
if os.path.isfile(pdf):
    shutil.copy(pdf, A('manual-uk.pdf'))
desc = lambda n: {'file': n, 'size': os.path.getsize(A(n)), 'sha256': hashlib.sha256(open(A(n), 'rb').read()).hexdigest()}
json.dump({'schema': 1, 'version': ver, 'date': datetime.date.today().isoformat(), 'notes': notes, 'firmware': desc(app), 'bridge': dict(version=bver, **desc(bz))},
          open(A('latest.json'), 'w', encoding='utf-8'), ensure_ascii=False, indent=1)
names = sorted(os.listdir(out))
open(A('SHA256SUMS.txt'), 'w').write(''.join('%s  %s\n' % (hashlib.sha256(open(A(n), 'rb').read()).hexdigest(), n) for n in names))
page = '''%s

| Файл | Для чого |
|---|---|
| `%s` | **перший запис кабелем**, адреса `0x0` |
| `%s` | оновлення камери з файлу (з GitHub камера бере його сама) |
| `%s` | міст для Synology, Linux, Mac, Windows |
| `manual-uk.pdf` | посібник |
| `latest.json`, `SHA256SUMS.txt` | опис випуску для автоматичних оновлень і контрольні суми |

**English:** flash `%s` at `0x0` for a first install; `%s` is the update file. See [README.en.md](https://github.com/%s/blob/main/README.en.md).
''' % (text, full, app, bz, full, app, repo)
open(os.path.join(ROOT, 'dist/release/v%s.md' % ver), 'w', encoding='utf-8').write(page)
for n in sorted(os.listdir(out)):
    print('%9d  %s' % (os.path.getsize(A(n)), n))
print('Опис для меню камери (%d байтів):\n%s' % (len(notes.encode()), notes))
if '--publish' in sys.argv:
    gh = lambda *a: subprocess.run(['gh'] + list(a) + ['-R', repo], check=True)
    # спершу чернетка з усіма файлами, потім відкрити: камери не побачать випуск, у якому ще бракує файлів
    gh('release', 'create', 'v' + ver, *[A(n) for n in sorted(os.listdir(out))], '--draft', '--title', 'Прошивка %s, міст %s' % (ver, bver),
       '--notes-file', os.path.join(ROOT, 'dist/release/v%s.md' % ver), '--target', 'main')
    gh('release', 'edit', 'v' + ver, '--draft=false', '--latest')
    print('Викладено: https://github.com/%s/releases/tag/v%s' % (repo, ver))
