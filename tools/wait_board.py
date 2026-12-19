#!/usr/bin/env python3
"""Чекає, поки ESP32-CAM з'явиться на USB в режимі завантажувача: tools/wait_board.py [порт] [хвилин]

Адаптер без автоскидання (PL2303 тощо): плата живиться від нього ж і друкує «waiting for download» ще до того, як Mac
відкриє порт, тому, крім прослуховування, раз на ~12 с пробує одну спробу з'єднання esptool (--before no_reset — DTR/RTS
не смикає; якщо плата працює звичайну програму, лише кілька байтів синхронізації в її консоль).
Виходить, коли:
  0 — плата в режимі завантажувача відповіла (друкує чип і MAC) — можна шити;
  3 — плата друкує, але це не завантажувач (IO0 не на GND) — показує, що саме;
  4 — з'явився ІНШИЙ новий USB-порт (наприклад, підставка ESP32-CAM-MB з CH340);
  2 — минув час очікування.
"""
import glob, os, re, subprocess, sys, time
import serial

PORT = sys.argv[1] if len(sys.argv) > 1 else '/dev/cu.usbserial-14410'
LIMIT = float(sys.argv[2]) * 60 if len(sys.argv) > 2 else 3600
ESPTOOL = os.path.expanduser('~/.platformio/packages/tool-esptoolpy/esptool.py')


def ports():
    return set(glob.glob('/dev/cu.usbserial-*') + glob.glob('/dev/cu.wchusbserial*') + glob.glob('/dev/cu.SLAB*'))


def probe():
    p = subprocess.run([sys.executable, ESPTOOL, '--chip', 'esp32', '--port', PORT, '--baud', '115200',
                        '--before', 'no_reset', '--after', 'no_reset', '--connect-attempts', '1', 'read_mac'],
                       capture_output=True, text=True)
    out = p.stdout + p.stderr
    m = re.search(r'MAC: ([0-9a-f:]{17})', out)
    chip = re.search(r'Chip is ([^\n]+)', out)
    return (chip.group(1).strip() if chip else '?', m.group(1).upper()) if p.returncode == 0 and m else None


start, others, buf = time.time(), ports() - {PORT}, b''
while time.time() - start < LIMIT:
    new = ports() - others - {PORT}
    if new:
        print('НОВИЙ ПОРТ:', ' '.join(sorted(new)), flush=True)
        sys.exit(4)
    if PORT not in ports():
        time.sleep(1)
        continue
    try:  # слухаємо ~10 с
        s = serial.Serial()
        s.port, s.baudrate, s.timeout = PORT, 115200, 0.3
        s.dtr = s.rts = False
        s.open()
        t0, got_at = time.time(), 0
        while time.time() - t0 < 10:
            d = s.read(4096)
            if d:
                buf += d
                got_at = got_at or time.time()
            if b'waiting for download' in buf:
                break
            if got_at and time.time() - got_at > 4:
                break
        s.close()
    except Exception:
        time.sleep(1)
        continue
    text = buf.decode('utf-8', 'replace')
    if buf and b'waiting for download' not in buf and len(text.strip()) > 20:
        print('ДРУКУЄ, АЛЕ НЕ ЗАВАНТАЖУВАЧ:', text.strip()[-1200:], flush=True)
        sys.exit(3)
    buf = b''
    r = probe()
    if r:
        print('ЗАВАНТАЖУВАЧ: %s, MAC %s' % r, flush=True)
        sys.exit(0)
print('ЧАС ВИЙШОВ: плата мовчить', flush=True)
sys.exit(2)
