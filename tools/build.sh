#!/bin/sh
# Збірка прошивки: ESP-IDF через PlatformIO; веб-меню (web/) пакується в src/web_assets.c перед збіркою (tools/pio_embed.py).
# Результат: .pio/build/esp32cam/firmware.bin і копія dist/esp32cam-ipcam-<версія>.bin (для оновлення через веб-меню).
set -e
cd "$(dirname "$0")/.."
PIO="$HOME/.platformio/penv/bin/pio"
[ -x "$PIO" ] || PIO=pio
"$PIO" run
VER=$(sed -n 's/^#define FW_VERSION "\(.*\)"/\1/p' src/app.h)
mkdir -p dist
cp .pio/build/esp32cam/firmware.bin "dist/esp32cam-ipcam-$VER.bin"
SIZE=$(wc -c < "dist/esp32cam-ipcam-$VER.bin" | tr -d ' ')
echo "Готово: dist/esp32cam-ipcam-$VER.bin, $SIZE байт з 1966080 ($((SIZE * 100 / 1966080))% розділу)"
