#!/bin/sh
# Перевірка власного кодера H.264: ffmpeg має розкодувати потік без помилок, і результат має збігтися
# з відновленими кадрами кодера БІТ У БІТ (інакше десь неправильний синтаксис або обчислення).
# Також — якість (PSNR) і розмір. Сцени: нерухома з шумом сенсора і рухом невеликого предмета; повний рух.
#   tools/h264_check.sh [W H кадрів qp]
set -e
cd "$(dirname "$0")/.."
W=${1:-640}; H=${2:-480}; N=${3:-45}; QP=${4:-28}
T=${TMPDIR:-/tmp}/h264check; mkdir -p "$T"
BIN="$T/h264test"
cc -O2 -Wall -Wextra -o "$BIN" tools/h264test.c src/h264enc.c
fail=0
run() {  # назва, фільтр lavfi або «img:файл:фільтр», [yuyv]
    name=$1; src="$T/$name.yuv"
    case "$2" in
        img:*) f=${2#img:}; vf=${f#*:}; f=${f%%:*}
               ffmpeg -v error -y -loop 1 -framerate 15 -i "$f" -vf "scale=$W:$H,$vf" -frames:v "$N" -pix_fmt yuv420p -f rawvideo "$src" ;;
        *) ffmpeg -v error -y -f lavfi -i "$2" -frames:v "$N" -pix_fmt yuv420p -f rawvideo "$src" ;;
    esac
    "$BIN" "$src" "$W" "$H" "$T/$name.264" "$T/$name.rec" "$QP" 0 30 $3 | sed "s/^/  $name: /"
    ffmpeg -v error -err_detect explode -y -i "$T/$name.264" -f rawvideo "$T/$name.dec"
    if cmp -s "$T/$name.dec" "$T/$name.rec"; then echo "  $name: ✔ розкодоване ffmpeg = відновлене кодером (біт у біт)"
    else echo "  $name: ✘ НЕ ЗБІГАЄТЬСЯ: $(cmp "$T/$name.dec" "$T/$name.rec" | head -1)"; fail=1; fi
    ffmpeg -v info -s "${W}x$H" -pix_fmt yuv420p -f rawvideo -i "$src" -s "${W}x$H" -pix_fmt yuv420p -f rawvideo \
        -i "$T/$name.rec" -lavfi psnr -f null - 2>&1 | grep -o 'PSNR y:[0-9.]* u:[0-9.]* v:[0-9.]* average:[0-9.]*' | sed "s/^/  $name: /"
}
echo "Розмір ${W}×$H, $N кадрів, qp $QP"
# нерухома сцена (кольорові смуги) + шум сенсора + предмет, що рухається
run static "smptehdbars=s=${W}x$H:r=15,drawbox=x='mod(t*120,$W)':y=$((H/3)):w=48:h=48:c=white@1:t=fill,noise=alls=5:allf=t"
# той самий шлях, але вхід YUYV (як із камери)
run yuyv "smptehdbars=s=${W}x$H:r=15,drawbox=x='mod(t*120,$W)':y=$((H/3)):w=48:h=48:c=white@1:t=fill,noise=alls=5:allf=t" yuyv
# справжні фото (якщо покладено в $T/img): нерухомо, шум сенсора, предмет рухається
for f in "$T"/img/*.png; do
    [ -f "$f" ] || continue
    run "photo-$(basename "$f" .png)" "img:$f:drawbox=x='mod(t*120,$W)':y=$((H/3)):w=64:h=96:c=0x404040@1:t=fill,noise=alls=4:allf=t"
done
# найгірший випадок — рух по всьому кадру
run motion "testsrc2=s=${W}x$H:r=15"
exit $fail
