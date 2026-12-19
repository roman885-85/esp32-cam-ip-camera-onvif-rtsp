#!/bin/sh
# Тестові кадри (усі роздільності) і готові кадри AAC для імітатора. Потрібен ffmpeg.
set -e
cd "$(dirname "$0")"
mkdir -p media
for s in 320x240 640x480 800x600 1024x768 1280x720 1280x1024 1600x1200 1920x1080 2048x1536 \
  96x96 160x120 128x128 176x144 240x176 240x240 320x320 400x296 480x320 720x1280 864x1536; do
  [ -f "media/${s}_10.jpg" ] && continue
  # yuvj422p і стандартні таблиці Хаффмана — як апаратний кодер OV3660/OV2640
  ffmpeg -loglevel error -y -f lavfi -i "testsrc2=size=${s}:rate=10" -frames:v 10 \
    -pix_fmt yuvj422p -q:v 6 -huffman default "media/${s}_%02d.jpg"
done
[ -f media/aac16.adts ] || ffmpeg -loglevel error -y -f lavfi -i "sine=frequency=440:sample_rate=16000" -t 20 -ac 1 -c:a aac -b:a 48k -f adts media/aac16.adts
[ -f media/aac32.adts ] || ffmpeg -loglevel error -y -f lavfi -i "sine=frequency=440:sample_rate=32000" -t 20 -ac 1 -c:a aac -b:a 64k -f adts media/aac32.adts
python3 reencode.py  # як у сенсорів OV: 4:2:2, стандартні таблиці
ls media | wc -l
