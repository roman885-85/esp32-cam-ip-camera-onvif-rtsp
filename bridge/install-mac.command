#!/bin/sh
# Мастер встановлення моста IP-камер (для Mac). Подвійне натискання у Finder; якщо macOS не дозволяє відкрити —
# у Терміналі:  sh <перетягніть сюди цей файл>
# Встановлює міст на цей Mac, на Synology або на комп'ютер із Linux (через SSH).
set -u
SRC=$(cd "$(dirname "$0")" && pwd)
T="Мастер моста IP-камер"
for f in install.sh bridge.py page.html Dockerfile docker-compose.yml; do
  [ -f "$SRC/$f" ] || { echo "Поруч немає файлу $f. Розпакуйте архів bridge.zip повністю й запустіть мастер із тієї папки."; exit 1; }
done

ask() {  # питання, типова відповідь, підпис → відповідь у stdout; скасування — вихід
  osascript - "$1" "$2" "$T" <<'E'
on run a
  activate
  return text returned of (display dialog (item 1 of a) default answer (item 2 of a) with title (item 3 of a) buttons {"Скасувати", "Далі"} default button "Далі" cancel button "Скасувати")
end run
E
}

tell_() {  # повідомлення
  osascript - "$1" "$T" >/dev/null 2>&1 <<'E'
on run a
  activate
  display dialog (item 1 of a) with title (item 2 of a) buttons {"Гаразд"} default button 1
end run
E
}

what=$(osascript - "$T" <<'E'
on run a
  activate
  set r to choose from list {"Цей Mac", "Synology (через SSH)", "Комп'ютер або сервер із Linux (через SSH)", "Прибрати міст із цього Mac"} with title (item 1 of a) with prompt "Міст приймає потоки камер ESP32-CAM і віддає їх регістраторам як H.264 зі звуком. Він має працювати постійно, тож найкраще місце — сервер або регістратор, що завжди ввімкнений." & return & return & "Куди встановити?" default items {"Synology (через SSH)"} OK button name "Далі" cancel button name "Скасувати"
  if r is false then return ""
  return item 1 of r
end run
E
) || exit 0
[ -n "$what" ] || { echo "Скасовано."; exit 0; }

open_page() {  # адреса
  echo
  echo "Відкриваю сторінку моста: http://$1:8090"
  open "http://$1:8090"
}

case $what in
"Цей Mac")
  echo "Зараз Термінал попросить пароль цього Mac (символи не показуються)."
  sudo sh "$SRC/install.sh" || { tell_ "Не вийшло. Причина — у вікні Термінала."; exit 1; }
  open_page 127.0.0.1
  ;;
"Прибрати"*)
  sudo sh "$SRC/install.sh" --remove
  ;;
*)
  case $what in
  Synology*) tell_ "Спершу ввімкніть SSH на Synology: Панель керування → Термінал і SNMP → «Увімкнути службу SSH». Після встановлення його можна вимкнути. Потрібен користувач із групи administrators." ;;
  esac
  host=$(ask "Адреса сервера (IP або ім'я):" "192.168.") || exit 0
  user=$(ask "Ім'я користувача з правами адміністратора на $host:" "admin") || exit 0
  port=$(ask "Порт SSH:" "22") || exit 0
  # адреса йде в командний рядок ssh — лише дозволені знаки
  case "$host$user" in *[!A-Za-z0-9._@-]* | -*) tell_ "В адресі або імені є неприпустимі знаки."; exit 1 ;; esac
  case $user in -*) exit 1 ;; esac
  case $port in '' | *[!0-9]*) tell_ "Порт — це число."; exit 1 ;; esac
  echo
  echo "Крок 1 з 2: копіюю міст на $host. SSH попросить пароль користувача $user (символи не показуються)."
  COPYFILE_DISABLE=1 tar czf - -C "$SRC" install.sh bridge.py page.html Dockerfile docker-compose.yml |
    ssh -p "$port" -o StrictHostKeyChecking=accept-new "$user@$host" 'rm -rf "$HOME/ipcam-bridge-setup" && mkdir -p "$HOME/ipcam-bridge-setup" && tar xzf - -C "$HOME/ipcam-bridge-setup"' ||
    { tell_ "Не вийшло скопіювати. Перевірте адресу, ім'я, пароль і чи ввімкнено SSH. Подробиці — у вікні Термінала."; exit 1; }
  echo
  echo "Крок 2 з 2: встановлюю. Пароль знадобиться ще раз: для входу і для прав адміністратора (sudo)."
  ssh -t -p "$port" "$user@$host" 'sudo sh "$HOME/ipcam-bridge-setup/install.sh"' ||
    { tell_ "Встановлення не завершилось. Причина — у вікні Термінала."; exit 1; }
  open_page "${host##*@}"
  ;;
esac
echo
echo "Далі: придумайте пароль сторінки моста й додайте камеру — її адресу, ім'я користувача та пароль."
