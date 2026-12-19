#!/bin/sh
# Встановлення моста IP-камер на цей комп'ютер: Synology (Container Manager), Linux (systemd) або Mac (launchd).
#   sudo sh install.sh            встановити або оновити (камери й паролі зберігаються)
#   sudo sh install.sh --remove   прибрати міст (налаштування лишаються в папці data)
# Мастер із вікнами: install-mac.command (Mac), install-windows.cmd (Windows) — вони самі запускають цей файл, де треба.
set -u
SRC=$(cd "$(dirname "$0")" && pwd)
FILES="bridge.py page.html Dockerfile docker-compose.yml"
OS=linux
[ "$(uname -s)" = Darwin ] && OS=mac
[ -f /etc/synoinfo.conf ] && OS=synology
PATH=$PATH:/usr/local/bin:/usr/sbin:/sbin
export PATH

say() { printf '%s\n' "$*"; }
step() { printf '\n==> %s\n' "$*"; }
die() { printf '\nПОМИЛКА: %s\n' "$*" >&2; exit 1; }
have() { command -v "$1" >/dev/null 2>&1; }

if [ "$(id -u)" != 0 ]; then
  say "Потрібні права адміністратора — введіть пароль цього комп'ютера (символи не показуються)."
  exec sudo sh "$0" "$@"
fi
for f in $FILES; do [ -f "$SRC/$f" ] || die "поруч із install.sh немає файлу $f — розпакуйте архів повністю"; done

put() {  # скопіювати програму в $1; налаштування (data) не чіпати
  mkdir -p "$1/data" || die "не створюється папка $1"
  for f in $FILES; do
    cp "$SRC/$f" "$1/$f.new" && mv -f "$1/$f.new" "$1/$f" || die "не копіюється $f у $1"
    chmod 644 "$1/$f"
  done
  chmod 755 "$1"
  chmod 700 "$1/data"
}

myip() {
  if [ $OS = mac ]; then
    i=$(route -n get default 2>/dev/null | awk '/interface:/{print $2}')
    ipconfig getifaddr "${i:-en0}" 2>/dev/null
  else
    ip route get 1.1.1.1 2>/dev/null | sed -n 's/.*src \([0-9.]*\).*/\1/p' | head -n 1
  fi
}

answer() {  # чи відповідає сторінка моста
  if have curl; then
    curl -fs -m 3 http://127.0.0.1:8090/api/info 2>/dev/null
  else
    python3 -c "import urllib.request as u; print(u.urlopen('http://127.0.0.1:8090/api/info', timeout=3).read().decode())" 2>/dev/null
  fi | grep -q ipcam-bridge
}

finish() {
  step "Чекаю на запуск моста"
  n=0
  while ! answer; do
    n=$((n + 1))
    [ $n -gt 30 ] && die "міст не відповів за хвилину. Журнал: $1"
    sleep 2
  done
  a=$(myip)
  say ""
  say "ГОТОВО. Сторінка моста:  http://${a:-адреса-сервера}:8090"
  say "Відкрийте її, придумайте пароль і додайте камери."
}

has_x264() { "$1" -hide_banner -encoders 2>/dev/null | grep -q libx264; }

# ------------------------------------------------------------------ Synology
compose() { if docker compose version >/dev/null 2>&1; then docker compose "$@"; else docker-compose "$@"; fi; }

synology() {
  if ! have docker; then
    step "Container Manager не встановлено — ставлю з Центру пакетів Synology"
    synopkg install_from_server ContainerManager || synopkg install_from_server Docker ||
      die "не вийшло. Встановіть Container Manager у Центрі пакетів і запустіть мастер ще раз"
    have docker || die "Container Manager ще запускається. Зачекайте хвилину й запустіть мастер ще раз"
  fi
  DIR=
  for v in /volume[0-9]*/docker; do [ -d "$v" ] && DIR=$v/ipcam-bridge && break; done
  if [ -z "$DIR" ]; then
    for v in /volume[0-9]*; do [ -d "$v" ] && DIR=$v/docker/ipcam-bridge && break; done
  fi
  [ -n "$DIR" ] || die "не знайдено тому /volume1"
  if [ "${1:-}" = --remove ]; then
    (cd "$DIR" && compose down) || die "міст не зупиняється"
    say "Міст зупинено й прибрано. Програма, камери й паролі лишилися в $DIR"
    return
  fi
  step "Копіюю міст у $DIR"
  put "$DIR"
  step "Збираю й запускаю контейнер (уперше — кілька хвилин, докачується ffmpeg)"
  (cd "$DIR" && compose up -d --build) || die "контейнер не запустився"
  docker restart ipcam-bridge >/dev/null 2>&1
  finish "Container Manager → Контейнер → ipcam-bridge → Журнал"
}

# ------------------------------------------------------------------ Linux
packages() {
  if have apt-get; then apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y python3 ffmpeg
  elif have dnf; then dnf install -y python3 && { dnf install -y ffmpeg || dnf install -y ffmpeg-free; }
  elif have yum; then yum install -y python3 ffmpeg
  elif have zypper; then zypper --non-interactive install python3 ffmpeg
  elif have pacman; then pacman -Sy --noconfirm --needed python ffmpeg
  elif have apk; then apk add python3 ffmpeg
  else return 1; fi
}

linux() {
  if [ "${1:-}" = --remove ]; then
    systemctl disable --now ipcam-bridge 2>/dev/null
    rm -f /etc/systemd/system/ipcam-bridge.service
    systemctl daemon-reload 2>/dev/null
    rm -f /opt/ipcam-bridge/bridge.py /opt/ipcam-bridge/page.html /opt/ipcam-bridge/Dockerfile /opt/ipcam-bridge/docker-compose.yml
    say "Міст прибрано. Камери й паролі лишилися в /opt/ipcam-bridge/data"
    return
  fi
  have systemctl && [ -d /run/systemd/system ] || die "ця система без systemd. Запускайте самі: python3 $SRC/bridge.py"
  if ! have python3 || ! have ffmpeg || ! has_x264 ffmpeg; then
    step "Встановлюю Python і ffmpeg"
    packages || die "не вийшло встановити python3 і ffmpeg — встановіть їх самі й запустіть ще раз"
  fi
  python3 -c 'import sys; sys.exit(sys.version_info < (3, 8))' || die "потрібен Python 3.8 або новіший"
  has_x264 ffmpeg || die "у ffmpeg цієї системи немає кодера libx264 (Fedora, RHEL: підключіть RPM Fusion і встановіть ffmpeg)"
  step "Встановлюю міст у /opt/ipcam-bridge"
  id ipcam-bridge >/dev/null 2>&1 ||
    useradd --system --home-dir /opt/ipcam-bridge --shell /usr/sbin/nologin ipcam-bridge || die "не створюється користувач служби"
  put /opt/ipcam-bridge
  chown -R ipcam-bridge /opt/ipcam-bridge/data
  cat > /etc/systemd/system/ipcam-bridge.service <<UNIT
[Unit]
Description=IP-camera bridge (MJPEG to H.264 with audio)
Wants=network-online.target
After=network-online.target

[Service]
User=ipcam-bridge
ExecStart=$(command -v python3) -u /opt/ipcam-bridge/bridge.py
Restart=always
RestartSec=3
Nice=10
NoNewPrivileges=yes
PrivateTmp=yes
ProtectSystem=full
ProtectHome=yes

[Install]
WantedBy=multi-user.target
UNIT
  systemctl daemon-reload && systemctl enable ipcam-bridge && systemctl restart ipcam-bridge || die "служба не запустилася"
  if have ufw && ufw status 2>/dev/null | grep -q '^Status: active'; then
    for p in 8090 8554 8101:8132; do ufw allow $p/tcp >/dev/null; done
    say "У брандмауері ufw відкрито порти 8090, 8554, 8101–8132"
  elif have firewall-cmd && firewall-cmd --state >/dev/null 2>&1; then
    for p in 8090 8554 8101-8132; do firewall-cmd -q --permanent --add-port=$p/tcp; done
    firewall-cmd -q --reload
    say "У брандмауері firewalld відкрито порти 8090, 8554, 8101–8132"
  fi
  finish "journalctl -u ipcam-bridge"
}

# ------------------------------------------------------------------ Mac
get() {  # адреса, файл, SHA256: завантажити й перевірити контрольну суму
  say "  $1"
  curl -fL --progress-bar -o "$2" "$1" || die "не завантажується $1"
  [ "$(shasum -a 256 "$2" | cut -d' ' -f1)" = "$3" ] || die "контрольна сума не збігається: $1"
}

py_ok() { "$1" -c 'import sys; sys.exit(sys.version_info < (3, 8))' 2>/dev/null; }

mac() {
  DIR=/usr/local/ipcam-bridge
  PL=/Library/LaunchDaemons/ua.ipcam.bridge.plist
  if [ "${1:-}" = --remove ]; then
    launchctl bootout system/ua.ipcam.bridge 2>/dev/null
    rm -f /Library/LaunchDaemons/ua.ipcam.bridge.plist
    rm -f /usr/local/ipcam-bridge/bridge.py /usr/local/ipcam-bridge/page.html
    say "Міст прибрано. Камери й паролі лишилися в $DIR/data"
    return
  fi
  arch=$(uname -m)
  [ "$(sysctl -n hw.optional.arm64 2>/dev/null)" = 1 ] && arch=arm64
  step "Встановлюю міст у $DIR"
  put $DIR
  mkdir -p $DIR/bin $DIR/download
  PY=
  for p in $DIR/python/bin/python3 /opt/homebrew/bin/python3 /usr/local/bin/python3 /Library/Frameworks/Python.framework/Versions/Current/bin/python3; do
    [ -x "$p" ] && py_ok "$p" && PY=$p && break
  done
  # /usr/bin/python3 без інструментів Xcode лише показує вікно з пропозицією їх встановити
  if [ -z "$PY" ] && xcode-select -p >/dev/null 2>&1 && py_ok /usr/bin/python3; then PY=/usr/bin/python3; fi
  if [ -z "$PY" ]; then
    step "Завантажую Python (близько 20 МБ)"
    if [ $arch = arm64 ]; then a=aarch64; s=d48c41b0e03bb060c3a87e18b00e4b1947671fb0286fa6c9066e1637f40c82c8; else a=x86_64; s=f42a1c210e73a27dcbecb5bafc0ef6733b5d9f2606c73fc714ecef3e3428cfc0; fi
    get "https://github.com/astral-sh/python-build-standalone/releases/download/20261215/cpython-3.13.18%2B20261215-$a-apple-darwin-install_only_stripped.tar.gz" $DIR/download/python.tgz $s
    tar xzf $DIR/download/python.tgz -C $DIR || die "не розпаковується Python"
    PY=$DIR/python/bin/python3
    py_ok $PY || die "завантажений Python не запускається на цьому Mac"
  fi
  FF=
  for p in $DIR/bin/ffmpeg /opt/homebrew/bin/ffmpeg /usr/local/bin/ffmpeg; do
    [ -x "$p" ] && [ -x "$(dirname "$p")/ffprobe" ] && has_x264 "$p" && FF=$p && break
  done
  if [ -z "$FF" ]; then
    step "Завантажую ffmpeg (близько 60 МБ)"
    [ $arch = arm64 ] && a=arm64 || a=amd64
    for f in ffmpeg ffprobe; do
      u=$(curl -fsL -o /dev/null -r 0-0 -w '%{url_effective}' "https://ffmpeg.martin-riedl.de/redirect/latest/macos/$a/release/$f.zip") || die "не відповідає сервер ffmpeg"
      get "$u" "$DIR/download/$f.zip" "$(curl -fsL "$u.sha256" | cut -c1-64)"
      unzip -oq "$DIR/download/$f.zip" -d $DIR/bin && chmod 755 "$DIR/bin/$f" || die "не розпаковується $f"
    done
    FF=$DIR/bin/ffmpeg
    has_x264 $FF || die "завантажений ffmpeg не запускається на цьому Mac"
  fi
  rm -f /usr/local/ipcam-bridge/download/python.tgz /usr/local/ipcam-bridge/download/ffmpeg.zip /usr/local/ipcam-bridge/download/ffprobe.zip
  U=${SUDO_USER:-$(stat -f %Su /dev/console)}
  chown -R "$U" $DIR/data
  cat > $PL <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>Label</key><string>ua.ipcam.bridge</string>
<key>ProgramArguments</key><array><string>/usr/bin/caffeinate</string><string>-i</string><string>$PY</string><string>-u</string>
<string>$DIR/bridge.py</string><string>BRIDGE_LOG=1</string><string>FFMPEG=$FF</string></array>
<key>UserName</key><string>$U</string>
<key>RunAtLoad</key><true/><key>KeepAlive</key><true/><key>ThrottleInterval</key><integer>5</integer>
</dict></plist>
PLIST
  chmod 644 $PL
  step "Запускаю службу (працює і без входу в систему; Mac не засинає сам, поки міст увімкнено)"
  launchctl bootout system/ua.ipcam.bridge 2>/dev/null
  sleep 1
  launchctl bootstrap system $PL || die "служба не запустилася"
  finish "$DIR/data/bridge.log"
}

case $OS in synology) n=Synology ;; mac) n=Mac ;; *) n=Linux ;; esac
say "Міст IP-камер ESP32-CAM — $n"
$OS "${1:-}"
