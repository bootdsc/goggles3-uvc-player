// hdmiin — USB HDMI capture card (UVC) to the Goggles 3 panel.
//
// The goggles' kernel has no uvcvideo driver, so this program speaks UVC itself through
// usbfs (/dev/bus/usb): finds the first video-streaming interface, negotiates a format,
// reads the isochronous (or bulk) stream, decodes MJPEG (jpgdec.c) or converts YUY2 to
// NV12, and feeds DJI's display renderer (OMX.dji.iv_renderer.yuv.liveview) from our own
// process, the same path omxplay proved. Frames stay in RAM.
//
//   hdmiin list                         print the card's formats
//   hdmiin grab N DIR [opts]            save N raw frames to DIR (use /tmp: RAM), no display
//   hdmiin play [opts]                  show on the panel until SIGTERM / SIGINT
//   hdmiin demo [SECONDS] [opts]        no card: a test picture through the display path (20 s)
//   hdmiin bench FILE.jpg [N]           decode one saved frame N times, print the speed
// opts: -s WxH (default 1280x720)  -r fps (default 60)  -f mjpg|yuy2 (default mjpg)
//       -e 0|1|2  eye: 0 = left (vop0), 1 = right (vop1), 2 = both (default)
//       -t N decode threads (default 3)
//       -q N  frames allowed to wait for decode before the oldest is dropped (default 2)
//       -o WxH  force every eye's picture to this size (default: each eye's display timing,
//               learned by a probe at start)
//       -S 0  no start-up splash        -R 0  no full-to-limited range fix (picture.h)
// Play mode: the joystick (omc_keys, grabbed while running) opens a picture menu; settings in
// PIC_FILE, written only when the menu closes after a change. Splash: SPLASH_FILE if present
// (tools/make_splash.py), else the built-in one.
// Exit: 0 stopped by signal, 2 usage, 3 no card, 4 card refused the format, 5 display failed,
//       6 card unplugged, 7 display timing changed (restart to match it).
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <math.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <linux/input.h>
#include <linux/usbdevice_fs.h>
#include <arm_neon.h>
#include "OMX_Core.h"
#include "OMX_Component.h"
#include "OMX_IVCommon.h"
#include "jpgdec.h"
#include "picture.h"

#define PIC_FILE "/data/local/tmp/g3/hdmi/picture"
#define SPLASH_FILE "/data/local/tmp/g3/hdmi/splash.bin"

static volatile sig_atomic_t g_stop;
static void on_sig(int s) { (void)s; g_stop = 1; }
static double now_s(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
static double now_real_ms(void) { struct timespec t; clock_gettime(CLOCK_REALTIME, &t); return t.tv_sec * 1000.0 + t.tv_nsec / 1e6; }

// Read the 17-cell black/white timing strip from the top of a decoded Y plane (latency mode).
// cell 0 = white marker; cells 1..16 = 16 bits of the PC clock, MSB first. Returns -1 if absent.
static int read_strip16(const uint8_t *y, int stride, int w, int h, unsigned *out) {
    int row = h / 20, lo = 255, hi = 0, cell[17];
    const uint8_t *r = y + (size_t)row * stride;
    for (int i = 0; i < 17; i++) {
        int x = (int)(((long)i * w) / 17) + w / 34;
        if (x >= w) x = w - 1;
        cell[i] = r[x];
        if (cell[i] < lo) lo = cell[i];
        if (cell[i] > hi) hi = cell[i];
    }
    if (hi - lo < 40) return -1;
    int thr = (lo + hi) / 2;
    if (cell[0] <= thr) return -1;
    unsigned v = 0;
    for (int k = 1; k <= 16; k++) if (cell[k] > thr) v |= 1u << (16 - k);
    *out = v;
    return 0;
}
// Flip test (latency mode 2): mean luma of a patch in each of the 17 strip cells, same
// positions as read_strip16. All decoding is done on the PC (tools/analyze_flip.py).
static void read_cells17(const uint8_t *y, int stride, int w, int h, int out[17]) {
    int row = h / 20, dy = h / 80, dx = w / 80;
    for (int i = 0; i < 17; i++) {
        int x = (int)(((long)i * w) / 17) + w / 34, sum = 0, n = 0;
        for (int yy = row - dy; yy <= row + dy; yy++) {
            if (yy < 0 || yy >= h) continue;
            const uint8_t *r = y + (size_t)yy * stride;
            for (int xx = x - dx; xx <= x + dx; xx++) if (xx >= 0 && xx < w) { sum += r[xx]; n++; }
        }
        out[i] = n ? sum / n : 0;
    }
}
static unsigned rd16(const uint8_t *p) { return p[0] | (p[1] << 8); }
static unsigned rd32(const uint8_t *p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((unsigned)p[3] << 24); }
static void wr32(uint8_t *p, unsigned v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }

// ------------------------------------------------------------------ UVC descriptors
#define MAXFRM 64
#define MAXALT 16
typedef struct { int fmt_index, frm_index, mjpg, w, h; unsigned ival[12]; int nival; unsigned maxsize; } uvc_frame;
typedef struct { int alt, ep, psize, bulk; } uvc_alt;
typedef struct {
    int fd; char path[64];
    int vid, pid, speed_ss;
    int vc_if, vs_if, bcd_uvc;
    uvc_frame frm[MAXFRM]; int nfrm;
    uvc_alt alt[MAXALT]; int nalt;
} uvc_dev;

static const uint8_t guid_yuy2[4] = { 'Y', 'U', 'Y', '2' };

// Parse the raw descriptors usbfs returns (device descriptor, then each configuration).
static int uvc_parse(uvc_dev *u, const uint8_t *d, int n) {
    if (n < 18 + 9) return -1;
    u->vid = rd16(d + 8); u->pid = rd16(d + 10);
    u->speed_ss = rd16(d + 2) >= 0x0300;
    u->vc_if = u->vs_if = -1; u->nfrm = u->nalt = 0;
    int cur_if = -1, cur_alt = 0, cur_sub = 0, cur_cls = 0, fmt_index = 0, fmt_mjpg = -1;
    uvc_alt *last_ep = NULL;
    for (int o = 18; o + 2 <= n && d[o] >= 2 && o + d[o] <= n; o += d[o]) {
        const uint8_t *p = d + o; int len = p[0], type = p[1];
        if (type == 4 && len >= 9) {                                   // interface
            cur_if = p[2]; cur_alt = p[3]; cur_cls = p[5]; cur_sub = p[6]; last_ep = NULL;
            if (cur_cls == 0x0E && cur_sub == 1 && u->vc_if < 0) u->vc_if = cur_if;
            if (cur_cls == 0x0E && cur_sub == 2 && u->vs_if < 0) u->vs_if = cur_if;
        } else if (type == 5 && len >= 7 && cur_cls == 0x0E && cur_sub == 2 && cur_if == u->vs_if) {
            int attr = p[3] & 3, mps = rd16(p + 4);
            if ((p[2] & 0x80) && (attr == 1 || attr == 2) && u->nalt < MAXALT) {
                uvc_alt *a = &u->alt[u->nalt++];
                a->alt = cur_alt; a->ep = p[2]; a->bulk = attr == 2;
                a->psize = attr == 1 ? (mps & 0x7FF) * (1 + ((mps >> 11) & 3)) : mps;
                last_ep = a;
            }
        } else if (type == 0x30 && len >= 6 && last_ep && !last_ep->bulk) {   // SuperSpeed companion
            int bpi = rd16(p + 4);
            if (bpi) last_ep->psize = bpi;
        } else if (type == 0x24 && cur_cls == 0x0E && cur_sub == 1 && len >= 5 && p[2] == 1) {
            u->bcd_uvc = rd16(p + 3);                                   // VC header
        } else if (type == 0x24 && cur_cls == 0x0E && cur_sub == 2 && cur_if == u->vs_if && len >= 4) {
            int st = p[2];
            if (st == 0x06) { fmt_index = p[3]; fmt_mjpg = 1; }
            else if (st == 0x04 && len >= 21) { fmt_index = p[3]; fmt_mjpg = memcmp(p + 5, guid_yuy2, 4) ? -1 : 0; }
            else if ((st == 0x07 || st == 0x05) && len >= 26 && fmt_mjpg >= 0 && (st == 0x07) == fmt_mjpg
                     && u->nfrm < MAXFRM) {
                uvc_frame *f = &u->frm[u->nfrm++];
                f->fmt_index = fmt_index; f->frm_index = p[3]; f->mjpg = fmt_mjpg;
                f->w = rd16(p + 5); f->h = rd16(p + 7); f->maxsize = rd32(p + 17);
                int nt = p[25]; f->nival = 0;
                if (nt == 0 && len >= 38) { f->ival[f->nival++] = rd32(p + 26); f->ival[f->nival++] = rd32(p + 30); }
                for (int i = 0; i < nt && i < 12 && 26 + 4 * i + 4 <= len; i++) f->ival[f->nival++] = rd32(p + 26 + 4 * i);
                if (!f->nival) f->ival[f->nival++] = rd32(p + 21);
            }
        }
    }
    return u->vs_if >= 0 && u->nfrm ? 0 : -1;
}

static int uvc_open(uvc_dev *u) {
    DIR *bd = opendir("/dev/bus/usb");
    if (!bd) return -1;
    struct dirent *be, *de;
    while ((be = readdir(bd))) {
        if (be->d_name[0] == '.') continue;
        char bp[40]; snprintf(bp, sizeof bp, "/dev/bus/usb/%.8s", be->d_name);
        DIR *dd = opendir(bp);
        if (!dd) continue;
        while ((de = readdir(dd))) {
            if (de->d_name[0] == '.') continue;
            snprintf(u->path, sizeof u->path, "%s/%.8s", bp, de->d_name);
            int fd = open(u->path, O_RDWR);
            if (fd < 0) continue;
            static uint8_t desc[8192];
            int n = (int)read(fd, desc, sizeof desc);
            if (n > 0 && uvc_parse(u, desc, n) == 0) { u->fd = fd; closedir(dd); closedir(bd); return 0; }
            close(fd);
        }
        closedir(dd);
    }
    closedir(bd);
    return -1;
}

static void uvc_list(const uvc_dev *u) {
    printf("card %04x:%04x at %s, UVC %x.%02x, %s, control if %d, streaming if %d\n", u->vid, u->pid,
           u->path, u->bcd_uvc >> 8, u->bcd_uvc & 255, u->speed_ss ? "USB 3" : "USB 2", u->vc_if, u->vs_if);
    for (int i = 0; i < u->nfrm; i++) {
        const uvc_frame *f = &u->frm[i];
        printf("  %s %4dx%-4d fps:", f->mjpg ? "mjpg" : "yuy2", f->w, f->h);
        for (int k = 0; k < f->nival; k++) if (f->ival[k]) printf(" %.4g", 1e7 / f->ival[k]);
        printf("  (max frame %u B)\n", f->maxsize);
    }
    for (int i = 0; i < u->nalt; i++)
        printf("  alt %d: endpoint 0x%02x %s, %d B per %s\n", u->alt[i].alt, u->alt[i].ep,
               u->alt[i].bulk ? "bulk" : "iso", u->alt[i].psize, u->alt[i].bulk ? "packet" : "interval");
}

static int uvc_ctrl(uvc_dev *u, int reqtype, int req, int value, int index, uint8_t *data, int len) {
    struct usbdevfs_ctrltransfer c = { (uint8_t)reqtype, (uint8_t)req, (uint16_t)value, (uint16_t)index,
                                       (uint16_t)len, 1000, data };
    return ioctl(u->fd, USBDEVFS_CONTROL, &c);
}

typedef struct { const uvc_frame *f; unsigned ival, maxframe, maxpayload; const uvc_alt *alt; } uvc_stream;

// Probe / commit, then pick the alternate setting. Returns 0 or -1.
static int uvc_negotiate(uvc_dev *u, int mjpg, int w, int h, double fps, uvc_stream *s) {
    const uvc_frame *best = NULL;
    for (int i = 0; i < u->nfrm; i++)
        if (u->frm[i].mjpg == mjpg && u->frm[i].w == w && u->frm[i].h == h) { best = &u->frm[i]; break; }
    if (!best) { printf("ERROR: the card has no %s %dx%d mode (see: hdmiin list)\n", mjpg ? "mjpg" : "yuy2", w, h); return -1; }
    unsigned want = (unsigned)(1e7 / fps + 0.5), ival = best->ival[0];
    for (int k = 0; k < best->nival; k++) {
        long a = (long)best->ival[k] - (long)want, b = (long)ival - (long)want;
        if (best->ival[k] && labs(a) < labs(b)) ival = best->ival[k];
    }
    unsigned iface = (unsigned)u->vs_if;
    // The goggles' kernel has uvcvideo built in and it binds the card; take both video
    // interfaces from it (they go back to it when the card is plugged in again).
    for (int k = 0; k < 2; k++) {
        int ifn = k ? u->vs_if : u->vc_if;
        if (ifn < 0) continue;
        struct usbdevfs_ioctl di = { ifn, USBDEVFS_DISCONNECT, NULL };
        ioctl(u->fd, USBDEVFS_IOCTL, &di);
    }
    if (u->vc_if >= 0) { unsigned vc = (unsigned)u->vc_if; ioctl(u->fd, USBDEVFS_CLAIMINTERFACE, &vc); }
    if (ioctl(u->fd, USBDEVFS_CLAIMINTERFACE, &iface) < 0) { printf("ERROR: claim streaming interface: %s\n", strerror(errno)); return -1; }
    int plen = u->bcd_uvc >= 0x0150 ? 48 : u->bcd_uvc >= 0x0110 ? 34 : 26;
    uint8_t pr[48]; memset(pr, 0, sizeof pr);
    pr[0] = 1;                                  // bmHint: keep the frame interval
    pr[2] = (uint8_t)best->fmt_index; pr[3] = (uint8_t)best->frm_index; wr32(pr + 4, ival);
    if (uvc_ctrl(u, 0x21, 0x01, 0x0100, u->vs_if, pr, plen) < 0) { printf("ERROR: probe set: %s\n", strerror(errno)); return -1; }
    int got = uvc_ctrl(u, 0xA1, 0x81, 0x0100, u->vs_if, pr, plen);
    if (got < 26) { printf("ERROR: probe get: %s\n", got < 0 ? strerror(errno) : "short answer"); return -1; }
    if (uvc_ctrl(u, 0x21, 0x01, 0x0200, u->vs_if, pr, plen) < 0) { printf("ERROR: commit: %s\n", strerror(errno)); return -1; }
    s->f = best; s->ival = rd32(pr + 4); s->maxframe = rd32(pr + 18); s->maxpayload = rd32(pr + 22);
    if (pr[2] != best->fmt_index || pr[3] != best->frm_index)
        printf("note: the card answered with format %d frame %d instead of %d / %d\n", pr[2], pr[3], best->fmt_index, best->frm_index);
    s->alt = NULL;
    for (int i = 0; i < u->nalt; i++) {
        const uvc_alt *a = &u->alt[i];
        if (a->bulk) { s->alt = a; break; }
        if ((unsigned)a->psize >= s->maxpayload && (!s->alt || a->psize < s->alt->psize)) s->alt = a;
    }
    if (!s->alt)                                 // nothing big enough: take the largest
        for (int i = 0; i < u->nalt; i++) if (!s->alt || u->alt[i].psize > s->alt->psize) s->alt = &u->alt[i];
    if (!s->alt) { printf("ERROR: no streaming endpoint\n"); return -1; }
    printf("stream: %s %dx%d %.4g fps, max frame %u B, payload %u B, alt %d (%s, %d B)\n", best->mjpg ? "mjpg" : "yuy2",
           best->w, best->h, 1e7 / s->ival, s->maxframe, s->maxpayload, s->alt->alt, s->alt->bulk ? "bulk" : "iso", s->alt->psize);
    return 0;
}

// ------------------------------------------------------------------ frame hand-over
#define NSLOT 8
typedef struct { uint8_t *d; size_t len, cap; int bad; double t_arr; } cframe;
static cframe g_slot[NSLOT];
static int g_freeq[NSLOT], g_nfree, g_readyq[NSLOT], g_nready, g_maxpend = 2;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv_ready = PTHREAD_COND_INITIALIZER, g_cv_turn = PTHREAD_COND_INITIALIZER;
static unsigned long g_take_seq, g_show_seq;
static unsigned long st_frames, st_bad, st_qdrop, st_decoded, st_decfail, st_shown, st_busy;
static double st_dec_s;
static int g_cur = -1, g_fid = -1;
static const uvc_stream *g_s;
static FILE *g_grab; static int g_grab_left; static const char *g_grab_dir;
static int g_measure, g_meas_left; static unsigned long g_meas_n;

static void frame_done(void) {
    cframe *c = &g_slot[g_cur];
    int ok = !c->bad && c->len > 0;
    if (ok && g_s->f->mjpg) ok = c->len > 4 && c->d[0] == 0xFF && c->d[1] == 0xD8;
    if (ok && !g_s->f->mjpg) ok = c->len == (size_t)g_s->f->w * g_s->f->h * 2;
    if (!ok) { if (c->len) st_bad++; c->len = 0; c->bad = 0; return; }
    st_frames++;
    c->t_arr = now_real_ms();                           // goggles wall clock when the frame finished arriving
    if (g_grab_dir) {                                   // grab mode: write the raw frame, no decode
        if (g_grab_left > 0) {
            char p[160]; snprintf(p, sizeof p, "%s/f%03lu.%s", g_grab_dir, st_frames, g_s->f->mjpg ? "jpg" : "yuy2");
            FILE *f = fopen(p, "wb");
            if (f) { fwrite(c->d, 1, c->len, f); fclose(f); }
            if (--g_grab_left == 0) g_stop = 1;
        }
        c->len = 0; return;
    }
    pthread_mutex_lock(&g_mu);
    if (g_nready >= g_maxpend) {                        // decoders are behind: drop the oldest
        g_freeq[g_nfree++] = g_readyq[0];
        memmove(g_readyq, g_readyq + 1, (size_t)(--g_nready) * sizeof g_readyq[0]);
        st_qdrop++;
    }
    g_readyq[g_nready++] = g_cur;
    g_cur = g_nfree ? g_freeq[--g_nfree] : -1;
    if (g_cur < 0) {                                    // cannot happen with NSLOT > queue + threads + 1
        g_cur = g_readyq[0];
        memmove(g_readyq, g_readyq + 1, (size_t)(--g_nready) * sizeof g_readyq[0]);
        st_qdrop++;
    }
    g_slot[g_cur].len = 0; g_slot[g_cur].bad = 0;
    pthread_cond_signal(&g_cv_ready);
    pthread_mutex_unlock(&g_mu);
}

// One UVC payload: header (length, flags) then picture bytes.
static void payload(const uint8_t *p, int n) {
    if (n < 2 || p[0] < 2 || p[0] > n) return;
    int flags = p[1], fid = flags & 1, hl = p[0];
    cframe *c = &g_slot[g_cur];
    if (g_fid >= 0 && fid != g_fid && c->len) { frame_done(); c = &g_slot[g_cur]; }   // end marker was lost
    g_fid = fid;
    if (flags & 0x40) c->bad = 1;
    int dl = n - hl;
    if (dl > 0) {
        if (c->len + (size_t)dl <= c->cap) { memcpy(c->d + c->len, p + hl, (size_t)dl); c->len += (size_t)dl; }
        else c->bad = 1;
    }
    if (flags & 2) { frame_done(); g_fid = -1; }
}

// ------------------------------------------------------------------ display (DJI renderer through OpenMAX IL)
#define INIT(p) do { memset(&(p), 0, sizeof(p)); (p).nSize = sizeof(p); (p).nVersion.s.nVersionMajor = 1; } while (0)
#define MAXBUF 16
typedef struct {
    OMX_HANDLETYPE h; int eye, stride, slice, nb;
    int pw, ph;             // picture size sent to this eye
    int tw, th;             // the eye's display timing when it started (0 = unknown)
    int si;                 // index into g_sz (pictures of one size are made once)
    pthread_mutex_t omx_mu; // one OpenMAX call at a time on this handle (workers, splash, timing check)
    OMX_BUFFERHEADERTYPE *freeb[MAXBUF]; int nfree;
    int state_done, error;
} rend;
static rend g_r[2]; static int g_nr, g_probing;
static pthread_mutex_t r_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t r_cv = PTHREAD_COND_INITIALIZER;

static OMX_ERRORTYPE on_event(OMX_HANDLETYPE h, OMX_PTR app, OMX_EVENTTYPE e, OMX_U32 d1, OMX_U32 d2, OMX_PTR data) {
    (void)h; (void)data; rend *r = app;
    pthread_mutex_lock(&r_mu);
    if (e == OMX_EventCmdComplete && d1 == OMX_CommandStateSet) r->state_done = (int)d2;
    if (e == OMX_EventError && d1 != (OMX_U32)OMX_ErrorHardware) r->error = (int)d1;   // ErrorHardware = DJI's 1 Hz stats tick
    pthread_cond_broadcast(&r_cv);
    pthread_mutex_unlock(&r_mu);
    return OMX_ErrorNone;
}
static OMX_ERRORTYPE on_empty(OMX_HANDLETYPE h, OMX_PTR app, OMX_BUFFERHEADERTYPE *b) {
    (void)h; rend *r = app;
    pthread_mutex_lock(&r_mu);
    if (r->nfree < MAXBUF) r->freeb[r->nfree++] = b;
    pthread_mutex_unlock(&r_mu);
    return OMX_ErrorNone;
}
static OMX_ERRORTYPE on_fill(OMX_HANDLETYPE h, OMX_PTR a, OMX_BUFFERHEADERTYPE *b) { (void)h; (void)a; (void)b; return OMX_ErrorNone; }
static OMX_CALLBACKTYPE g_cbs = { on_event, on_empty, on_fill };

static int wait_state(rend *r, int st, int ms) {
    struct timespec t; clock_gettime(CLOCK_REALTIME, &t);
    t.tv_sec += ms / 1000; t.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (t.tv_nsec >= 1000000000L) { t.tv_sec++; t.tv_nsec -= 1000000000L; }
    pthread_mutex_lock(&r_mu);
    while (r->state_done != st && !r->error) if (pthread_cond_timedwait(&r_cv, &r_mu, &t)) break;
    int ok = r->state_done == st;
    pthread_mutex_unlock(&r_mu);
    return ok;
}

// DJI's hardware layer must be initialised in our process before the renderer starts.
typedef struct { const char *path; void *attach; void *detach; } hal_entry_t;
extern int duss_hal_initialize(hal_entry_t *table);
extern int duss_hal_attach_disp(void);
extern int duss_hal_detach_disp(void);
static hal_entry_t g_hal_table[] = { { "/dev/dji_display", (void *)duss_hal_attach_disp, (void *)duss_hal_detach_disp }, { 0, 0, 0 } };

// The renderer's output size (OutputSize 0x0700001E): 0x0 before it starts, then the eye's
// display timing (1920x1080 left / 1280x720 right in the UI's timing, 1280x720 both in
// pass-through's "3D timing"). A picture larger than the timing is not shown and a smaller
// one is not scaled, so each eye gets a picture of its own timing's size.
static int get_out_size(rend *r, int *w, int *h) {
    OMX_FRAMESIZETYPE fs; INIT(fs); fs.nPortIndex = 0;
    pthread_mutex_lock(&r->omx_mu);
    OMX_ERRORTYPE e = OMX_GetConfig(r->h, (OMX_INDEXTYPE)0x0700001E, &fs);
    pthread_mutex_unlock(&r->omx_mu);
    if (e) return -1;
    *w = (int)fs.nWidth; *h = (int)fs.nHeight;
    return 0;
}

static int rend_open(rend *r, int eye, int w, int h, int fps) {
    memset(r, 0, sizeof *r); r->eye = eye; r->state_done = -1; r->pw = w; r->ph = h;
    pthread_mutex_init(&r->omx_mu, NULL);
    OMX_ERRORTYPE e = OMX_GetHandle(&r->h, (OMX_STRING)"OMX.dji.iv_renderer.yuv.liveview", r, &g_cbs);
    if (e || !r->h) { printf("ERROR: renderer GetHandle 0x%x\n", (unsigned)e); return -1; }
    OMX_PARAM_U32TYPE as; INIT(as); as.nPortIndex = 0; as.nU32 = (OMX_U32)eye;
    OMX_SetParameter(r->h, OMX_IndexParamActiveStream, &as);
    OMX_PARAM_PORTDEFINITIONTYPE pd; INIT(pd); pd.nPortIndex = 0;
    OMX_GetParameter(r->h, OMX_IndexParamPortDefinition, &pd);
    pd.format.video.nFrameWidth = (OMX_U32)w; pd.format.video.nFrameHeight = (OMX_U32)h;
    pd.format.video.nStride = w; pd.format.video.nSliceHeight = (OMX_U32)h;
    pd.format.video.eColorFormat = OMX_COLOR_FormatYUV420SemiPlanar;
    pd.format.video.xFramerate = (OMX_U32)fps << 16;
    e = OMX_SetParameter(r->h, OMX_IndexParamPortDefinition, &pd);
    INIT(pd); pd.nPortIndex = 0; OMX_GetParameter(r->h, OMX_IndexParamPortDefinition, &pd);
    r->stride = pd.format.video.nStride; r->slice = (int)pd.format.video.nSliceHeight;
    r->nb = pd.nBufferCountActual > MAXBUF ? MAXBUF : (int)pd.nBufferCountActual;
    if (!g_probing) printf("display eye %d: set 0x%x -> %ux%u stride %d slice %d, %d buffers of %u B\n", eye, (unsigned)e,
           (unsigned)pd.format.video.nFrameWidth, (unsigned)pd.format.video.nFrameHeight, r->stride, r->slice,
           r->nb, (unsigned)pd.nBufferSize);
    if ((size_t)r->stride * r->slice * 3 / 2 > pd.nBufferSize || r->stride < w || r->slice < h) { printf("ERROR: renderer buffer too small\n"); return -1; }
    OMX_SendCommand(r->h, OMX_CommandStateSet, OMX_StateIdle, NULL);
    OMX_BUFFERHEADERTYPE *bufs[MAXBUF];
    for (int i = 0; i < r->nb; i++) {
        e = OMX_AllocateBuffer(r->h, &bufs[i], 0, NULL, pd.nBufferSize);
        if (e) { printf("ERROR: AllocateBuffer %d: 0x%x\n", i, (unsigned)e); return -1; }
    }
    if (!wait_state(r, OMX_StateIdle, 5000)) { printf("ERROR: eye %d: no display plane (renderer error 0x%x). Something else holds it.\n", eye, (unsigned)r->error); return -1; }
    OMX_SendCommand(r->h, OMX_CommandStateSet, OMX_StateExecuting, NULL);
    if (!wait_state(r, OMX_StateExecuting, 5000)) { printf("ERROR: eye %d: renderer did not start (0x%x)\n", eye, (unsigned)r->error); return -1; }
    int tw = 0, th = 0;
    if (!get_out_size(r, &tw, &th) && tw > 0 && th > 0) { r->tw = tw; r->th = th; }
    if (!g_probing)
        printf("eye %d: display timing %dx%d, picture %dx%d%s\n", eye, r->tw, r->th, w, h,
               r->tw && (r->tw != w || r->th != h) ? " (MISMATCH: may not show)" : "");
    pthread_mutex_lock(&r_mu);
    for (int i = 0; i < r->nb; i++) r->freeb[r->nfree++] = bufs[i];
    pthread_mutex_unlock(&r_mu);
    return 0;
}

// Copy one NV12 picture (the eye's size) into a free renderer buffer and queue it.
static void rend_show(rend *r, const pic_img *p) {
    OMX_BUFFERHEADERTYPE *b = NULL;
    pthread_mutex_lock(&r_mu);
    if (r->nfree > 0) b = r->freeb[--r->nfree];
    pthread_mutex_unlock(&r_mu);
    if (!b) { __sync_fetch_and_add(&st_busy, 1); return; }
    uint8_t *dy = b->pBuffer, *duv = b->pBuffer + (size_t)r->stride * r->slice;
    for (int i = 0; i < p->h; i++) memcpy(dy + (size_t)i * r->stride, p->y + (size_t)i * p->stride, (size_t)p->w);
    for (int i = 0; i < p->h / 2; i++) memcpy(duv + (size_t)i * r->stride, p->uv + (size_t)i * p->stride, (size_t)p->w);
    b->nOffset = 0; b->nFilledLen = (OMX_U32)((size_t)r->stride * r->slice * 3 / 2); b->nFlags = 0;
    b->nTimeStamp = (OMX_TICKS)(now_s() * 1e6);
    pthread_mutex_lock(&r->omx_mu);
    OMX_ERRORTYPE e = OMX_EmptyThisBuffer(r->h, b);
    pthread_mutex_unlock(&r->omx_mu);
    if (e) { pthread_mutex_lock(&r_mu); r->freeb[r->nfree++] = b; pthread_mutex_unlock(&r_mu); }
}

// Learn each eye's display timing: a child process opens the renderer(s) at 1280x720, reads
// the output size once they run, reports it through a pipe and leaves (leaving the process
// releases the planes). Nothing is shown. Same method as goggles-display's sdrplay.
static int probe_sizes(int eye, int sz[2][2]) {
    int fd[2];
    memset(sz, 0, sizeof(int) * 4);
    if (pipe(fd)) return -1;
    pid_t p = fork();
    if (p < 0) { close(fd[0]); close(fd[1]); return -1; }
    if (p == 0) {
        close(fd[0]);
        int out[4] = { 0, 0, 0, 0 };
        g_probing = 1;
        duss_hal_initialize(g_hal_table);
        if (OMX_Init() == OMX_ErrorNone)
            for (int e = 0; e < 2; e++)
                if ((eye == 2 || eye == e) && rend_open(&g_r[e], e, 1280, 720, 60) == 0) { out[2 * e] = g_r[e].tw; out[2 * e + 1] = g_r[e].th; }
        if (write(fd[1], out, sizeof out) != (ssize_t)sizeof out) _exit(1);
        _exit(0);
    }
    close(fd[1]);
    struct pollfd pf = { fd[0], POLLIN, 0 };
    int out[4] = { 0, 0, 0, 0 }, ok = 0;
    if (poll(&pf, 1, 15000) > 0 && read(fd[0], out, sizeof out) == (ssize_t)sizeof out) ok = 1;
    close(fd[0]);
    if (!ok) kill(p, SIGKILL);
    waitpid(p, NULL, 0);
    for (int e = 0; e < 2; e++) { sz[e][0] = out[2 * e]; sz[e][1] = out[2 * e + 1]; }
    return ok ? 0 : -1;
}

// ------------------------------------------------------------------ scale to each eye
// The video plane does not scale: a smaller picture is placed unscaled in the middle, a larger
// one is not shown. So every picture is brought to its eye's timing size here.
static int g_sz[2][2], g_nsz;       // the distinct eye sizes in use

// One row, 2 samples -> 3 (x1.5): a, (a+2b)/3, (2b+c)/3. w even; writes w*3/2 bytes.
static void hrow15(const uint8_t *s, int w, uint8_t *d) {
    int i = 0, n = w / 2;
    const uint8x8_t k85 = vdup_n_u8(85), k171 = vdup_n_u8(171);
    for (; i + 16 <= n - 1; i += 16) {
        uint8x16x2_t ab = vld2q_u8(s + 2 * i);
        uint8x16_t a = ab.val[0], b = ab.val[1], c = vld2q_u8(s + 2 * i + 2).val[0];
        uint16x8_t lo = vmlal_u8(vmull_u8(vget_low_u8(a), k85), vget_low_u8(b), k171);
        uint16x8_t hi = vmlal_u8(vmull_u8(vget_high_u8(a), k85), vget_high_u8(b), k171);
        uint8x16x3_t o;
        o.val[0] = a;
        o.val[1] = vcombine_u8(vrshrn_n_u16(lo, 8), vrshrn_n_u16(hi, 8));
        lo = vmlal_u8(vmull_u8(vget_low_u8(b), k171), vget_low_u8(c), k85);
        hi = vmlal_u8(vmull_u8(vget_high_u8(b), k171), vget_high_u8(c), k85);
        o.val[2] = vcombine_u8(vrshrn_n_u16(lo, 8), vrshrn_n_u16(hi, 8));
        vst3q_u8(d + 3 * i, o);
    }
    for (; i < n; i++) {
        int a = s[2 * i], b = s[2 * i + 1], c = 2 * i + 2 < w ? s[2 * i + 2] : b;
        d[3 * i] = (uint8_t)a;
        d[3 * i + 1] = (uint8_t)((85 * a + 171 * b + 128) >> 8);
        d[3 * i + 2] = (uint8_t)((171 * b + 85 * c + 128) >> 8);
    }
}
// Same for a row of interleaved U,V pairs (wb = bytes in the row, a multiple of 4).
static void hrow15_uv(const uint8_t *s, int wb, uint8_t *d) {
    int n = wb / 4;
    for (int i = 0; i < n; i++) {
        const uint8_t *a = s + 4 * i, *b = a + 2, *c = i + 1 < n ? a + 4 : b;
        uint8_t *o = d + 6 * i;
        o[0] = a[0]; o[1] = a[1];
        o[2] = (uint8_t)((85 * a[0] + 171 * b[0] + 128) >> 8); o[3] = (uint8_t)((85 * a[1] + 171 * b[1] + 128) >> 8);
        o[4] = (uint8_t)((171 * b[0] + 85 * c[0] + 128) >> 8); o[5] = (uint8_t)((171 * b[1] + 85 * c[1] + 128) >> 8);
    }
}
static void vblend(const uint8_t *restrict p85, const uint8_t *restrict p171, uint8_t *restrict d, int n) {
    for (int i = 0; i < n; i++) d[i] = (uint8_t)((85 * p85[i] + 171 * p171[i] + 128) >> 8);
}
// Plane x1.5 both ways. w = bytes per source row, h = rows (even). tmp holds one output row.
static void scale15(const uint8_t *s, int sstride, int w, int h, uint8_t *d, int dstride, int uv, uint8_t *tmp) {
    int dw = w * 3 / 2;
#define HROW(src, dst) do { if (uv) hrow15_uv((src), w, (dst)); else hrow15((src), w, (dst)); } while (0)
    HROW(s, d);
    for (int g = 0; g < h / 2; g++) {
        uint8_t *d0 = d + (size_t)(3 * g) * dstride;
        HROW(s + (size_t)(2 * g + 1) * sstride, tmp);
        vblend(d0, tmp, d0 + dstride, dw);
        if (2 * g + 2 < h) {
            uint8_t *d3 = d0 + (size_t)3 * dstride;
            HROW(s + (size_t)(2 * g + 2) * sstride, d3);
            vblend(d3, tmp, d0 + (size_t)2 * dstride, dw);
        } else memcpy(d0 + (size_t)2 * dstride, tmp, (size_t)dw);
    }
#undef HROW
}
// Any other size: nearest neighbour into the largest centred rectangle of the same shape,
// black around it (never stretched). Slow path, only for the unusual modes.
static void scale_fit(const uint8_t *y, const uint8_t *uv, int w, int h, int sstride, uint8_t *py, uint8_t *puv, int pw, int ph) {
    int dw = pw, dh = (int)((long)pw * h / w);
    if (dh > ph) { dh = ph; dw = (int)((long)ph * w / h); }
    dw &= ~3; dh &= ~1;
    int ox = ((pw - dw) / 2) & ~1, oy = ((ph - dh) / 2) & ~1;
    memset(py, 16, (size_t)pw * ph); memset(puv, 128, (size_t)pw * ph / 2);
    for (int j = 0; j < dh; j++) {
        const uint8_t *sr = y + (size_t)((long)j * h / dh) * sstride; uint8_t *o = py + (size_t)(oy + j) * pw + ox;
        for (int i = 0; i < dw; i++) o[i] = sr[(long)i * w / dw];
    }
    for (int j = 0; j < dh / 2; j++) {
        const uint8_t *sr = uv + (size_t)((long)j * (h / 2) / (dh / 2)) * sstride; uint8_t *o = puv + (size_t)(oy / 2 + j) * pw + ox;
        for (int i = 0; i < dw / 2; i++) { int sx = (int)((long)i * (w / 2) / (dw / 2)) * 2; o[2 * i] = sr[sx]; o[2 * i + 1] = sr[sx + 1]; }
    }
}

// One eye-size picture made from a source picture: the source itself when the sizes match,
// x1.5 (720p to 1080p), or the fit-and-letterbox slow path. buf holds the scaled planes.
typedef struct { uint8_t *y, *uv; } planes;
static pic_img make_out(uint8_t *y, uint8_t *uv, int w, int h, int stride, int k, planes buf, uint8_t *tmp) {
    int pw = g_sz[k][0], ph = g_sz[k][1];
    pic_img o = { y, uv, w, h, stride };
    if (pw == w && ph == h) return o;
    if (w * 3 == pw * 2 && h * 3 == ph * 2) {
        scale15(y, stride, w, h, buf.y, pw, 0, tmp);
        scale15(uv, stride, w, h / 2, buf.uv, pw, 1, tmp);
    } else scale_fit(y, uv, w, h, stride, buf.y, buf.uv, pw, ph);
    o.y = buf.y; o.uv = buf.uv; o.w = pw; o.h = ph; o.stride = pw;
    return o;
}
static planes alloc_planes(int k) {
    size_t n = (size_t)g_sz[k][0] * g_sz[k][1];
    planes p = { malloc(n), malloc(n / 2) };
    if (!p.y || !p.uv) { printf("ERROR: out of memory\n"); _exit(5); }
    memset(p.y, 16, n); memset(p.uv, 128, n / 2);
    return p;
}

// ------------------------------------------------------------------ picture settings, menu, splash
static pthread_mutex_t g_pmu = PTHREAD_MUTEX_INITIALIZER;
static pic_set g_set; static pic_lut g_lut; static unsigned g_lut_gen;
static int g_menu_open, g_menu_row;
static double g_splash_t0, g_splash_end;     // monotonic s; g_splash_end 0 = no splash, no iris

static int open_input(const char *name) {
    for (int i = 0; i < 16; i++) {
        char p[32], n[64] = ""; snprintf(p, sizeof p, "/dev/input/event%d", i);
        int fd = open(p, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;
        if (ioctl(fd, EVIOCGNAME(sizeof n - 1), n) >= 0 && !strcmp(n, name)) return fd;
        close(fd);
    }
    return -1;
}

static void save_picture(void) {
    pthread_mutex_lock(&g_pmu); pic_set s = g_set; pthread_mutex_unlock(&g_pmu);
    if (pic_save(&s, PIC_FILE)) printf("ERROR: cannot write %s: %s\n", PIC_FILE, strerror(errno));
    else printf("picture saved: bright %d contrast %d sat %d wb %s\n", s.bright, s.contrast, s.sat, pic_wb_name(s.wb));
}

// Joystick: UP / DOWN open the menu and move between rows, LEFT / RIGHT change the value; the
// menu closes after 4 s without a key. Only omc_keys (the joystick directions) is grabbed:
// gpio_keys carries BACK, which the button daemon needs for the triple-tap that ends HDMI.
// The grab ends when the process exits.
static void jingle_preview(int tune);                          // the boot tune row plays its choice
static void *keys_thread(void *arg) {
    (void)arg;
    int fd = open_input("omc_keys");
    if (fd < 0) { printf("joystick (omc_keys) not found: no picture menu\n"); return NULL; }
    if (ioctl(fd, EVIOCGRAB, 1)) printf("note: joystick grab refused (%s): the hidden UI sees the keys too\n", strerror(errno));
    double last = 0; int dirty = 0;
    while (!g_stop) {
        int preview = -1;
        struct pollfd pf = { fd, POLLIN, 0 };
        if (poll(&pf, 1, 200) > 0) {
            struct input_event ev[16];
            ssize_t n = read(fd, ev, sizeof ev);
            for (int i = 0; n > 0 && i < n / (ssize_t)sizeof ev[0]; i++) {
                if (ev[i].type != EV_KEY || ev[i].value == 0) continue;      // press and auto-repeat
                int c = ev[i].code;
                if (c != KEY_UP && c != KEY_DOWN && c != KEY_LEFT && c != KEY_RIGHT) continue;
                pthread_mutex_lock(&g_pmu);
                if (c == KEY_UP || c == KEY_DOWN) {
                    if (!g_menu_open) { g_menu_open = 1; g_menu_row = 0; }
                    else g_menu_row = (g_menu_row + (c == KEY_DOWN ? 1 : MENU_ROWS - 1)) % MENU_ROWS;
                } else if (g_menu_open) {
                    pic_menu_step(&g_set, g_menu_row, c == KEY_RIGHT ? 1 : -1);
                    pic_build(&g_set, &g_lut); g_lut_gen++; dirty = 1;
                    if (g_menu_row == MENU_TUNE_ROW) preview = g_set.tune;
                }
                pthread_mutex_unlock(&g_pmu);
                last = now_s();
            }
        }
        if (preview > 0) jingle_preview(preview);
        if (g_menu_open && now_s() - last > 4.0) {
            pthread_mutex_lock(&g_pmu); g_menu_open = 0; pthread_mutex_unlock(&g_pmu);
            if (dirty) { save_picture(); dirty = 0; }
        }
    }
    if (dirty) save_picture();
    ioctl(fd, EVIOCGRAB, 0);
    close(fd);
    return NULL;
}

// Splash file (tools/make_splash.py): "SPL1", then u32 width, height, frame count, fps, then
// the frames as NV12 (width x height x 3/2 bytes each).
typedef struct { const uint8_t *base; size_t len; unsigned w, h, n, fps; } splash_file;
static splash_file g_spf;

static int splash_load(const char *path, splash_file *s) {
    memset(s, 0, sizeof *s);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) || st.st_size < 20) { close(fd); return -1; }
    void *m = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (m == MAP_FAILED) return -1;
    const uint8_t *b = m;
    unsigned w = rd32(b + 4), h = rd32(b + 8), n = rd32(b + 12), fps = rd32(b + 16);
    size_t fsz = (size_t)w * h * 3 / 2;
    if (memcmp(b, "SPL1", 4) || !w || !h || (w | h) & 1 || w > 3840 || h > 2160 || !n || !fps || fps > 120
        || 20 + fsz * n > (size_t)st.st_size) {
        printf("ERROR: %s is not a valid splash file: built-in splash used\n", path);
        munmap(m, (size_t)st.st_size);
        return -1;
    }
    s->base = b + 20; s->len = (size_t)st.st_size; s->w = w; s->h = h; s->n = n; s->fps = fps;
    return 0;
}

// Runs from start until g_splash_end; the decode workers drop camera frames meanwhile.
static void *splash_thread(void *arg) {
    (void)arg;
    planes buf[2]; pic_img img[2];
    uint8_t *tmp = malloc(3840 + 64);
    for (int k = 0; k < g_nsz; k++) buf[k] = alloc_planes(k);
    double frame = 1.0 / 60, next = now_s();
    while (!g_stop) {
        double t = now_s();
        if (t >= g_splash_end) break;
        t -= g_splash_t0;
        for (int k = 0; k < g_nsz; k++) {
            if (g_spf.base) {
                unsigned i = (unsigned)(t * g_spf.fps); if (i >= g_spf.n) i = g_spf.n - 1;
                uint8_t *y = (uint8_t *)g_spf.base + (size_t)i * g_spf.w * g_spf.h * 3 / 2, *uv = y + (size_t)g_spf.w * g_spf.h;
                img[k] = make_out(y, uv, (int)g_spf.w, (int)g_spf.h, (int)g_spf.w, k, buf[k], tmp);
            } else {
                img[k] = (pic_img){ buf[k].y, buf[k].uv, g_sz[k][0], g_sz[k][1], g_sz[k][0] };
                osd_splash(&img[k], t);
            }
        }
        for (int i = 0; i < g_nr; i++) rend_show(&g_r[i], &img[g_r[i].si]);
        next += frame;
        double s = next - now_s();
        if (s > 0) usleep((useconds_t)(s * 1e6)); else next = now_s();
    }
    return NULL;
}

// ------------------------------------------------------------------ decode workers
static void yuy2_to_nv12(const uint8_t *s, int w, int h, uint8_t *y, uint8_t *uv) {
    for (int j = 0; j < h; j++) {
        const uint8_t *p = s + (size_t)j * w * 2; uint8_t *o = y + (size_t)j * w;
        for (int i = 0; i < w; i++) o[i] = p[2 * i];
        if (!(j & 1)) {
            const uint8_t *q = j + 1 < h ? p + (size_t)w * 2 : p; uint8_t *c = uv + (size_t)(j / 2) * w;
            for (int i = 0; i < w; i += 2) {
                c[i] = (uint8_t)((p[2 * i + 1] + q[2 * i + 1] + 1) >> 1);
                c[i + 1] = (uint8_t)((p[2 * i + 3] + q[2 * i + 3] + 1) >> 1);
            }
        }
    }
}

// One decoded source picture to one picture per eye size: colour tables, scaling, iris, menu.
typedef struct { planes buf[2]; uint8_t *tmp; pic_lut lut; unsigned gen; } comp_ctx;
static void comp_init(comp_ctx *c, int w, int h) {
    memset(c, 0, sizeof *c); c->gen = ~0u; c->tmp = malloc(3840 + 64);
    for (int k = 0; k < g_nsz; k++) if (g_sz[k][0] != w || g_sz[k][1] != h) c->buf[k] = alloc_planes(k);
}
static void compose(comp_ctx *c, uint8_t *y, uint8_t *uv, int w, int h, int stride, double t, pic_img out[2]) {
    pthread_mutex_lock(&g_pmu);
    if (c->gen != g_lut_gen) { c->lut = g_lut; c->gen = g_lut_gen; }
    pic_set ms = g_set; int mrow = g_menu_open ? g_menu_row : -1;
    pthread_mutex_unlock(&g_pmu);
    // Colour first, at source size (decoder planes are the caller's own: in place is safe).
    pic_apply(&c->lut, y, uv, w, h, stride);
    // Every eye size from the corrected source before drawing on any of them: a direct picture
    // IS the source, and the menu drawn on it must not reach the scaled one.
    for (int k = 0; k < g_nsz; k++) out[k] = make_out(y, uv, w, h, stride, k, c->buf[k], c->tmp);
    double ti = t - g_splash_end;
    for (int k = 0; k < g_nsz; k++) {
        if (g_splash_end > 0 && ti < IRIS_S) osd_iris(&out[k], ti / IRIS_S);
        if (mrow >= 0) osd_menu(&out[k], &ms, mrow);
    }
}

// demo: no card. A moving test picture (full-range colour bars and a grey ramp, the way a
// capture card would send them) through the same path as play: splash, colour, scaling, menu,
// timing watch. For checking the display side over USB adb.
static int demo(double secs, int fps) {
    const int w = 1280, h = 720;
    uint8_t *y = malloc((size_t)w * h), *uv = malloc((size_t)w * h / 2);
    static const uint8_t bars[8][3] = {      // full-range Y, U, V: white yellow cyan green magenta red blue black
        { 255, 128, 128 }, { 226, 0, 149 }, { 179, 171, 0 }, { 150, 44, 21 }, { 105, 212, 235 }, { 76, 85, 255 }, { 29, 255, 107 }, { 0, 128, 128 } };
    comp_ctx cx; comp_init(&cx, w, h);
    double t0 = now_s(), t_tim = t0, comp_s = 0; unsigned long n = 0; int rc = 0;
    while (!g_stop && (secs <= 0 || now_s() - t0 < secs)) {
        double t = now_s();
        if (t < g_splash_end) { usleep(20000); continue; }
        for (int j = 0; j < h; j++) {
            uint8_t *r = y + (size_t)j * w;
            for (int i = 0; i < w; i++) r[i] = j < h * 2 / 3 ? bars[i * 8 / w][0] : (uint8_t)(i * 255 / (w - 1));
        }
        for (int j = 0; j < h / 2; j++) {
            uint8_t *c = uv + (size_t)j * w;
            for (int i = 0; i < w; i += 2) {
                int b = i * 8 / w, top = j < h / 3;
                c[i] = top ? bars[b][1] : 128; c[i + 1] = top ? bars[b][2] : 128;
            }
        }
        int bx = (int)(n * 8 % (unsigned long)(w - 32));           // a moving white block: motion check
        for (int j = h - 80; j < h - 48; j++) memset(y + (size_t)j * w + bx, 255, 32);
        pic_img out[2];
        double tc = now_s();
        compose(&cx, y, uv, w, h, w, t, out);
        comp_s += now_s() - tc;
        for (int i = 0; i < g_nr; i++) rend_show(&g_r[i], &out[g_r[i].si]);
        n++; st_shown++;
        if (t - t_tim >= 1.0) {
            t_tim = t;
            for (int i = 0; i < g_nr && !rc; i++) {
                int tw, th;
                if (g_r[i].tw && !get_out_size(&g_r[i], &tw, &th) && tw > 0 && th > 0 && (tw != g_r[i].tw || th != g_r[i].th)) {
                    printf("eye %d: display timing changed %dx%d -> %dx%d: restart\n", g_r[i].eye, g_r[i].tw, g_r[i].th, tw, th);
                    rc = 7;
                }
            }
            if (rc) break;
        }
        double s = t + 1.0 / fps - now_s();
        if (s > 0) usleep((useconds_t)(s * 1e6));
    }
    printf("demo: %lu pictures in %.1f s, display busy %lu, colour + scaling + overlay %.1f ms per picture\n",
           n, now_s() - t0, st_busy, n ? comp_s * 1e3 / (double)n : 0.0);
    return rc;
}

static unsigned long st_splashdrop;
static void *worker(void *arg) {
    (void)arg;
    jpg_dec jd; jpg_init(&jd);
    int w = g_s->f->w, h = g_s->f->h;
    uint8_t *ry = NULL, *ruv = NULL;
    if (!g_s->f->mjpg) { ry = malloc((size_t)w * h); ruv = malloc((size_t)w * h / 2); }
    comp_ctx cx; comp_init(&cx, w, h);
    for (;;) {
        pthread_mutex_lock(&g_mu);
        while (!g_nready && !g_stop) pthread_cond_wait(&g_cv_ready, &g_mu);
        if (g_stop) { pthread_mutex_unlock(&g_mu); break; }
        int si = g_readyq[0];
        memmove(g_readyq, g_readyq + 1, (size_t)(--g_nready) * sizeof g_readyq[0]);
        unsigned long seq = g_take_seq++;
        double tarr = g_slot[si].t_arr;
        pthread_mutex_unlock(&g_mu);

        double t0 = now_s();
        int skip = !g_measure && t0 < g_splash_end;     // splash on screen: drop the frame undecoded
        uint8_t *y = NULL, *uv = NULL; int stride = w, ok = !skip;
        if (skip) ;
        else if (g_s->f->mjpg) {
            ok = jpg_decode(&jd, g_slot[si].d, g_slot[si].len) == 0 && jd.w == w && jd.h == h;
            y = jd.y; uv = jd.uv; stride = jd.stride;
        } else { yuy2_to_nv12(g_slot[si].d, w, h, ry, ruv); y = ry; uv = ruv; }
        pic_img out[2];
        if (ok && !g_measure) compose(&cx, y, uv, w, h, stride, t0, out);   // measure reads the raw decoded frame
        double dt = now_s() - t0;

        if (g_measure) {                                // latency mode: log strip time + goggles times, no render
            double t_dec = now_real_ms();
            unsigned v = 0; int c[17];
            int good = ok && g_measure == 1 && read_strip16(y, stride, w, h, &v) == 0;
            if (ok && g_measure == 2) read_cells17(y, stride, w, h, c);
            pthread_mutex_lock(&g_mu);
            g_freeq[g_nfree++] = si;
            if (ok) st_decoded++; else st_decfail++;
            st_dec_s += dt;
            if (good) printf("M %u %.3f %.3f\n", v, tarr, t_dec);
            if (ok && g_measure == 2) {
                printf("R %.3f %.3f", tarr, t_dec);
                for (int i = 0; i < 17; i++) printf(" %d", c[i]);
                printf("\n");
            }
            if (g_meas_left && ++g_meas_n >= (unsigned long)g_meas_left) g_stop = 1;
            pthread_mutex_unlock(&g_mu);
            continue;
        }

        pthread_mutex_lock(&g_mu);
        g_freeq[g_nfree++] = si;
        while (g_show_seq != seq && !g_stop) pthread_cond_wait(&g_cv_turn, &g_mu);   // keep picture order
        if (ok) { st_dec_s += dt; st_decoded++; } else if (skip) st_splashdrop++; else st_decfail++;
        pthread_mutex_unlock(&g_mu);
        if (ok && !g_stop) {
            for (int i = 0; i < g_nr; i++) rend_show(&g_r[i], &out[g_r[i].si]);
            __sync_fetch_and_add(&st_shown, 1);
        }
        pthread_mutex_lock(&g_mu);
        g_show_seq++;
        pthread_cond_broadcast(&g_cv_turn);
        pthread_mutex_unlock(&g_mu);
    }
    return NULL;
}

// ------------------------------------------------------------------ capture loop
#define NURB 12
static int capture(uvc_dev *u, const uvc_stream *s, int quiet_stats) {
    struct usbdevfs_setinterface si = { (unsigned)u->vs_if, (unsigned)s->alt->alt };
    if (!s->alt->bulk && ioctl(u->fd, USBDEVFS_SETINTERFACE, &si) < 0) { printf("ERROR: set alt %d: %s\n", s->alt->alt, strerror(errno)); return 4; }
    int npkt = s->alt->bulk ? 0 : 32, psize = s->alt->psize;
    while (npkt > 4 && npkt * psize > 131072) npkt /= 2;
    int blen = s->alt->bulk ? (int)(s->maxpayload ? s->maxpayload : 65536) : npkt * psize;
    struct usbdevfs_urb *urb[NURB];
    for (int i = 0; i < NURB; i++) {
        size_t sz = sizeof(struct usbdevfs_urb) + (size_t)npkt * sizeof(struct usbdevfs_iso_packet_desc);
        urb[i] = calloc(1, sz);
        urb[i]->type = s->alt->bulk ? USBDEVFS_URB_TYPE_BULK : USBDEVFS_URB_TYPE_ISO;
        urb[i]->endpoint = (unsigned char)s->alt->ep;
        urb[i]->flags = s->alt->bulk ? 0 : USBDEVFS_URB_ISO_ASAP;
        urb[i]->buffer = malloc((size_t)blen); urb[i]->buffer_length = blen;
        urb[i]->number_of_packets = npkt;
        for (int k = 0; k < npkt; k++) urb[i]->iso_frame_desc[k].length = (unsigned)psize;
        if (ioctl(u->fd, USBDEVFS_SUBMITURB, urb[i]) < 0) { printf("ERROR: submit urb: %s\n", strerror(errno)); return 4; }
    }
    double t_stat = now_s(), t_last_frame = t_stat, t_timing = t_stat; unsigned long last_frames = 0, last_shown = 0;
    int rc = 0;
    while (!g_stop) {
        struct pollfd pf = { .fd = u->fd, .events = POLLOUT };
        int pr = poll(&pf, 1, 500);
        if (pr > 0 && (pf.revents & (POLLERR | POLLHUP | POLLNVAL)) && !(pf.revents & POLLOUT)) { rc = 6; break; }
        for (;;) {
            struct usbdevfs_urb *ub = NULL;
            if (ioctl(u->fd, USBDEVFS_REAPURBNDELAY, &ub) < 0) { if (errno == ENODEV) rc = 6; break; }
            if (!ub) break;
            const uint8_t *buf = ub->buffer;
            if (ub->type == USBDEVFS_URB_TYPE_ISO) {
                for (int k = 0; k < ub->number_of_packets; k++)
                    if (ub->iso_frame_desc[k].status == 0 && ub->iso_frame_desc[k].actual_length)
                        payload(buf + (size_t)k * psize, (int)ub->iso_frame_desc[k].actual_length);
            } else if (ub->status == 0 && ub->actual_length) payload(buf, ub->actual_length);
            if (g_stop) break;
            if (ioctl(u->fd, USBDEVFS_SUBMITURB, ub) < 0) { if (errno == ENODEV) rc = 6; g_stop = g_stop ? g_stop : (rc == 6); if (rc) break; }
        }
        if (rc) break;
        double t = now_s();
        if (t - t_timing >= 1.0) {
            // An eye whose display timing changed (pass-through, a wake in another mode) needs a
            // picture of the new size, set before its renderer starts: leave with 7, the
            // supervisor restarts the player at once.
            t_timing = t;
            for (int i = 0; i < g_nr && !rc; i++) {
                int tw, th;
                if (g_r[i].tw && !get_out_size(&g_r[i], &tw, &th) && tw > 0 && th > 0 && (tw != g_r[i].tw || th != g_r[i].th)) {
                    printf("eye %d: display timing changed %dx%d -> %dx%d: restart\n", g_r[i].eye, g_r[i].tw, g_r[i].th, tw, th);
                    rc = 7;
                }
            }
            if (rc) break;
        }
        if (st_frames != last_frames) t_last_frame = t;
        if (t - t_stat >= 5.0) {
            unsigned long fr = st_frames, sh = st_shown;
            if (!quiet_stats)
                printf("%.1f fps in, %.1f shown | bad %lu, late-dropped %lu, undecodable %lu, display busy %lu | decode %.1f ms\n",
                       (fr - last_frames) / (t - t_stat), (sh - last_shown) / (t - t_stat), st_bad, st_qdrop, st_decfail, st_busy,
                       st_decoded ? st_dec_s * 1000.0 / (double)st_decoded : 0.0);
            if (t - t_last_frame > 5.0) printf("no pictures from the card for %.0f s\n", t - t_last_frame);
            last_frames = fr; last_shown = sh; t_stat = t;
        }
    }
    for (int i = 0; i < NURB; i++) ioctl(u->fd, USBDEVFS_DISCARDURB, urb[i]);
    if (rc != 6 && !s->alt->bulk) { si.altsetting = 0; ioctl(u->fd, USBDEVFS_SETINTERFACE, &si); }
    if (st_splashdrop) printf("%lu frames dropped under the splash\n", st_splashdrop);
    return rc;
}

static int bench(const char *path, int n) {
    FILE *f = fopen(path, "rb");
    if (!f) { printf("ERROR: cannot open %s\n", path); return 1; }
    static uint8_t buf[4 << 20]; size_t len = fread(buf, 1, sizeof buf, f); fclose(f);
    jpg_dec jd; jpg_init(&jd);
    double t0 = now_s(); int rc = 0;
    for (int i = 0; i < n && !rc; i++) rc = jpg_decode(&jd, buf, len);
    double dt = (now_s() - t0) / n;
    if (rc) { printf("ERROR: decode failed: %s\n", jd.err); return 1; }
    printf("%dx%d sampling %dx%d, %zu B, %.2f ms per frame (%.0f fps on one core)\n", jd.w, jd.h, jd.hs, jd.vs, len, dt * 1000, 1 / dt);
    char out[200]; snprintf(out, sizeof out, "%s.nv12", path);
    if ((f = fopen(out, "wb"))) {
        for (int j = 0; j < jd.h; j++) fwrite(jd.y + (size_t)j * jd.stride, 1, (size_t)jd.w, f);
        for (int j = 0; j < jd.h / 2; j++) fwrite(jd.uv + (size_t)j * jd.stride, 1, (size_t)jd.w, f);
        fclose(f); printf("wrote %s\n", out);
    }
    return 0;
}

// Display side of play and demo: per-eye sizes, renderers, picture settings, splash, joystick.
static pthread_t g_th_keys, g_th_splash; static int g_keys, g_spl;

// ------------------------------------------------------------------ start-up jingle
// A 1-bit chiptune player for the goggles' piezo buzzer, PWM channel 1
// (/sys/class/pwm/pwmchip0/pwm1, the one DJI's test_buzzer drives). The way 1980s home
// computers and PC speakers made music: each tune is two square-wave voices (the note and an
// octave below) mixed down to one bit, so the buzzer is fully on only while both voices are
// high. The PWM runs a 50 kHz carrier at duty 0 or 100 %, switched 16000 times a second; the
// player thread sleeps until each switch at real-time priority, so it stays on time without
// keeping a core busy. Two voices on one bit give a fuller, louder sound than a plain tone.
//
// The menu's BOOT TUNE row picks tune 1..3, AUTO or OFF (saved with the picture settings) and
// plays a preview when changed. Tune N plays /data/local/tmp/g3/hdmi/tuneN.txt if present
// (jingle.txt also counts for tune 1), else its built-in notes: one "FREQ_HZ MS" pair per
// line (FREQ 0 = a rest, # starts a comment). -J 0 turns the tune off whatever the menu says.
#define BUZZ "/sys/class/pwm/pwmchip0/pwm1"
#define JINGLE_FILE "/data/local/tmp/g3/hdmi/jingle.txt"
#define JMAX 256
// Tune 1, CHIME (default): an 8-bit Easter egg, a few bars of a well-known tune at 1.35x (tempo and pitch),
// made with tools/rtttl2jingle.py --up 2 --ff 1.35 --gap-ms 18, the held A trilled A-B every
// 55 ms. About 3.4 s.
static const unsigned short jingle_egg[][2] = {
    { 3172, 88 }, { 0, 18 }, { 3560, 88 }, { 0, 18 }, { 4234, 88 }, { 0, 18 }, { 3172, 88 },
    { 0, 18 }, { 5334, 194 }, { 0, 18 }, { 0, 106 }, { 5334, 194 }, { 0, 18 }, { 0, 106 },
    { 4752, 55 }, { 5334, 55 }, { 4752, 55 }, { 5334, 55 }, { 4752, 55 }, { 5334, 55 },
    { 4752, 55 }, { 5334, 20 }, { 0, 18 }, { 0, 212 }, { 3172, 88 }, { 0, 18 }, { 3560, 88 },
    { 0, 18 }, { 4234, 88 }, { 0, 18 }, { 3172, 88 }, { 0, 18 }, { 4752, 194 }, { 0, 18 },
    { 0, 106 }, { 4752, 194 }, { 0, 18 }, { 0, 106 }, { 4234, 194 }, { 0, 18 }, { 4234, 88 },
    { 0, 18 }, { 3996, 88 }, { 0, 18 }, { 3560, 194 }, { 0, 18 } };
// Tune 2, PINK: the Pink Panther theme's first phrase to its final E, same 1.35x, the held
// A# and E trilled a whole step up every 55 ms. tools/rtttl2jingle.py --up 2 --ff 1.35
// --gap-ms 18. About 4.6 s.
static const unsigned short jingle_pink[][2] = {
    { 3360, 121 }, { 0, 18 }, { 3560, 121 }, { 0, 18 }, { 0, 417 }, { 3996, 121 }, { 0, 18 },
    { 4234, 121 }, { 0, 18 }, { 0, 417 }, { 3360, 121 }, { 0, 18 }, { 3560, 121 }, { 0, 18 },
    { 0, 69 }, { 3996, 121 }, { 0, 18 }, { 4234, 121 }, { 0, 18 }, { 0, 69 }, { 5651, 121 },
    { 0, 18 }, { 5334, 121 }, { 0, 18 }, { 0, 69 }, { 3360, 121 }, { 0, 18 }, { 3560, 121 },
    { 0, 18 }, { 0, 69 }, { 5334, 121 }, { 0, 18 }, { 5035, 55 }, { 5652, 55 }, { 5035, 55 },
    { 5652, 55 }, { 5035, 55 }, { 5652, 55 }, { 5035, 55 }, { 5652, 55 }, { 5035, 55 },
    { 5652, 43 }, { 0, 18 }, { 0, 278 }, { 4752, 51 }, { 0, 18 }, { 4234, 51 }, { 0, 18 },
    { 3560, 51 }, { 0, 18 }, { 3172, 51 }, { 0, 18 }, { 3560, 55 }, { 3996, 55 }, { 3560, 55 },
    { 3996, 55 }, { 3560, 55 }, { 3996, 55 }, { 3560, 55 }, { 3996, 55 }, { 3560, 55 },
    { 3996, 43 }, { 0, 18 } };
// Tune 3, WOO: a short "uwu" voice glide, measured from a sound effect clip ("ooh" sliding
// down, then the jump up into "woo") and played 25 % faster, three times back to back. Points
// are { time in 0.1 ms, voice pitch Hz }; the buzzer plays the pitch x6 and x3. Pitch 0 ends a
// glide (the previous pitch holds up to that point).
static const unsigned short jingle_woo[][2] = {
    { 0, 380 }, { 75, 380 }, { 150, 380 }, { 224, 380 }, { 299, 387 }, { 374, 380 }, { 449, 380 },
    { 524, 380 }, { 599, 374 }, { 673, 374 }, { 748, 374 }, { 823, 368 }, { 898, 368 },
    { 973, 368 }, { 1048, 368 }, { 1122, 368 }, { 1197, 368 }, { 1272, 361 }, { 1347, 361 },
    { 1422, 361 }, { 1497, 361 }, { 1571, 361 }, { 1646, 356 }, { 1721, 356 }, { 1796, 361 },
    { 1871, 361 }, { 1946, 361 }, { 2020, 361 }, { 2095, 361 }, { 2170, 361 }, { 2245, 361 },
    { 2320, 0 }, { 2470, 788 }, { 2545, 788 }, { 2620, 817 }, { 2694, 817 }, { 2769, 817 },
    { 2844, 817 }, { 2919, 817 }, { 2994, 817 }, { 3069, 817 }, { 3143, 848 }, { 3218, 848 },
    { 3293, 848 }, { 3368, 848 }, { 3443, 0 } };
#define WOO_TIMES 3
#define WOO_GAP_MS 400
static const struct { const unsigned short (*t)[2]; int n, glide; } jingle_tunes[PIC_TUNES] = {
    { jingle_egg, (int)(sizeof jingle_egg / sizeof jingle_egg[0]), 0 },
    { jingle_pink, (int)(sizeof jingle_pink / sizeof jingle_pink[0]), 0 },
    { jingle_woo, (int)(sizeof jingle_woo / sizeof jingle_woo[0]), 1 } };
// AUTO: CHIME on the first start after a boot, WOO after that (the marker is in RAM, so a
// reboot brings CHIME back once).
#define TUNE_PLAYED "/tmp/g3_tune_played"
static int boot_tune(int set) {
    if (set != PIC_TUNE_AUTO) return set;
    if (access(TUNE_PLAYED, F_OK) == 0) return 3;
    FILE *f = fopen(TUNE_PLAYED, "w"); if (f) fclose(f);
    return 1;
}
static int g_jingle = 1;
static const char *g_jfile;                                    // hdmiin jingle FILE: audition another
static int g_jbusy;                                            // a tune is playing (one at a time)
static pthread_t g_th_jingle; static int g_jin;
static int g_bz[3] = { -1, -1, -1 };                          // enable, period, duty_cycle
static void buzz_w(int i, unsigned long v) {
    char t[24]; int n = snprintf(t, sizeof t, "%lu", v);
    if (g_bz[i] >= 0 && pwrite(g_bz[i], t, (size_t)n, 0) < 0) { /* nothing to do */ }
}
static void buzz_open(void) {
    static const char *f[3] = { BUZZ "/enable", BUZZ "/period", BUZZ "/duty_cycle" };
    for (int i = 0; i < 3; i++) if (g_bz[i] < 0) g_bz[i] = open(f[i], O_WRONLY);
}
#define JRATE 16000                                             // 1-bit updates per second
#define JPER 20000                                              // PWM period, ns: 50 kHz carrier
static double g_jph[2], g_jat;                                  // voice phases, next update time
static int g_jon;
static void j_sleep_until(double t) {
    struct timespec ts; ts.tv_sec = (time_t)t; ts.tv_nsec = (long)((t - (double)ts.tv_sec) * 1e9);
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR) { }
}
// `n` updates of pitch `hz` (0 = silence) on two voices, hz x ma and hz x mb. The buzzer is on
// only while both voices are high; the PWM is written only when that changes.
static void j_run(double hz, double ma, double mb, long n) {
    for (long i = 0; i < n && !g_stop; i++) {
        int on = 0;
        if (hz > 0) {
            g_jph[0] += hz * ma / JRATE; g_jph[0] -= floor(g_jph[0]);
            g_jph[1] += hz * mb / JRATE; g_jph[1] -= floor(g_jph[1]);
            on = g_jph[0] < 0.5 && g_jph[1] < 0.5;
        }
        if (on != g_jon) { j_sleep_until(g_jat); buzz_w(2, on ? JPER : 0); g_jon = on; }
        g_jat += 1.0 / JRATE;
    }
}
static void j_notes(const unsigned short (*t)[2], int n) {           // the note and an octave below
    for (int i = 0; i < n && !g_stop; i++) j_run(t[i][0], 1.0, 0.5, (long)t[i][1] * JRATE / 1000);
}
static void j_glide(const unsigned short (*p)[2], int n) {           // the voice pitch x6 and x3
    for (int i = 0; i + 1 < n && !g_stop; i++) {
        long len = (long)(p[i + 1][0] - p[i][0]) * JRATE / 10000;
        for (long k = 0; k < len; k++) {
            double hz = p[i][1];
            if (hz > 0 && p[i + 1][1] > 0) hz += (p[i + 1][1] - hz) * (double)k / (double)len;
            j_run(hz, 6.0, 3.0, 1);
        }
    }
}
// arg: tune 1..PIC_TUNES, or 0 = the file g_jfile (hdmiin jingle FILE).
static void *jingle_thread(void *arg) {
    int tune = (int)(intptr_t)arg;
    if (__sync_lock_test_and_set(&g_jbusy, 1)) return NULL;       // another tune is playing
    static unsigned short t[JMAX][2]; int n = 0, glide = 0;
    char tpath[64]; snprintf(tpath, sizeof tpath, "/data/local/tmp/g3/hdmi/tune%d.txt", tune);
    FILE *f = tune == 0 ? fopen(g_jfile, "r") : fopen(tpath, "r");
    if (!f && tune == 1) f = fopen(JINGLE_FILE, "r");
    if (f) {
        char line[128];
        while (n < JMAX && fgets(line, sizeof line, f)) {
            unsigned hz, ms;
            if (line[0] == '#' || sscanf(line, "%u %u", &hz, &ms) != 2 || ms > 5000) continue;
            t[n][0] = (unsigned short)(hz > 20000 ? 0 : hz); t[n][1] = (unsigned short)ms; n++;
        }
        fclose(f);
    } else if (tune >= 1 && tune <= PIC_TUNES && jingle_tunes[tune - 1].t) {
        n = jingle_tunes[tune - 1].n; glide = jingle_tunes[tune - 1].glide;
        memcpy(t, jingle_tunes[tune - 1].t, (size_t)n * sizeof t[0]);
    }
    // real-time priority and a 1 us timer slack: a late switch smears the sound into static
    struct sched_param sp = { .sched_priority = 80 };
    pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
    prctl(PR_SET_TIMERSLACK, 1UL);
    if (access(BUZZ, F_OK) != 0) { FILE *e = fopen("/sys/class/pwm/pwmchip0/export", "w"); if (e) { fputs("1", e); fclose(e); } }
    buzz_open(); buzz_w(2, 0); buzz_w(1, JPER); buzz_w(0, 1);
    g_jph[0] = g_jph[1] = 0; g_jon = 0; g_jat = now_s() + 0.002;
    if (glide) for (int r = 0; r < WOO_TIMES && !g_stop; r++) {
        if (r) j_run(0, 0, 0, (long)WOO_GAP_MS * JRATE / 1000);
        j_glide((const unsigned short (*)[2])t, n);
    } else j_notes((const unsigned short (*)[2])t, n);
    buzz_w(2, 0); buzz_w(0, 0);
    __sync_lock_release(&g_jbusy);
    return NULL;
}
// The menu's preview: the chosen tune, unless one is already playing.
static void jingle_preview(int tune) {
    if (tune < 1 || tune > PIC_TUNES || g_jbusy) return;
    pthread_t th;
    if (pthread_create(&th, NULL, jingle_thread, (void *)(intptr_t)tune) == 0) pthread_detach(th);
}
// ------------------------------------------------------------------ eye timing
// Both eyes are switched to the input's own timing (720p in: 1280x720 on both; 1080p in:
// 1920x1080 on both), as the camera view does, so both eyes get the same unscaled picture.
// Side effect wanted: the UI planes (1920x1080, with the date/uptime readout) do not match a
// 720p timing and the kernel does not show them. The original timings are kept in a RAM file
// and put back by display_stop and by `hdmiin timing restore` (hdmi.sh, after any exit).
// Timing record: { u32 res, u32 fmt, u32 bitdepth } (DisplaySink::getTimingIndex).
#define RES_720P 1901u
#define RES_1080P 2011u
#define TIMING_ORIG "/tmp/hdmi/timing_orig"
extern int duss_hal_device_open(const char *name, void *param, void **obj);
extern int duss_hal_device_start(void *obj, void *param);
extern int duss_hal_display_open(void *obj, void **disp, int idx);
extern int duss_hal_display_close(void *obj, void **disp);
extern int duss_hal_display_timing_get(void *disp, void *t);
extern int duss_hal_display_timing_set(void *disp, void *t);
static void *g_dispdev;
static int g_hal_inited, g_timing = 1;                // -T 0: leave the eyes' timings alone
static int hal_init_once(void) {
    static int r;
    if (!g_hal_inited) { r = duss_hal_initialize(g_hal_table); g_hal_inited = 1; }
    return r;
}
static int timing_dev(void) {
    hal_init_once();
    if (g_dispdev) return 0;
    void *dummy = NULL;
    int r = duss_hal_device_open("/dev/dji_display", &dummy, &g_dispdev);
    if (r) { printf("timing: display device open failed %d\n", r); g_dispdev = NULL; return -1; }
    duss_hal_device_start(g_dispdev, NULL);                   // -1009 = already running: fine
    return 0;
}
// Set display d to res; *old gets what it was. 0 = ok.
static int timing_set(int d, uint32_t res, uint32_t *old) {
    if (timing_dev()) return -1;
    void *disp = NULL;
    int r = duss_hal_display_open(g_dispdev, &disp, d);
    if (r) { printf("timing: display %d open failed %d\n", d, r); return -1; }
    uint32_t t[16]; memset(t, 0, sizeof t);
    r = duss_hal_display_timing_get(disp, t);
    if (!r) {
        if (old) *old = t[0];
        if (t[0] != res) { uint32_t s[3] = { res, t[1], t[2] }; r = duss_hal_display_timing_set(disp, s); }
    }
    // Not closed: closing a display instance may switch that eye's output off. The process
    // exits soon after a restore, which releases it.
    return r;
}
static void timing_for_input(int w, int h) {
    uint32_t res = (w <= 1280 && h <= 720) ? RES_720P : RES_1080P, old[2] = { 0, 0 };
    int have = access(TIMING_ORIG, F_OK) == 0;              // a restart: the file holds the real originals
    for (int d = 0; d < 2; d++) {
        int r = timing_set(d, res, &old[d]);
        printf("eye %d: timing %u -> %u%s\n", d, old[d], res, r ? " FAILED" : "");
    }
    // A read of 0 (seen on the right eye just after boot): the stock timing, left 1080p, right 720p.
    if (!old[0]) old[0] = RES_1080P;
    if (!old[1]) old[1] = RES_720P;
    if (!have) {
        mkdir("/tmp/hdmi", 0755);
        FILE *f = fopen(TIMING_ORIG ".tmp", "w");
        if (f) { fprintf(f, "%u %u\n", old[0], old[1]); fclose(f); rename(TIMING_ORIG ".tmp", TIMING_ORIG); }
    }
}
static int timing_restore(void) {
    FILE *f = fopen(TIMING_ORIG, "r");
    if (!f) return 0;
    unsigned o[2] = { 0, 0 };
    int n = fscanf(f, "%u %u", &o[0], &o[1]); fclose(f);
    if (n != 2) { unlink(TIMING_ORIG); return 0; }
    int rc = 0;
    for (int d = 0; d < 2; d++) {
        int r = timing_set(d, o[d], NULL);
        printf("eye %d: timing back to %u%s\n", d, o[d], r ? " FAILED" : "");
        rc |= r;
    }
    if (!rc) unlink(TIMING_ORIG);
    return rc;
}

static int display_start(int eye, int ow, int oh, int rfps, int splash, int range, int iw, int ih) {
    // The timing switch runs in a child process of its own (as the stand-alone probe tool
    // did): this process's HAL and renderers start exactly as they did before the switch.
    if (!ow && g_timing) {
        pid_t c = fork();
        if (c == 0) { timing_for_input(iw, ih); fflush(stdout); _exit(0); }
        if (c > 0) waitpid(c, NULL, 0);
        usleep(200 * 1000);
    }
    // Picture size per eye: forced by -o, else each eye's display timing (probe).
    int sz[2][2] = { { 1920, 1080 }, { 1280, 720 } };       // the UI timing: fallback
    if (ow) { sz[0][0] = sz[1][0] = ow; sz[0][1] = sz[1][1] = oh; }
    else {
        int ps[2][2], pr = probe_sizes(eye, ps);
        printf("display timing: left %dx%d, right %dx%d%s\n", ps[0][0], ps[0][1], ps[1][0], ps[1][1], pr ? " (probe failed)" : "");
        for (int e = 0; e < 2; e++)
            if (ps[e][0] >= 64 && ps[e][1] >= 64 && ps[e][0] <= 3840 && ps[e][1] <= 2160 && !((ps[e][0] | ps[e][1]) & 1)) { sz[e][0] = ps[e][0]; sz[e][1] = ps[e][1]; }
            else if (eye == 2 || eye == e) printf("eye %d: timing unknown, using %dx%d\n", e, sz[e][0], sz[e][1]);
        usleep(300 * 1000);                         // let the kernel finish releasing the probe's planes
    }
    printf("duss_hal_initialize %d\n", hal_init_once());
    OMX_ERRORTYPE e = OMX_Init();
    if (e) { printf("ERROR: OMX_Init 0x%x\n", (unsigned)e); return 5; }
    for (int i = 0; i < (eye == 2 ? 2 : 1); i++) {
        int ev = eye == 2 ? i : eye;
        if (rend_open(&g_r[i], ev, sz[ev][0], sz[ev][1], rfps)) {
            if (i == 1) { printf("ERROR: right eye did not open: left eye only\n"); break; }
            return 5;
        }
        g_nr = i + 1;
    }
    for (int i = 0; i < g_nr; i++) {                // distinct sizes: each made once per frame
        int k = 0;
        while (k < g_nsz && (g_sz[k][0] != g_r[i].pw || g_sz[k][1] != g_r[i].ph)) k++;
        if (k == g_nsz) { g_sz[k][0] = g_r[i].pw; g_sz[k][1] = g_r[i].ph; g_nsz++; }
        g_r[i].si = k;
    }
    pic_defaults(&g_set); g_set.range = range;
    int have = pic_load(&g_set, PIC_FILE) == 0;
    pic_build(&g_set, &g_lut);
    printf("picture: range fix %s, bright %d contrast %d sat %d wb %s%s\n", range ? "on" : "off", g_set.bright,
           g_set.contrast, g_set.sat, pic_wb_name(g_set.wb), have ? "" : " (defaults)");
    if (splash) {
        double dur = SPLASH_S;
        if (splash_load(SPLASH_FILE, &g_spf) == 0) {
            dur = (double)g_spf.n / g_spf.fps;
            if (dur > 4) dur = 4;
            printf("splash: %s, %ux%u, %u frames at %u/s\n", SPLASH_FILE, g_spf.w, g_spf.h, g_spf.n, g_spf.fps);
        }
        g_splash_t0 = now_s(); g_splash_end = g_splash_t0 + dur;
        g_spl = pthread_create(&g_th_splash, NULL, splash_thread, NULL) == 0;
        int bt = g_jingle ? boot_tune(g_set.tune) : 0;
        if (bt) { printf("boot tune: %s%s\n", pic_tune_name(bt), g_set.tune == PIC_TUNE_AUTO ? " (auto)" : "");
                  g_jin = pthread_create(&g_th_jingle, NULL, jingle_thread, (void *)(intptr_t)bt) == 0; }
    }
    g_keys = pthread_create(&g_th_keys, NULL, keys_thread, NULL) == 0;
    return 0;
}
static void display_stop(int restore) {
    if (g_spl) pthread_join(g_th_splash, NULL);
    if (g_jin) pthread_join(g_th_jingle, NULL);
    for (int i = 0; i < 100 && g_jbusy; i++) usleep(20000);      // a menu preview ends with g_stop
    if (g_keys) pthread_join(g_th_keys, NULL);       // saves unsaved menu changes
    if (restore && access(TIMING_ORIG, F_OK) == 0) {  // not on exit 7: the restart sets it again
        fflush(stdout);
        pid_t c = fork();                               // a clean process, like the tool that was tested
        if (c == 0) { execl("/proc/self/exe", "hdmiin", "timing", "restore", (char *)NULL); _exit(127); }
        if (c > 0) waitpid(c, NULL, 0);
    }
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc < 2) { fprintf(stderr, "usage: hdmiin list | grab N DIR [opts] | play [opts] | demo [SECONDS] [opts] | measure [N] [opts] | flip [N] [opts] | bench FILE.jpg [N] | jingle [1|2|3|FILE] | timing restore | clock\n"); return 2; }
    const char *cmd = argv[1];
    if (!strcmp(cmd, "bench")) return argc < 3 ? 2 : bench(argv[2], argc > 3 ? atoi(argv[3]) : 60);
    if (!strcmp(cmd, "jingle")) {                         // jingle [1|2|3|FILE]: play a tune alone
        int k = argc > 2 ? atoi(argv[2]) : 1;
        if (argc > 2 && (k < 1 || k > PIC_TUNES)) { g_jfile = argv[2]; k = 0; }
        jingle_thread((void *)(intptr_t)k); return 0;
    }
    if (!strcmp(cmd, "timing")) {                         // timing restore: put the eyes' original timings back
        if (argc > 2 && !strcmp(argv[2], "restore")) return timing_restore() ? 5 : 0;
        if (argc > 3) { uint32_t o; int r = timing_set(atoi(argv[2]), (uint32_t)atoi(argv[3]), &o); printf("eye %s: %u -> %s%s\n", argv[2], o, argv[3], r ? " FAILED" : ""); return r ? 5 : 0; }
        return 2;
    }
    if (!strcmp(cmd, "clock")) {                          // fork-free clock echo for PC offset sync: read a byte, print CLOCK_REALTIME ns
        setvbuf(stdout, NULL, _IONBF, 0); char c;
        while (read(0, &c, 1) == 1) { struct timespec t; clock_gettime(CLOCK_REALTIME, &t); printf("T%lld\n", (long long)t.tv_sec * 1000000000LL + t.tv_nsec); }
        return 0;
    }
    int w = 1280, h = 720, mjpg = 1, eye = 2, nthr = 3, ai = 2, ow = 0, oh = 0, splash = 1, range = 1; double fps = 60;
    if (!strcmp(cmd, "grab")) { if (argc < 4) return 2; g_grab_left = atoi(argv[2]); g_grab_dir = argv[3]; ai = 4; }
    if (!strcmp(cmd, "measure") || !strcmp(cmd, "flip")) {
        g_measure = cmd[0] == 'f' ? 2 : 1;
        if (argc > 2 && argv[2][0] != '-') { g_meas_left = atoi(argv[2]); ai = 3; }
    }
    double demo_s = 20;
    if (!strcmp(cmd, "demo") && argc > 2 && argv[2][0] != '-') { demo_s = atof(argv[2]); ai = 3; }
    for (; ai + 1 < argc; ai += 2) {
        const char *o = argv[ai], *v = argv[ai + 1];
        if (!strcmp(o, "-s")) sscanf(v, "%dx%d", &w, &h);
        else if (!strcmp(o, "-r")) fps = atof(v);
        else if (!strcmp(o, "-f")) mjpg = strcmp(v, "yuy2") != 0;
        else if (!strcmp(o, "-e")) eye = atoi(v);
        else if (!strcmp(o, "-t")) nthr = atoi(v);
        else if (!strcmp(o, "-q")) g_maxpend = atoi(v);
        else if (!strcmp(o, "-o")) { if (sscanf(v, "%dx%d", &ow, &oh) != 2 || ow < 64 || oh < 64 || ow > 3840 || oh > 2160 || (ow | oh) & 1) return 2; }
        else if (!strcmp(o, "-S")) splash = atoi(v) != 0;
        else if (!strcmp(o, "-R")) range = atoi(v) != 0;
        else if (!strcmp(o, "-T")) g_timing = atoi(v) != 0;
        else if (!strcmp(o, "-J")) g_jingle = atoi(v) != 0;
    }
    if (eye < 0 || eye > 2) return 2;
    if (nthr < 1) nthr = 1; if (nthr > 4) nthr = 4;
    if (g_maxpend < 1) g_maxpend = 1; if (g_maxpend > NSLOT - nthr - 2) g_maxpend = NSLOT - nthr - 2;

    struct sigaction sa; memset(&sa, 0, sizeof sa); sa.sa_handler = on_sig;     // no SA_RESTART: wake the loop
    sigaction(SIGTERM, &sa, NULL); sigaction(SIGINT, &sa, NULL); sigaction(SIGHUP, &sa, NULL);
    if (!strcmp(cmd, "demo")) {
        if (display_start(eye, ow, oh, 60, splash, range, 1280, 720)) return 5;
        int rc = demo(demo_s, 60);
        g_stop = 1;
        display_stop(rc != 7);
        printf("stopped (%s)\n", rc == 7 ? "display timing changed" : "done");
        fflush(stdout);
        _exit(rc);
    }
    uvc_dev u; memset(&u, 0, sizeof u);
    if (uvc_open(&u) < 0) { printf("ERROR: no USB video capture card found (is the port in host mode?)\n"); return 3; }
    if (!strcmp(cmd, "list")) { uvc_list(&u); return 0; }
    if (strcmp(cmd, "play") && strcmp(cmd, "grab") && strcmp(cmd, "measure") && strcmp(cmd, "flip")) return 2;

    uvc_stream s; memset(&s, 0, sizeof s);
    if (uvc_negotiate(&u, mjpg, w, h, fps, &s) < 0) return 4;
    g_s = &s;
    size_t cap = s.maxframe > (size_t)w * h * 2 ? s.maxframe : (size_t)w * h * 2;
    for (int i = 0; i < NSLOT; i++) { g_slot[i].d = malloc(cap); g_slot[i].cap = cap; if (i) g_freeq[g_nfree++] = i; }
    g_cur = 0;

    pthread_t th[4]; int started = 0;
    if (!g_grab_dir && !g_measure && display_start(eye, ow, oh, (int)(1e7 / s.ival + 0.5), splash, range, w, h)) return 5;
    if (!g_grab_dir)                                    // play and measure both decode with workers
        for (; started < nthr; started++) pthread_create(&th[started], NULL, worker, NULL);
    int rc = capture(&u, &s, g_grab_dir != NULL || g_measure);
    g_stop = 1;
    pthread_mutex_lock(&g_mu); pthread_cond_broadcast(&g_cv_ready); pthread_cond_broadcast(&g_cv_turn); pthread_mutex_unlock(&g_mu);
    for (int i = 0; i < started; i++) pthread_join(th[i], NULL);
    display_stop(rc != 7 && !g_grab_dir && !g_measure);
    printf("stopped (%s): %lu frames in, %lu shown\n", rc == 6 ? "card unplugged" : rc == 7 ? "display timing changed" : rc ? "error" : "signal", st_frames, st_shown);
    fflush(stdout);
    _exit(rc);      // leaving the process releases the display plane; the renderer's own teardown can hang
}
