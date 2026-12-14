// jpgdec — baseline JPEG (the kind UVC capture cards send as MJPEG) decoded straight to NV12.
// Own code, no library. One jpg_dec per thread; its output planes are reused between frames.
#ifndef JPGDEC_H
#define JPGDEC_H
#include <stddef.h>
#include <stdint.h>

#define JPG_FAST 9

typedef struct {
    uint16_t fast[1 << JPG_FAST];   // (length << 8) | symbol; 0 = code longer than JPG_FAST bits
    int32_t maxcode[18];            // largest code of each length, -1 = none
    int32_t delta[17];              // value index minus first code, per length
    uint8_t vals[256];
    int ok;
} jpg_htab;

typedef struct {
    // result of the last successful jpg_decode()
    uint8_t *y, *uv;        // Y plane; interleaved U,V plane (4:2:0)
    int w, h;               // picture size
    int stride;             // bytes per row of both planes (>= w, padded to whole blocks)
    int hs, vs;             // luma sampling of the source (2,1 = 4:2:2; 2,2 = 4:2:0; 1,1 = 4:4:4)
    const char *err;        // reason of the last failure
    // internal
    size_t ycap, uvcap;
    jpg_htab dc[4], ac[4];
    int16_t fac[4][1 << JPG_FAST];
    uint16_t q[4][80];
    int have_dht;
} jpg_dec;

void jpg_init(jpg_dec *d);
void jpg_free(jpg_dec *d);
// 0 = ok, -1 = failed (d->err says why). Truncated data gives a partly grey picture, not a crash.
int jpg_decode(jpg_dec *d, const uint8_t *data, size_t len);

#endif
