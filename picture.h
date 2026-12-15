// picture: colour correction for the decoded picture, and the on-screen drawing (bitmap font,
// joystick menu, start-up splash, iris).
//
// Colour: UVC capture cards send JPEG, which is FULL range (Y 0..255). The goggles' video plane
// converts with BT.601 LIMITED range (checked in /proc/display/regcfg: Y gain 1.164, Y offset 16),
// so an unconverted picture has crushed blacks, clipped whites and about 14 % too much colour.
// The range fix maps Y to 16..235 and chroma to 16..240; the menu's brightness, contrast,
// saturation and white balance fold into the same three 256-entry tables.
#ifndef PICTURE_H
#define PICTURE_H
#include <stdint.h>

#define PIC_STEPS 10            // brightness, contrast, saturation each run -PIC_STEPS..+PIC_STEPS

typedef struct { int range, bright, contrast, sat, wb, tune, fps, sbs, cam; } pic_set;   // wb: -1 warm, 0 neutral, 1 cool; fps: counter on; sbs: 3D side by side; cam: camera rate asked, 0 = 60 fps, 1 = 100 fps
#define PIC_TUNES 3             // boot tune: 0 off, 1..PIC_TUNES (hdmiin.c holds the tunes); slot 1 is not
#define PIC_TUNE_AUTO 4         // offered in the menu. PIC_TUNE_AUTO: legacy value, maps to PINK at start-up.
typedef struct { uint8_t y[256], u[256], v[256]; } pic_lut;
typedef struct { uint8_t *y, *uv; int w, h, stride; } pic_img;     // NV12, both planes share stride

void pic_defaults(pic_set *s);
int pic_load(pic_set *s, const char *path);          // 0 = read, -1 = no file (defaults kept)
int pic_save(const pic_set *s, const char *path);    // write to path.tmp, then rename
void pic_build(const pic_set *s, pic_lut *l);
void pic_apply(const pic_lut *l, uint8_t *y, uint8_t *uv, int w, int h, int stride);
const char *pic_wb_name(int wb);
const char *pic_tune_name(int tune);                 // "OFF", "CHIME", "PINK", "WOO", "AUTO"

// Menu rows: 0 brightness, 1 contrast, 2 saturation, 3 white balance, 4 boot tune, 5 fps counter,
// 6 3D side by side, 7 camera frame rate (60 or 100: what the player asks a USB camera for; the
// camera gives the nearest rate it has).
#define MENU_ROWS 8
#define MENU_TUNE_ROW 4
#define MENU_FPS_ROW 5
#define MENU_SBS_ROW 6
#define MENU_CAM_ROW 7
#define PIC_CAM_FPS(c) ((c) ? 100 : 60)
void pic_menu_step(pic_set *s, int row, int dir);     // dir -1 / +1
void osd_menu(pic_img *p, const pic_set *s, int row);
// One line of text in a dark box at the top left, faded by alpha 0 (gone) .. 1 (full).
void osd_info(pic_img *p, const char *t, double alpha);
// Feed opening as a circle from the centre, f = 0 (closed) .. 1 (open).
void osd_iris(pic_img *p, double f);
// The waiting screen with no camera: what to do, centred.
void osd_wait(pic_img *p, double t);
// The built-in splash at time t seconds (0 .. SPLASH_S).
#define SPLASH_S 2.2       // long enough to read the title and the second line
#define IRIS_S 0.35
void osd_splash(pic_img *p, double t);

#endif
