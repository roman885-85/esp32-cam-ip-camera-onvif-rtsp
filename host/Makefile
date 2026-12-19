# Імітатор камери на Mac (перевірка ядра прошивки без плати)
CJSON := $(HOME)/.platformio/packages/framework-espidf/components/json/cJSON
CORE := util auth log cfg media audio rtp rtsp http onvif motion mqtt wsd web light venc micv h264enc update web_assets
SRCS := $(addprefix ../src/,$(addsuffix .c,$(CORE))) plat_host.c main_host.c $(CJSON)/cJSON.c
CFLAGS ?= -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer
CFLAGS += -Wno-deprecated-declarations -std=gnu11 -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare -Wno-missing-field-initializers -I../src -I$(CJSON)

# кожен файл — окремо: після зміни веб-сторінок перезбирається лише web_assets.c (make -j4)
vpath %.c ../src . $(CJSON)
OBJS := $(addprefix build/obj/,$(addsuffix .o,$(CORE) plat_host main_host cJSON))

build/ipcam-sim: $(OBJS)
	$(CC) $(CFLAGS) $(OBJS) -o $@ -lpthread -lm

build/obj/%.o: %.c $(wildcard ../src/*.h) | build/obj
	$(CC) $(CFLAGS) -c $< -o $@

build build/obj:
	mkdir -p build build/data build/obj

../src/web_assets.c: $(wildcard ../web/*)
	python3 ../tools/embed_web.py

motion-test: build/motion_test
	build/motion_test

build/motion_test: motion_test.c ../src/motion.c | build
	$(CC) -O1 -g -std=gnu11 -Wall -Wextra -Wno-unused-parameter -I../src $^ -o $@ -lpthread

rtp-test: build/rtp_test
	build/rtp_test

build/rtp_test: rtp_test.c ../src/rtp.c | build
	$(CC) -O1 -g -fsanitize=address,undefined -std=gnu11 -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare -I../src $^ -o $@

clean:
	rm -rf build
.PHONY: clean motion-test rtp-test
