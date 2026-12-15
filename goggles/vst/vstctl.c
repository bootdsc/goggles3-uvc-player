// vstctl: read or set the Goggles 3 media server's video see-through (VST)
// state through its own binder API (libcmediabinder.so), as a test client.
// Clean-room: written from exported symbol names and call shapes only.
//
//   vstctl wm              print media server workmode
//   vstctl get             print vst state and mode
//   vstctl set STATE MODE  set vst state (0/1) and mode (int)
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>

// media_binder_create_params is ~0xF0 bytes; first int is the client type.
// Callbacks are left NULL (this tool listens for nothing).
typedef struct { int32_t client_type; int32_t pad; uint8_t rest[0x100]; } mb_params;
typedef struct { int32_t state; int32_t mode; } vst_param;

extern int media_binder_create(mb_params *p, void **handle);
extern int media_binder_destory(void *handle);
extern int media_binder_get_workmode(void *handle, int32_t *wm);
extern int media_binder_set_workmode(void *handle, int32_t wm);
extern int media_binder_get_liveview_vst_param(void *handle, vst_param *out);
extern int media_binder_set_liveview_vst_param(void *handle, vst_param in);
extern int media_binder_get_int(void *handle, const char *key, int32_t *out);
extern int media_binder_set_int(void *handle, const char *key, int32_t val);

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: vstctl wm|get|set S M [client]\n"); return 2; }
    int client = 3; // Client_Test
    const char *ce = getenv("VST_CLIENT");
    if (ce) client = atoi(ce);

    mb_params p; memset(&p, 0, sizeof p); p.client_type = client;
    void *h = NULL;
    int r = media_binder_create(&p, &h);
    printf("create(client=%d) = %d handle=%p\n", client, r, h);
    if (r || !h) return 1;
    const char *w = getenv("VST_WAIT_MS");
    usleep((w ? atoi(w) : 800) * 1000);

    if (!strcmp(argv[1], "wm")) {
        int32_t wm = -1; r = media_binder_get_workmode(h, &wm);
        printf("workmode r=%d wm=%d\n", r, wm);
    } else if (!strcmp(argv[1], "setwm") && argc >= 3) {
        // 1 = liveview (holds the left-eye video plane), 11 = wireless streaming (plane free)
        int32_t before = -1, after = -1; media_binder_get_workmode(h, &before);
        r = media_binder_set_workmode(h, atoi(argv[2]));
        usleep(700 * 1000);
        media_binder_get_workmode(h, &after);
        printf("setwm %s r=%d, workmode %d -> %d\n", argv[2], r, before, after);
    } else if (!strcmp(argv[1], "get")) {
        vst_param v = { -1, -1 }; r = media_binder_get_liveview_vst_param(h, &v);
        printf("get r=%d state=%d mode=%d\n", r, v.state, v.mode);
    } else if (!strcmp(argv[1], "set") && argc >= 4) {
        vst_param v = { atoi(argv[2]), atoi(argv[3]) };
        r = media_binder_set_liveview_vst_param(h, v);
        printf("set state=%d mode=%d r=%d\n", v.state, v.mode, r);
        vst_param g = { -1, -1 }; int r2 = media_binder_get_liveview_vst_param(h, &g);
        printf("readback r=%d state=%d mode=%d\n", r2, g.state, g.mode);
    } else if (!strcmp(argv[1], "geti") && argc >= 3) {
        // any int key, e.g. liveview_display_width, liveview_scale_percent
        for (int i = 2; i < argc; i++) {
            int32_t v = -12345; int ri = media_binder_get_int(h, argv[i], &v);
            printf("%s = %d (r=%d)\n", argv[i], v, ri);
            if (ri) r = ri;
        }
    } else if (!strcmp(argv[1], "seti") && argc >= 4) {
        r = media_binder_set_int(h, argv[2], atoi(argv[3]));
        int32_t v = -12345; media_binder_get_int(h, argv[2], &v);
        printf("set %s %s r=%d, now %d\n", argv[2], argv[3], r, v);
    } else { fprintf(stderr, "bad args\n"); r = 2; }

    media_binder_destory(h);
    return r ? 1 : 0;
}
