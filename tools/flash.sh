#!/bin/sh
# Прошивка кабелем з перевіркою запуску: tools/flash.sh [--full] [--erase] [--port …] [--mac …]  (подробиці — tools/flash.py)
D="$(dirname "$0")"
PY="$HOME/.platformio/penv/bin/python"        # Python PlatformIO — у ньому вже є pyserial і esptool
[ -x "$PY" ] || PY=python3
exec "$PY" "$D/flash.py" "$@"
