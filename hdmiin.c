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
//   hdmiin bench FILE.jpg [N]           decode one saved frame N times, print the speed
// opts: -s WxH (default 1280x720)  -r fps (default 60)  -f mjpg|yuy2 (default mjpg)
//       -e 0|1|2  eye: 0 = vop0 (default), 1 = vop1, 2 = both   -t N decode threads (default 3)
//       -q N  frames allowed to wait for decode before the oldest is dropped (default 2)
//       -o WxH  panel size the picture is scaled to (default 1920x1080)
// Exit: 0 stopped by signal, 2 usage, 3 no card, 4 card refused the format, 5 display failed,
//       6 card unplugged.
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
#include <time.h>
#include <unistd.h>
#include <linux/usbdevice_fs.h>
#include <arm_neon.h>
#include "OMX_Core.h"
#include "OMX_Component.h"
#include "jpgdec.h"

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
    OMX_BUFFERHEADERTYPE *freeb[MAXBUF]; int nfree;
    int state_done, error;
} rend;
static rend g_r[2]; static int g_nr;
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

static int rend_open(rend *r, int eye, int w, int h, int fps) {
    memset(r, 0, sizeof *r); r->eye = eye; r->state_done = -1;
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
    printf("display eye %d: set 0x%x -> %ux%u stride %d slice %d, %d buffers of %u B\n", eye, (unsigned)e,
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
    pthread_mutex_lock(&r_mu);
    for (int i = 0; i < r->nb; i++) r->freeb[r->nfree++] = bufs[i];
    pthread_mutex_unlock(&r_mu);
    return 0;
}

// Copy one NV12 picture into a free renderer buffer and queue it.
static void rend_show(rend *r, const uint8_t *y, const uint8_t *uv, int w, int h, int sstride) {
    OMX_BUFFERHEADERTYPE *b = NULL;
    pthread_mutex_lock(&r_mu);
    if (r->nfree > 0) b = r->freeb[--r->nfree];
    pthread_mutex_unlock(&r_mu);
    if (!b) { __sync_fetch_and_add(&st_busy, 1); return; }
    uint8_t *dy = b->pBuffer, *duv = b->pBuffer + (size_t)r->stride * r->slice;
    for (int i = 0; i < h; i++) memcpy(dy + (size_t)i * r->stride, y + (size_t)i * sstride, (size_t)w);
    for (int i = 0; i < h / 2; i++) memcpy(duv + (size_t)i * r->stride, uv + (size_t)i * sstride, (size_t)w);
    b->nOffset = 0; b->nFilledLen = (OMX_U32)((size_t)r->stride * r->slice * 3 / 2); b->nFlags = 0;
    b->nTimeStamp = (OMX_TICKS)(now_s() * 1e6);
    if (OMX_EmptyThisBuffer(r->h, b)) {
        pthread_mutex_lock(&r_mu); r->freeb[r->nfree++] = b; pthread_mutex_unlock(&r_mu);
    }
}

// ------------------------------------------------------------------ scale to the panel
// The video plane has no hardware scaler in the UI's 1920x1080 timing: a smaller picture is
// placed unscaled in the middle. So every picture is brought to the panel size here.
static int g_pw = 1920, g_ph = 1080;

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
static void scale_fit(const uint8_t *y, const uint8_t *uv, int w, int h, int sstride, uint8_t *py, uint8_t *puv) {
    int dw = g_pw, dh = (int)((long)g_pw * h / w);
    if (dh > g_ph) { dh = g_ph; dw = (int)((long)g_ph * w / h); }
    dw &= ~3; dh &= ~1;
    int ox = ((g_pw - dw) / 2) & ~1, oy = ((g_ph - dh) / 2) & ~1;
    memset(py, 16, (size_t)g_pw * g_ph); memset(puv, 128, (size_t)g_pw * g_ph / 2);
    for (int j = 0; j < dh; j++) {
        const uint8_t *sr = y + (size_t)((long)j * h / dh) * sstride; uint8_t *o = py + (size_t)(oy + j) * g_pw + ox;
        for (int i = 0; i < dw; i++) o[i] = sr[(long)i * w / dw];
    }
    for (int j = 0; j < dh / 2; j++) {
        const uint8_t *sr = uv + (size_t)((long)j * (h / 2) / (dh / 2)) * sstride; uint8_t *o = puv + (size_t)(oy / 2 + j) * g_pw + ox;
        for (int i = 0; i < dw / 2; i++) { int sx = (int)((long)i * (w / 2) / (dw / 2)) * 2; o[2 * i] = sr[sx]; o[2 * i + 1] = sr[sx + 1]; }
    }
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

static void *worker(void *arg) {
    (void)arg;
    jpg_dec jd; jpg_init(&jd);
    int w = g_s->f->w, h = g_s->f->h;
    uint8_t *ry = NULL, *ruv = NULL;
    if (!g_s->f->mjpg) { ry = malloc((size_t)w * h); ruv = malloc((size_t)w * h / 2); }
    int direct = w == g_pw && h == g_ph, x15 = w * 3 == g_pw * 2 && h * 3 == g_ph * 2;
    uint8_t *py = NULL, *puv = NULL, *tmp = malloc((size_t)g_pw + 64);
    if (!direct) { py = malloc((size_t)g_pw * g_ph); puv = malloc((size_t)g_pw * g_ph / 2); }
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
        const uint8_t *y = NULL, *uv = NULL; int stride = w, ok = 1;
        if (g_s->f->mjpg) {
            ok = jpg_decode(&jd, g_slot[si].d, g_slot[si].len) == 0 && jd.w == w && jd.h == h;
            y = jd.y; uv = jd.uv; stride = jd.stride;
        } else { yuy2_to_nv12(g_slot[si].d, w, h, ry, ruv); y = ry; uv = ruv; }
        if (ok && !direct) {
            if (x15) {
                scale15(y, stride, w, h, py, g_pw, 0, tmp);
                scale15(uv, stride, w, h / 2, puv, g_pw, 1, tmp);
            } else scale_fit(y, uv, w, h, stride, py, puv);
            y = py; uv = puv; stride = g_pw;
        }
        double dt = now_s() - t0;

        if (g_measure) {                                // latency mode: log strip time + goggles times, no render
            double t_dec = now_real_ms();
            unsigned v = 0;
            int good = ok && read_strip16(y, stride, w, h, &v) == 0;
            pthread_mutex_lock(&g_mu);
            g_freeq[g_nfree++] = si;
            if (ok) st_decoded++; else st_decfail++;
            st_dec_s += dt;
            if (good) printf("M %u %.3f %.3f\n", v, tarr, t_dec);
            if (g_meas_left && ++g_meas_n >= (unsigned long)g_meas_left) g_stop = 1;
            pthread_mutex_unlock(&g_mu);
            continue;
        }

        pthread_mutex_lock(&g_mu);
        g_freeq[g_nfree++] = si;
        while (g_show_seq != seq && !g_stop) pthread_cond_wait(&g_cv_turn, &g_mu);   // keep picture order
        st_dec_s += dt;
        if (ok) st_decoded++; else st_decfail++;
        pthread_mutex_unlock(&g_mu);
        if (ok && !g_stop) {
            for (int i = 0; i < g_nr; i++) rend_show(&g_r[i], y, uv, g_pw, g_ph, stride);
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
    double t_stat = now_s(), t_last_frame = t_stat; unsigned long last_frames = 0, last_shown = 0;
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

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc < 2) { fprintf(stderr, "usage: hdmiin list | grab N DIR [opts] | play [opts] | measure [N] [opts] | bench FILE.jpg [N]\n"); return 2; }
    const char *cmd = argv[1];
    if (!strcmp(cmd, "bench")) return argc < 3 ? 2 : bench(argv[2], argc > 3 ? atoi(argv[3]) : 60);
    int w = 1280, h = 720, mjpg = 1, eye = 0, nthr = 3, ai = 2; double fps = 60;
    if (!strcmp(cmd, "grab")) { if (argc < 4) return 2; g_grab_left = atoi(argv[2]); g_grab_dir = argv[3]; ai = 4; }
    if (!strcmp(cmd, "measure")) { g_measure = 1; if (argc > 2 && argv[2][0] != '-') { g_meas_left = atoi(argv[2]); ai = 3; } }
    for (; ai + 1 < argc; ai += 2) {
        const char *o = argv[ai], *v = argv[ai + 1];
        if (!strcmp(o, "-s")) sscanf(v, "%dx%d", &w, &h);
        else if (!strcmp(o, "-r")) fps = atof(v);
        else if (!strcmp(o, "-f")) mjpg = strcmp(v, "yuy2") != 0;
        else if (!strcmp(o, "-e")) eye = atoi(v);
        else if (!strcmp(o, "-t")) nthr = atoi(v);
        else if (!strcmp(o, "-q")) g_maxpend = atoi(v);
        else if (!strcmp(o, "-o")) sscanf(v, "%dx%d", &g_pw, &g_ph);
    }
    if (nthr < 1) nthr = 1; if (nthr > 4) nthr = 4;
    if (g_maxpend < 1) g_maxpend = 1; if (g_maxpend > NSLOT - nthr - 2) g_maxpend = NSLOT - nthr - 2;

    uvc_dev u; memset(&u, 0, sizeof u);
    if (uvc_open(&u) < 0) { printf("ERROR: no USB video capture card found (is the port in host mode?)\n"); return 3; }
    if (!strcmp(cmd, "list")) { uvc_list(&u); return 0; }
    if (strcmp(cmd, "play") && strcmp(cmd, "grab") && strcmp(cmd, "measure")) return 2;

    struct sigaction sa; memset(&sa, 0, sizeof sa); sa.sa_handler = on_sig;     // no SA_RESTART: wake the loop
    sigaction(SIGTERM, &sa, NULL); sigaction(SIGINT, &sa, NULL); sigaction(SIGHUP, &sa, NULL);
    uvc_stream s; memset(&s, 0, sizeof s);
    if (uvc_negotiate(&u, mjpg, w, h, fps, &s) < 0) return 4;
    g_s = &s;
    size_t cap = s.maxframe > (size_t)w * h * 2 ? s.maxframe : (size_t)w * h * 2;
    for (int i = 0; i < NSLOT; i++) { g_slot[i].d = malloc(cap); g_slot[i].cap = cap; if (i) g_freeq[g_nfree++] = i; }
    g_cur = 0;

    pthread_t th[4]; int started = 0;
    if (!g_grab_dir && !g_measure) {
        printf("duss_hal_initialize %d\n", duss_hal_initialize(g_hal_table));
        OMX_ERRORTYPE e = OMX_Init();
        if (e) { printf("ERROR: OMX_Init 0x%x\n", (unsigned)e); return 5; }
        int rfps = (int)(1e7 / s.ival + 0.5);
        if (eye == 2) { if (rend_open(&g_r[0], 0, g_pw, g_ph, rfps) || rend_open(&g_r[1], 1, g_pw, g_ph, rfps)) return 5; g_nr = 2; }
        else { if (rend_open(&g_r[0], eye, g_pw, g_ph, rfps)) return 5; g_nr = 1; }
    }
    if (!g_grab_dir)                                    // play and measure both decode with workers
        for (; started < nthr; started++) pthread_create(&th[started], NULL, worker, NULL);
    int rc = capture(&u, &s, g_grab_dir != NULL || g_measure);
    g_stop = 1;
    pthread_mutex_lock(&g_mu); pthread_cond_broadcast(&g_cv_ready); pthread_cond_broadcast(&g_cv_turn); pthread_mutex_unlock(&g_mu);
    for (int i = 0; i < started; i++) pthread_join(th[i], NULL);
    printf("stopped (%s): %lu frames in, %lu shown\n", rc == 6 ? "card unplugged" : rc ? "error" : "signal", st_frames, st_shown);
    fflush(stdout);
    _exit(rc);      // leaving the process releases the display plane; the renderer's own teardown can hang
}
