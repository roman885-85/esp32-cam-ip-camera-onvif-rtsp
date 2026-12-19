#!/usr/bin/env python3
"""Перекодувати тестові кадри як у сенсорів OV (Y 2×1, Cb/Cr 1×1 = 4:2:2, стандартні таблиці Хаффмана).
VGA — 4:2:0 (тип RTP 1), SVGA — з маркерами перезапуску (тип 64), решта — 4:2:2 (тип 0)."""
import glob, os
from PIL import Image
for p in sorted(glob.glob(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'media', '*.jpg'))):
    name = os.path.basename(p)
    d = open(p, 'rb').read()
    i = d.find(b'\xff\xc0')
    if i > 0 and d[i + 14] == 0x11:  # уже перекодовано (Cb 1×1)
        continue
    im = Image.open(p).convert('RGB')
    kw = dict(quality=85, optimize=False, progressive=False, subsampling=1)
    if name.startswith('640x480'):
        kw['subsampling'] = 2
    if name.startswith('800x600'):
        kw['restart_marker_rows'] = 1
    im.save(p, 'JPEG', **kw)
print('готово')
