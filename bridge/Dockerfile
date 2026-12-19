# Міст IP-камер: у образі лише Python і ffmpeg, сама програма — у папці проєкту (оновлення = замінити файли й перезапустити).
# ffmpeg — готовим файлом (https://github.com/wader/static-ffmpeg), а не пакетами: на сервері, чий диск зайнятий записом камер,
# 170 пакетів Debian розпаковувались би годину
FROM python:3.12-slim
COPY --from=mwader/static-ffmpeg:9.1-1 /ffmpeg /ffprobe /usr/local/bin/
ENV TZ=Europe/Kyiv
WORKDIR /app
# nice: кодування поступається Surveillance Station та іншим програмам сервера
CMD ["nice", "-n", "10", "python3", "-u", "/app/bridge.py"]
