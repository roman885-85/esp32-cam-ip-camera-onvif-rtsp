#!/bin/sh
# Оновлення прошивки по мережі (як кнопка «Оновити» у веб-меню): tools/ota.sh <адреса камери> [файл.bin]
# Пароль адміністратора — зі змінної IPCAM_PASS або запитується. Користувач — IPCAM_USER (типово admin).
# Нова прошивка підтверджує себе через 60 с роботи; якщо вона впаде раніше — камера сама повернеться до попередньої.
set -e
HOST="$1"; BIN="${2:-$(dirname "$0")/../.pio/build/esp32cam/firmware.bin}"
[ -n "$HOST" ] || { echo "Використання: tools/ota.sh <адреса камери> [файл.bin]"; exit 1; }
[ -f "$BIN" ] || { echo "✘ немає файлу $BIN — спершу tools/build.sh"; exit 1; }
USER="${IPCAM_USER:-admin}"
if [ -z "$IPCAM_PASS" ]; then printf "Пароль %s: " "$USER"; stty -echo; read -r IPCAM_PASS; stty echo; echo; fi
J=$(mktemp); trap 'rm -f "$J"' EXIT
OLD=$(curl -s --max-time 5 "http://$HOST/api/status" | sed -n 's/.*"fw":"\([^"]*\)".*/\1/p')
[ -n "$OLD" ] || { echo "✘ камера http://$HOST/ не відповідає"; exit 1; }
printf '{"user":"%s","pass":"%s"}' "$USER" "$IPCAM_PASS" | curl -s -c "$J" --max-time 5 -H 'Content-Type: application/json' --data-binary @- "http://$HOST/api/login" | grep -q '"ok":true' || { echo "✘ невірний пароль"; exit 1; }
echo "Камера $HOST: прошивка $OLD → надсилаю $(basename "$BIN") ($(wc -c < "$BIN" | tr -d ' ') байт)…"
R=$(curl -s -b "$J" --max-time 180 -H 'X-Requested-With: ipcam' -H 'Content-Type: application/octet-stream' --data-binary @"$BIN" "http://$HOST/api/ota")
echo "$R" | grep -q '"ok":true' || { echo "✘ камера відмовила: $R"; exit 1; }
echo "Записано, камера перезапускається…"
sleep 5
for i in $(seq 1 45); do
  S=$(curl -s --max-time 2 "http://$HOST/api/status" || true)
  NEW=$(echo "$S" | sed -n 's/.*"fw":"\([^"]*\)".*/\1/p')
  if [ -n "$NEW" ]; then echo "✔ камера відповідає, прошивка $NEW (була $OLD). Через 60 с роботи вона підтвердить себе сама."; exit 0; fi
  sleep 2
done
echo "✘ за 95 с камера не відповіла — перевірте живлення; якщо нова прошивка не запуститься, камера повернеться до попередньої"; exit 1
