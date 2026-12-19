// Імітатор IP-камери на Mac: ./ipcam-sim [-p http_port] [-r rtsp_port] [-d тека_даних] [-m тека_медіа]
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "motion.h"
#include "mqtt.h"
#include "light.h"
#include "audio.h"
#include "auth.h"
#include "http.h"
#include "media.h"
#include "plat.h"
#include "rtsp.h"
#include "update.h"
#include "web.h"
#include "wsd.h"

extern const char *g_data_dir, *g_media_dir;
void host_start_media(void);

int main(int argc, char **argv) {
    int hp = 8080, rp = 8554, o;
    while ((o = getopt(argc, argv, "p:r:d:m:")) != -1) {
        if (o == 'p') hp = atoi(optarg);
        else if (o == 'r') rp = atoi(optarg);
        else if (o == 'd') g_data_dir = optarg;
        else if (o == 'm') g_media_dir = optarg;
    }
    signal(SIGPIPE, SIG_IGN);
    setvbuf(stdout, NULL, _IOLBF, 0);
    log_init();
    cfg_load();
    g_cfg.http_port = (uint16_t)hp;
    g_cfg.rtsp_port = (uint16_t)rp;
    auth_init();
    media_init();
    audio_init();
    host_start_media();
    light_start();
    plat_time_apply(&g_cfg);
    http_start(web_handle);
    rtsp_start();
    wsd_start();
    motion_start();
    mqtt_start();
    update_start();
    LOGI("sim", "імітатор: http://127.0.0.1:%d/  rtsp://127.0.0.1:%d/stream1", hp, rp);
    for (;;) pause();
}
