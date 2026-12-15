// vst_ui.so — G3 camera pass-through (VST) without an air unit.
//
// Preloaded into the stock UI (dji_glasses) by /data/local/tmp/vst/start.sh. It makes
// the UI itself turn pass-through on through the UI's own exported C wrapper
// vst_set_vst_state(int) (libapp_util.so, found by symbol name; no DJI code copied),
// so the UI also hides its own layers and both eyes show the cameras. The UI menu's
// "air unit paired" gate is simply not involved.
//
// Files (all in /data/local/tmp/vst, small, kept across reboots):
//   ctl     "1" = VST on, "0" = VST off. Polled every 300 ms.
//   prox    "1" / "0" = proximity auto screen-off on / off (stock user setting). Checked
//           against the UI every 2 s and applied again when the UI has changed it by itself.
//   vst_ui.log  log, capped at 256 KB.
// And one in RAM, so it is always off after a reboot:
//   /tmp/vst_hide  "1" = hide the UI's own layers without starting the cameras (the same
//           switch the UI throws for pass-through, VstManager::pushVstStateToEW), so another
//           program's video plane shows through (HDMI input, goggles-hdmi-in). "0" / missing
//           = normal. Ignored while pass-through itself is on.
//   /tmp/prox_hold  an end time (epoch seconds): until then proximity is held off (screens
//           stay on, "hdmi.sh awake MIN" writes it); after it the prox setting applies again.
// Button: fast double-tap of BACK (the button next to the joystick), two presses
// within DTAP_MS: toggles pass-through on/off directly through the UI, from any screen.
// (Was "hold BACK 2 s" with a UI restart for "on"; the owner found it did nothing once
// the library was unloaded, and asked for a double-tap. 2026-12-10.)
//
// History: a UI frame-push filter (interposing duss_hal_display_push_frame) was tried
// against the 1 Hz line flicker on 2026-12-10; it did not help and the goggles froze
// several times while it was active. It has been removed. See NOTES.md.
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define DIR "/data/local/tmp/vst"
#define CTL DIR "/ctl"
#define PROX DIR "/prox"
#define LOG DIR "/vst_ui.log"
#define HIDE "/tmp/vst_hide"
#define PROX_HOLD "/tmp/prox_hold"
#define DTAP_MS 450   // max gap between the two BACK presses of a double-tap

typedef void (*set_state_fn)(int);
typedef int (*get_state_fn)(void);

static volatile int g_applied = -1;   // VST state last applied through the UI

static void logf_(const char *fmt, ...) {
    struct stat st;
    const char *mode = (stat(LOG, &st) == 0 && st.st_size > 256 * 1024) ? "w" : "a";
    FILE *f = fopen(LOG, mode);
    if (!f) return;
    time_t t = time(NULL); struct tm tm; localtime_r(&t, &tm);
    fprintf(f, "%02d:%02d:%02d ", tm.tm_hour, tm.tm_min, tm.tm_sec);
    va_list ap; va_start(ap, fmt); vfprintf(f, fmt, ap); va_end(ap);
    fputc('\n', f); fclose(f);
}

static int read_flag(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    int c = fgetc(f); fclose(f);
    return c == '1' ? 1 : c == '0' ? 0 : -1;
}

static void write_flag(const char *path, int v) {
    FILE *f = fopen(path, "w");
    if (!f) return;
    fputc(v ? '1' : '0', f); fputc('\n', f); fclose(f);
}

static long read_long(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    long v = -1;
    if (fscanf(f, "%ld", &v) != 1) v = -1;
    fclose(f);
    return v;
}

static long now_ms(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000L + t.tv_nsec / 1000000L;
}

// ---- button: hold BACK (gpio_keys) for HOLD_MS ----
static int open_gpio_keys(void) {
    char path[64], name[64];
    for (int i = 0; i < 16; i++) {
        snprintf(path, sizeof path, "/sys/class/input/event%d/device/name", i);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        name[0] = 0;
        if (fgets(name, sizeof name, f)) name[strcspn(name, "\n")] = 0;
        fclose(f);
        if (!strcmp(name, "gpio_keys")) {
            snprintf(path, sizeof path, "/dev/input/event%d", i);
            int fd = open(path, O_RDONLY | O_NONBLOCK);
            logf_("button: %s (%s) fd %d", path, name, fd);
            return fd;
        }
    }
    logf_("button: gpio_keys not found");
    return -1;
}

static void *button_thread(void *arg) {
    (void)arg;
    int fd = open_gpio_keys();
    if (fd < 0) return NULL;
    long last_down = 0;
    for (;;) {
        struct pollfd pf = { .fd = fd, .events = POLLIN };
        poll(&pf, 1, 200);
        struct input_event ev;
        while (read(fd, &ev, sizeof ev) == (ssize_t)sizeof ev) {
            if (ev.type != EV_KEY || ev.code != KEY_BACK || ev.value != 1) continue;  // presses only
            long t = now_ms();
            if (last_down && t - last_down <= DTAP_MS) {
                int to = (g_applied == 1) ? 0 : 1;
                logf_("button: BACK double-tap (%ld ms), pass-through %s", t - last_down, to ? "on" : "off");
                write_flag(CTL, to);
                last_down = 0;                 // a third tap starts a new pair
            } else {
                last_down = t;
            }
        }
    }
    return NULL;
}

// ---- main worker: apply ctl / prox ----
static void *worker(void *arg) {
    (void)arg;
    const char *d = getenv("VST_UI_DELAY");
    sleep(d ? atoi(d) : 15);   // the UI's start-up time
    set_state_fn set = (set_state_fn)dlsym(RTLD_DEFAULT, "vst_set_vst_state");
    get_state_fn get = (get_state_fn)dlsym(RTLD_DEFAULT, "vst_get_vst_state");
    set_state_fn prox_set = (set_state_fn)dlsym(RTLD_DEFAULT, "gls_sysmode_set_proximity_enabled");
    get_state_fn prox_get = (get_state_fn)dlsym(RTLD_DEFAULT, "gls_sysmode_get_proximity_enabled");
    logf_("pid %d: vst_set=%p vst_get=%p prox_set=%p", getpid(), (void *)set, (void *)get, (void *)prox_set);
    if (!set) { logf_("vst_set_vst_state not found, giving up"); return NULL; }

    // Buttons are handled by the g3btn daemon (boot service), which writes ctl.
    (void)button_thread;

    // UI layer switch on its own (C++ members found by symbol name; "this" is not used by push).
    void *(*vm_get)(void) = (void *(*)(void))dlsym(RTLD_DEFAULT, "_ZN10VstManager11getInstanceEv");
    void (*vm_push)(void *, int) = (void (*)(void *, int))dlsym(RTLD_DEFAULT, "_ZN10VstManager16pushVstStateToEWEb");
    logf_("hide: getInstance=%p pushVstStateToEW=%p", (void *)vm_get, (void *)vm_push);

    int prox_applied = -1, hide_applied = 0, held = 0, before_hold = -1, tick = 0;
    for (;;) {
        int want = read_flag(CTL);
        if (want < 0) want = 0;   // no setting: pass-through off (boot default)
        if (want != g_applied) {
            set(want);
            g_applied = want;
            hide_applied = 0;     // the UI has just set its layers itself
            logf_("set vst state %d (ui reports %d)", want, get ? get() : -9);
        }
        int hide = read_flag(HIDE) == 1;
        if (vm_get && vm_push && !g_applied && hide != hide_applied) {
            vm_push(vm_get(), hide);
            hide_applied = hide;
            logf_("UI layers %s", hide ? "hidden (for another video plane)" : "shown");
        }
        // Proximity: the prox file, or off while a hold runs (at most 24 h ahead, so a clock
        // jump cannot make it endless). The UI turns proximity back on by itself at times,
        // so every 2 s the UI's value is compared with the wanted one and set again.
        int p = read_flag(PROX);
        long end = read_long(PROX_HOLD), now = (long)time(NULL);
        int hold = end > now && end - now <= 24 * 3600;
        if (hold != held) {
            if (hold && prox_get) before_hold = prox_get();
            logf_("face sensor hold %s", hold ? "on" : "ended");
            held = hold; prox_applied = -1;
        }
        int pw = hold ? 0 : p >= 0 ? p : before_hold;
        if (prox_set && (pw == 0 || pw == 1)) {
            if (pw != prox_applied) {
                prox_set(pw);
                prox_applied = pw;
                logf_("set proximity enabled %d (ui reports %d)", pw, prox_get ? prox_get() : -9);
            } else if (prox_get && ++tick >= 7) {
                tick = 0;
                int cur = prox_get();
                if ((cur == 0 || cur == 1) && cur != pw) {
                    prox_set(pw);
                    logf_("proximity was %d (changed by the UI), set %d again", cur, pw);
                }
            }
        }
        usleep(300 * 1000);
    }
    return NULL;
}

__attribute__((constructor)) static void vst_ui_init(void) {
    // Only act inside the UI process, not in anything else that inherits LD_PRELOAD.
    char exe[256] = {0};
    ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (n <= 0 || !strstr(exe, "dji_glasses")) return;
    logf_("loaded into %s pid %d", exe, getpid());
    pthread_t th;
    if (pthread_create(&th, NULL, worker, NULL) == 0) pthread_detach(th);
}
