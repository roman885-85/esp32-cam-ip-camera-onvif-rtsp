#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Прошивка ESP32-CAM кабелем (USB-UART: плата ESP32-CAM-MB або перехідник CH340/CP2102) з перевіркою запуску.

    tools/flash.sh                 — прошивка (налаштування камери в NVS зберігаються)
    tools/flash.sh --full          — ще й завантажувач і таблиця розділів (перша прошивка «чистої» плати)
    tools/flash.sh --erase         — стерти ВСЮ флеш-пам'ять перед записом (налаштування буде втрачено!)
    tools/flash.sh --port /dev/cu.usbserial-110 --mac 24:0A:C4:12:34:56

Порядок: порт не зайнятий іншою програмою → MAC плати (і збіг з --mac, якщо задано) →
запис → код виходу esptool і «Hash of data verified» для КОЖНОЇ області → перезапуск і рядок запуску саме цієї версії з
порту, без падінь після нього. «Готово» друкується лише після всього цього.

Плата без ESP32-CAM-MB: GPIO0 на GND і перезапуск (RST) перед записом, після запису GPIO0 від'єднати й натиснути RST."""
import argparse, glob, os, re, subprocess, sys, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = os.path.join(ROOT, '.pio', 'build', 'esp32cam')
ESPTOOL = os.path.expanduser('~/.platformio/packages/tool-esptoolpy/esptool.py')
FATAL = [r'No bootable app', r'is not bootable', r'invalid segment length', r'invalid magic byte', r'Guru Meditation',
         r'abort\(\) was called', r'Backtrace:', r'Brownout detector', r'flash read err', r'Rebooting\.\.\.',
         r'Camera probe failed', r'камеру не знайдено']


def die(msg, code=1):
    print('✘ ' + msg)
    sys.exit(code)


def version():
    for line in open(os.path.join(ROOT, 'src', 'app.h'), encoding='utf-8'):
        m = re.match(r'#define FW_VERSION "([^"]+)"', line)
        if m:
            return m.group(1)
    die('не знайдено FW_VERSION у src/app.h')


def find_port():
    ports = sorted(set(glob.glob('/dev/cu.usbserial-*') + glob.glob('/dev/cu.wchusbserial*') +
                       glob.glob('/dev/cu.SLAB_USBtoUART*') + glob.glob('/dev/ttyUSB*')))
    if len(ports) == 1:
        return ports[0]
    if not ports:
        die('плату не видно: немає порту /dev/cu.usbserial-* (під\'єднайте ESP32-CAM-MB або перехідник)')
    die('кілька портів: %s — вкажіть --port' % ', '.join(ports))


def port_busy(port):
    try:
        out = subprocess.run(['lsof', port], capture_output=True, text=True).stdout.strip()
    except FileNotFoundError:
        return ''
    return out


def esptool(args, show=True):
    cmd = [sys.executable, ESPTOOL] + args
    p = subprocess.run(cmd, capture_output=True, text=True)
    out = p.stdout + p.stderr
    if show:
        print(out.rstrip())
    return p.returncode, out


def boot_check(port, want, sec):
    import serial
    s = serial.Serial()
    s.port, s.baudrate, s.timeout = port, 115200, 0.2
    s.dtr = False          # GPIO0 = 1 (звичайний запуск, не завантажувач)
    s.rts = False
    s.open()
    s.rts = True           # EN = 0 — перезапуск
    time.sleep(0.15)
    s.rts = False
    t0, buf, hit_at = time.time(), b'', None
    while time.time() - t0 < sec:
        c = s.read(4096)
        if c:
            buf += c
        text = buf.decode('utf-8', 'replace')
        if hit_at is None and re.search(want, text):
            hit_at = time.time()
        if hit_at and (time.time() - hit_at > 12 or re.search(r'у мережі: [0-9.]+|точку доступу .*увімкнено', text)):
            time.sleep(1.5)                    # ще трохи: чи не впала одразу після рядка запуску
            buf += s.read(65536)
            break
    s.close()
    text = buf.decode('utf-8', 'replace')
    lines = [l.rstrip('\r') for l in text.replace('\r\n', '\n').split('\n')]
    hit = next((i for i, l in enumerate(lines) if re.search(want, l)), -1)
    bad = [l for l in (lines[hit + 1:] if hit >= 0 else lines) if any(re.search(p, l) for p in FATAL)]
    return hit >= 0 and not bad, lines, hit, bad


def main():
    ap = argparse.ArgumentParser(description='Прошивка ESP32-CAM кабелем з перевіркою запуску')
    ap.add_argument('--port')
    ap.add_argument('--mac', help='очікувана MAC-адреса плати (захист від прошивки чужої плати)')
    ap.add_argument('--full', action='store_true', help='ще й завантажувач і таблиця розділів')
    ap.add_argument('--erase', action='store_true', help='стерти всю флеш-пам\'ять (налаштування буде втрачено)')
    ap.add_argument('--baud', default='460800')
    ap.add_argument('--no-check', action='store_true', help='не чекати рядка запуску (лише якщо порт недоступний)')
    ap.add_argument('--boot-wait', type=int, default=25,
                    help='скільки секунд чекати рядка запуску (адаптер без автоскидання: час зняти IO0 з GND і натиснути RST)')
    a = ap.parse_args()

    ver = version()
    files = {'0x20000': 'firmware.bin', '0xf000': 'ota_data_initial.bin'}
    if a.full or a.erase:
        files.update({'0x1000': 'bootloader.bin', '0x8000': 'partitions.bin'})
    for f in files.values():
        if not os.path.isfile(os.path.join(BUILD, f)):
            die('немає %s — спершу tools/build.sh' % f)
    fw = os.path.join(BUILD, 'firmware.bin')
    if os.path.getsize(fw) > 0x1E0000:
        die('прошивка %d байт більша за розділ ota_0 (1 966 080)' % os.path.getsize(fw))

    port = a.port or find_port()
    busy = port_busy(port)
    if busy:
        die('порт %s зайнятий іншою програмою (закрийте монітор порту / інший сеанс):\n%s' % (port, busy))
    print('Порт %s, прошивка %s %s (%d байт)' % (port, 'esp32cam-ipcam', ver, os.path.getsize(fw)))

    # 115200 і без скидання після: на адаптері без автоскидання (PL2303) заглушка esptool лишається працювати, і якщо
    # тут змінити швидкість, наступний виклик на 115200 її не знайде («No serial data received»)
    rc, out = esptool(['--chip', 'esp32', '--port', port, '--baud', '115200', '--after', 'no_reset', 'read_mac'],
                      show=False)
    m = re.search(r'MAC: ([0-9a-f:]{17})', out)
    if rc != 0 or not m:
        print(out.rstrip())
        die('плата не відповідає. На ESP32-CAM без MB-плати: GPIO0 на GND, натисніть RST і повторіть.')
    mac = m.group(1).upper()
    chip = re.search(r'Chip is ([^\n]+)', out)
    print('Плата: %s, MAC %s' % (chip.group(1).strip() if chip else '?', mac))
    if a.mac and a.mac.upper() != mac:
        die('MAC %s не збігається з очікуваною %s — це інша плата, нічого не записано' % (mac, a.mac.upper()))

    args = ['--chip', 'esp32', '--port', port, '--baud', a.baud, '--before', 'default_reset', '--after', 'hard_reset',
            'write_flash', '-z', '--flash_mode', 'dio', '--flash_freq', '80m', '--flash_size', '4MB']
    if a.erase:  # стирання в тому ж виклику: окремий виклик не знайшов би заглушку після зміни швидкості
        print('Стираю всю флеш-пам\'ять і записую…')
        args.append('--erase-all')
    for addr in sorted(files, key=lambda x: int(x, 16)):
        args += [addr, os.path.join(BUILD, files[addr])]
    rc, out = esptool(args)
    verified = len(re.findall(r'Hash of data verified', out))
    if rc != 0:
        die('esptool завершився з кодом %d — запис НЕ вдався, плата може не запуститися. Повторіть прошивку.' % rc)
    if verified != len(files):
        die('перевірено %d з %d областей («Hash of data verified») — запис ненадійний, повторіть.' % (verified, len(files)))
    print('✔ записано й звірено: %d з %d областей' % (verified, len(files)))

    if a.no_check:
        print('Рядок запуску не перевірено (--no-check). Відкрийте монітор порту й переконайтеся самі.')
        return
    want = r'esp32cam-ipcam %s, запуск' % re.escape(ver)
    if a.boot_wait > 25:
        print('Чекаю запуску до %d с: якщо IO0 з\'єднано з GND — від\'єднайте й натисніть RST (або перепідключіть живлення).'
              % a.boot_wait, flush=True)
    try:
        ok, lines, hit, bad = boot_check(port, want, a.boot_wait)
    except Exception as e:
        die('не вдалося прочитати порт після прошивки: %s' % e, 2)
    shown = [l for l in lines if re.search(r' (I|W|E) |rst:|ipcam|у мережі|точк|сенсор|мікрофон|Guru|Backtrace', l)]
    print('\n'.join('  │ ' + l for l in shown[-25:]))
    if not ok:
        if hit < 0:
            die('рядка запуску «%s» немає за %d с — плата не запустилась як слід (вище — що вона друкувала)' % (want, a.boot_wait))
        die('після рядка запуску плата впала:\n  ' + '\n  '.join(bad))
    ip = re.findall(r'у мережі: ([0-9.]+)', '\n'.join(lines))
    print('✔ готово: запущено %s%s' % (ver, (', адреса http://%s/' % ip[-1]) if ip else
                                       ' (у мережу ще не увійшла — точка доступу IPCam-…, http://192.168.4.1/)'))


if __name__ == '__main__':
    main()
