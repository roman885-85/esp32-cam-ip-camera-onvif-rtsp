#!/bin/zsh
# PDF документації: tools/mk_pdf.sh
# Markdown → HTML (tools/md2html.py) → Chrome без вікна → PDF. Окремо кожен документ і один спільний файл з усіма.
cd "${0:A:h}/.." || exit 1
CHROME="/Applications/Google Chrome.app/Contents/MacOS/Google Chrome"
TMP=$(mktemp -d)
pdf() {  # pdf вихід.pdf вхід.md …
  local out=$1; shift
  /usr/bin/python3 tools/md2html.py "$TMP/doc.html" "$@" || return 1
  "$CHROME" --headless=new --disable-gpu --no-pdf-header-footer --generate-pdf-document-outline \
    --print-to-pdf="${out:A}" "file://$TMP/doc.html" >/dev/null 2>&1
  print -r -- "$out: $(stat -f %z "$out") Б"
}
pdf docs/ПОСІБНИК.pdf docs/ПОСІБНИК.md
[ -f ВИМОГИ.md ] || { rm -rf "$TMP"; exit 0; }  # у відкритому проєкті — лише посібник
pdf docs/ВИМОГИ.pdf ВИМОГИ.md
pdf docs/ЖУРНАЛ.pdf ЖУРНАЛ.md
pdf "docs/IP-камера ESP32-CAM — документація.pdf" docs/ПОСІБНИК.md ВИМОГИ.md ЖУРНАЛ.md
rm -rf "$TMP"
