// g3btn — button daemon for the Goggles 3 (BACK = the button next to the joystick).
//   double-tap BACK  -> our analog player on/off (runs /data/local/tmp/vst/sdrplay.sh toggle) when
//                       /data/local/tmp/vst/dtap_player exists (added 2026-12-13); otherwise
//                       pass-through on/off  (writes /data/local/tmp/vst/ctl, vst_ui.so in the UI applies it)
//   triple-tap BACK  -> HDMI input on/off    (runs /data/local/tmp/g3/hdmi.sh toggle; USB capture card)
// (tap + hold for Wi-Fi was removed 2026-12-10: a kernel panic followed ~8 s after it turned
//  Wi-Fi on. Wi-Fi now comes on from boot.d/30-wifi.sh.)
// Each next press must start within GAP_MS of the previous release. Because a third tap may
// follow, a double-tap acts GAP_MS after its second release (triple-tap added 2026-12-11).
// Started from the boot service (/data/local/tmp/g3/boot.d). Log: /data/local/tmp/g3/g3btn.log
// (small, capped).
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define G3   "/data/local/tmp/g3"
#define LOG  G3 "/g3btn.log"
#define VCTL "/data/local/tmp/vst/ctl"
#define WIFI_ON  "sh /data/local/tmp/g3/wifi.sh on"
#define WIFI_OFF "sh /data/local/tmp/g3/wifi.sh off"
#define HDMI_TOGGLE "sh /data/local/tmp/g3/hdmi.sh toggle"
#define HDMI_WANT "/tmp/hdmi/want"
#define NET_WANT  "/tmp/net/want"     // net mode (goggles-hdmi-in net.sh) owns the planes too
#define PLAYER_SWITCH "/data/local/tmp/vst/dtap_player"
#define PLAYER_TOGGLE "sh /data/local/tmp/vst/sdrplay.sh toggle"
#define GAP_MS  450
#define HOLD_MS 2000

static void logf_(const char *fmt, ...) {
    struct stat st;
    FILE *f = fopen(LOG, (stat(LOG, &st) == 0 && st.st_size > 64 * 1024) ? "w" : "a");
    if (!f) return;
    time_t t = time(NULL); struct tm tm; localtime_r(&t, &tm);
    fprintf(f, "%02d:%02d:%02d ", tm.tm_hour, tm.tm_min, tm.tm_sec);
    va_list ap; va_start(ap, fmt); vfprintf(f, fmt, ap); va_end(ap);
    fputc('\n', f); fclose(f);
}

static long now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000L + t.tv_nsec / 1000000L; }

static int read_flag(const char *p) { FILE *f = fopen(p, "r"); if (!f) return -1; int c = fgetc(f); fclose(f); return c == '1'; }
static void write_flag(const char *p, int v) { FILE *f = fopen(p, "w"); if (!f) return; fprintf(f, "%d\n", v ? 1 : 0); fclose(f); }

static int open_gpio_keys(void) {
    char path[64], name[64];
    for (int i = 0; i < 16; i++) {
        snprintf(path, sizeof path, "/sys/class/input/event%d/device/name", i);
        FILE *f = fopen(path, "r"); if (!f) continue;
        name[0] = 0; if (fgets(name, sizeof name, f)) name[strcspn(name, "\n")] = 0; fclose(f);
        if (!strcmp(name, "gpio_keys")) { snprintf(path, sizeof path, "/dev/input/event%d", i); return open(path, O_RDONLY); }
    }
    return -1;
}

static void toggle_passthrough(void) {
    // HDMI input (goggles-hdmi-in) owns the video planes while it is on; pass-through or the
    // analog player on top of it broke both pictures (bug 2, 2026-12-14).
    if (access(HDMI_WANT, F_OK) == 0) { logf_("double-tap ignored: HDMI input on"); return; }
    if (access(NET_WANT, F_OK) == 0) { logf_("double-tap ignored: net input on"); return; }   // 2026-12-15: left eye lost
    if (access(PLAYER_SWITCH, F_OK) == 0) {
        logf_("double-tap: analog player toggle");
        if (fork() == 0) { setsid(); execl("/system/bin/sh", "sh", "-c", PLAYER_TOGGLE, (char *)NULL); _exit(127); }
        return;
    }
    int on = read_flag(VCTL) == 1;
    write_flag(VCTL, !on);
    logf_("double-tap: pass-through %s", on ? "OFF" : "ON");
}

static void toggle_wifi(void) {
    int on = read_flag(G3 "/wifi_on") == 1;
    logf_("tap+hold: Wi-Fi control %s", on ? "OFF" : "ON");
    if (fork() == 0) { setsid(); execl("/system/bin/sh", "sh", "-c", on ? WIFI_OFF : WIFI_ON, (char *)NULL); _exit(127); }
}

static void toggle_hdmi(void) {
    logf_("triple-tap: HDMI input toggle");
    if (fork() == 0) { setsid(); execl("/system/bin/sh", "sh", "-c", HDMI_TOGGLE, (char *)NULL); _exit(127); }
}

int main(void) {
    int fd = -1;
    for (int i = 0; i < 60 && (fd = open_gpio_keys()) < 0; i++) sleep(1);
    if (fd < 0) { logf_("gpio_keys not found, exiting"); return 1; }
    signal(SIGCHLD, SIG_IGN);   // no zombies from the scripts we start
    logf_("start pid %d", getpid());
    long last_up = 0;      // time of the latest tap's release, 0 = no taps pending
    long down_at = 0;      // time of the current press, 0 = not pressed
    int taps = 0;          // taps counted so far in this group
    for (;;) {
        struct pollfd pf = { .fd = fd, .events = POLLIN };
        poll(&pf, 1, 50);
        if (pf.revents & POLLIN) {
            struct input_event ev;
            if (read(fd, &ev, sizeof ev) == (ssize_t)sizeof ev && ev.type == EV_KEY && ev.code == KEY_BACK) {
                long t = now_ms();
                if (ev.value == 1) {                       // press
                    if (taps && t - last_up > GAP_MS) taps = 0;        // too late: a new group
                    down_at = t;
                } else if (ev.value == 0 && down_at) {     // release
                    if (t - down_at >= HOLD_MS) taps = 0;              // a hold is not a tap
                    else if (++taps >= 3) { toggle_hdmi(); taps = 0; }
                    last_up = taps ? t : 0;
                    down_at = 0;
                }
            }
        }
        (void)toggle_wifi;
        if (taps && !down_at && now_ms() - last_up > GAP_MS) {         // the group is complete
            if (taps == 2) toggle_passthrough();                       // 1 tap: the stock UI handles it
            taps = 0; last_up = 0;
        }
    }
}
