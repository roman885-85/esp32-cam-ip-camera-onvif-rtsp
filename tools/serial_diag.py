#!/usr/bin/env python3
"""Перевірка USB-адаптера і зв'язку з платою: tools/serial_diag.py [порт] [хвилин]

Раз на секунду надсилає рядок «PING n» і слухає порт. Виходить, коли:
  0 — повернувся власний рядок: адаптер справний (TXD з'єднано з RXD — петля);
  3 — плата щось друкує (показує що; «waiting for download» — режим завантажувача, можна шити);
  2 — минув час: тиша.
"""
import sys, time
import serial

PORT = sys.argv[1] if len(sys.argv) > 1 else '/dev/cu.usbserial-14410'
LIMIT = float(sys.argv[2]) * 60 if len(sys.argv) > 2 else 1800
start, n, buf, got_at = time.time(), 0, b'', 0
s = None
while time.time() - start < LIMIT:
    if s is None:
        try:
            s = serial.Serial()
            s.port, s.baudrate, s.timeout = PORT, 115200, 0.2
            s.dtr = s.rts = False
            s.open()
        except Exception:
            s = None
            time.sleep(1)
            continue
    try:
        n += 1
        ping = b'PING %d\r\n' % n
        s.write(ping)
        t = time.time()
        while time.time() - t < 1:
            d = s.read(4096)
            if d:
                buf += d
                got_at = got_at or time.time()
    except Exception:  # адаптер висмикнули
        s = None
        continue
    if b'PING' in buf and buf.count(b'PING') >= 2:
        print('ПЕТЛЯ: адаптер справний — власні рядки повертаються:', buf[-60:], flush=True)
        sys.exit(0)
    if got_at and time.time() - got_at > 3 and b'PING' not in buf:
        print('ПЛАТА ДРУКУЄ:', buf.decode('utf-8', 'replace').strip()[-1500:], flush=True)
        sys.exit(3)
    if got_at and time.time() - got_at > 6:
        print('ЗМІШАНЕ:', buf.decode('utf-8', 'replace').strip()[-1500:], flush=True)
        sys.exit(3)
print('ТИША: за %d хв нічого не прийшло' % (LIMIT // 60), flush=True)
sys.exit(2)
