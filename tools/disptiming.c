// disptiming: read (and, with "set", change) one eye's display timing through the DJI HAL.
//   disptiming get              print both displays' timing records
//   disptiming set DISP RES     set display DISP (0 left, 1 right) to timing RES
//                               (1901 = 1280x720, 2011 = 1920x1080), fmt/bitdepth kept
// The timing record is { u32 res, u32 fmt, u32 bitdepth } (DisplaySink::getTimingIndex).
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { const char *path; void *attach; void *detach; } hal_entry_t;
extern int duss_hal_initialize(hal_entry_t *table);
extern int duss_hal_attach_disp(void);
extern int duss_hal_detach_disp(void);
extern int duss_hal_device_open(const char *name, void *param, void **obj);
extern int duss_hal_device_start(void *obj, void *param);
extern int duss_hal_display_open(void *obj, void **disp, int idx);
extern int duss_hal_display_close(void *obj, void **disp);
extern int duss_hal_display_timing_get(void *disp, void *t);
extern int duss_hal_display_timing_set(void *disp, void *t);
static hal_entry_t tab[] = { { "/dev/dji_display", (void *)duss_hal_attach_disp, (void *)duss_hal_detach_disp }, { 0, 0, 0 } };

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: disptiming get | set DISP RES\n"); return 2; }
    printf("init %d\n", duss_hal_initialize(tab));
    void *dummy = NULL, *dev = NULL;
    int r = duss_hal_device_open("/dev/dji_display", &dummy, &dev);
    printf("device_open %d\n", r);
    if (r) return 1;
    printf("device_start %d\n", duss_hal_device_start(dev, NULL));
    int only = -1, res = 0;
    if (!strcmp(argv[1], "set")) { if (argc < 4) return 2; only = atoi(argv[2]); res = atoi(argv[3]); }
    for (int d = 0; d < 2; d++) {
        if (only >= 0 && d != only) continue;
        void *disp = NULL;
        r = duss_hal_display_open(dev, &disp, d);
        if (r) { printf("disp %d: open %d\n", d, r); continue; }
        uint32_t t[16]; memset(t, 0, sizeof t);
        r = duss_hal_display_timing_get(disp, t);
        printf("disp %d: timing_get %d:", d, r);
        for (int i = 0; i < 6; i++) printf(" %u", t[i]);
        printf("\n");
        if (only >= 0 && !r) {
            uint32_t s[3] = { (uint32_t)res, t[1], t[2] };
            r = duss_hal_display_timing_set(disp, s);
            memset(t, 0, sizeof t);
            int g = duss_hal_display_timing_get(disp, t);
            printf("disp %d: timing_set %u -> %d, now %d: %u %u %u\n", d, (unsigned)res, r, g, t[0], t[1], t[2]);
        }
        duss_hal_display_close(dev, &disp);
    }
    return 0;
}
