#!/usr/bin/env python3
"""Журнал з USB-порту плати у файл з часом Mac: tools/serial_log.py <порт> <файл> [хвилин] [--probe]
Лише слухає (DTR/RTS не смикає). Поки працює — порт зайнятий: перед прошивкою зупинити.
Порт може бути шаблоном у лапках ('/dev/cu.usbserial*') — адаптер знайдеться в будь-якому гнізді.
Адаптер висмикнули — чекає і відкриває порт знову (запуск плати від живлення видно з перших секунд).
--probe: якщо після появи порту плата мовчить 10 с — один раз питає «чи не в режимі завантажувача» (SYNC esptool)."""
import glob, sys, time
import serial
a = [x for x in sys.argv[1:] if not x.startswith('--')]
port, path, probe = a[0], a[1], '--probe' in sys.argv
limit = float(a[2]) * 60 if len(a) > 2 else 7200
SYNC = b'\xc0\x00\x08\x24\x00\x00\x00\x00\x00\x07\x07\x12\x20' + b'\x55' * 32 + b'\xc0'
t0 = time.time()
with open(path, 'a', encoding='utf-8') as f:
    def w(s):
        f.write('%s.%03d  %s\n' % (time.strftime('%H:%M:%S'), int(time.time() * 1000) % 1000, s))
        f.flush()
    s, part, opened, got, asked, first = None, b'', 0, 0, False, True
    while time.time() - t0 < limit:
        if s is None:
            try:
                s = serial.Serial(); s.port, s.baudrate, s.timeout = sorted(glob.glob(port))[0], 115200, 0.2; s.dtr = s.rts = False; s.open()
                w('--- порт відкрито: ' + s.port); opened, got, asked, part = time.time(), 0, first, b''
                first = False
            except Exception:
                s = None; time.sleep(0.1); continue
        try:
            d = s.read(4096)
            if probe and not got and not asked and time.time() - opened > 10:
                asked = True; w('--- плата мовчить 10 с: питаю, чи це завантажувач'); s.write(SYNC)
                time.sleep(0.3); r = s.read(256); w('--- відповідь: %s' % (r.hex(' ') or 'немає')); continue
        except Exception as e:
            w('--- порт зник (%s)' % type(e).__name__); s = None; time.sleep(0.1); continue
        got += len(d); part += d
        while b'\n' in part:
            line, part = part.split(b'\n', 1)
            w(line.decode('utf-8', 'replace').rstrip('\r'))
