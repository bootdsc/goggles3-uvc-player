"""gpu_fractal.py: chrome Mandelbrot deep zoom, rendered live on this PC's GPU, streamed to the
Goggles 3 player (hdmiin net) over USB at 1920x1080, 100 fps.

Every frame is drawn here by a fragment shader, converted to NV12 on the GPU, encoded by NVENC
and sent the moment it is made (framing of goggles-hdmi-in/tools/stream.py). Nothing is stored
or played back on the goggles.

    python gpu_fractal.py --usb                 stream (net mode on the goggles must be on)
    python gpu_fractal.py --bench 300           render 300 frames flat out, write bench.png, no sending
"""
import argparse
import collections
import ctypes
import ctypes.wintypes as wt
import os
import shutil
import socket
import struct
import subprocess
import sys
import threading
import time

import numpy as np
from OpenGL import GL
from OpenGL.raw.GL.VERSION import GL_1_0 as rawgl

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)                                   # mandel_deep.py
sys.path.insert(0, os.path.join(HERE, "..", "tools"))      # stream.py (framing, USB address)
from stream import flv_frames, USB_IP  # noqa: E402

FFMPEG = os.environ.get("FFMPEG") or shutil.which("ffmpeg") or "ffmpeg"   # an NVENC-capable build
W, H = 1920, 1080          # --size changes these before the GL context is made
GL_RG = 0x8227


class PFD(ctypes.Structure):
    _fields_ = [(n, t) for n, t in (
        ("nSize", wt.WORD), ("nVersion", wt.WORD), ("dwFlags", wt.DWORD), ("iPixelType", wt.BYTE),
        ("cColorBits", wt.BYTE), ("cRedBits", wt.BYTE), ("cRedShift", wt.BYTE), ("cGreenBits", wt.BYTE),
        ("cGreenShift", wt.BYTE), ("cBlueBits", wt.BYTE), ("cBlueShift", wt.BYTE), ("cAlphaBits", wt.BYTE),
        ("cAlphaShift", wt.BYTE), ("cAccumBits", wt.BYTE), ("cAccumRedBits", wt.BYTE),
        ("cAccumGreenBits", wt.BYTE), ("cAccumBlueBits", wt.BYTE), ("cAccumAlphaBits", wt.BYTE),
        ("cDepthBits", wt.BYTE), ("cStencilBits", wt.BYTE), ("cAuxBuffers", wt.BYTE), ("iLayerType", wt.BYTE),
        ("bReserved", wt.BYTE), ("dwLayerMask", wt.DWORD), ("dwVisibleMask", wt.DWORD), ("dwDamageMask", wt.DWORD))]


def gl_context():
    """A hidden window and a plain WGL context, enough for offscreen rendering."""
    user32, gdi32, ogl = ctypes.WinDLL("user32"), ctypes.WinDLL("gdi32"), ctypes.WinDLL("opengl32")
    user32.CreateWindowExW.restype = wt.HWND
    user32.CreateWindowExW.argtypes = [wt.DWORD, wt.LPCWSTR, wt.LPCWSTR, wt.DWORD, ctypes.c_int, ctypes.c_int,
                                       ctypes.c_int, ctypes.c_int, wt.HWND, wt.HMENU, wt.HINSTANCE, wt.LPVOID]
    user32.GetDC.restype = wt.HDC
    user32.GetDC.argtypes = [wt.HWND]
    gdi32.ChoosePixelFormat.argtypes = [wt.HDC, ctypes.c_void_p]
    gdi32.SetPixelFormat.argtypes = [wt.HDC, ctypes.c_int, ctypes.c_void_p]
    ogl.wglCreateContext.restype = ctypes.c_void_p
    ogl.wglCreateContext.argtypes = [wt.HDC]
    ogl.wglMakeCurrent.argtypes = [wt.HDC, ctypes.c_void_p]
    hwnd = user32.CreateWindowExW(0, "STATIC", "gpu_fractal", 0x80000000, 0, 0, 16, 16, None, None, None, None)
    hdc = user32.GetDC(hwnd)
    pfd = PFD()
    pfd.nSize, pfd.nVersion, pfd.dwFlags, pfd.cColorBits = ctypes.sizeof(PFD), 1, 0x25, 32
    fmt = gdi32.ChoosePixelFormat(hdc, ctypes.byref(pfd))
    if not fmt or not gdi32.SetPixelFormat(hdc, fmt, ctypes.byref(pfd)):
        sys.exit("no pixel format")
    ctx = ogl.wglCreateContext(hdc)
    if not ctx or not ogl.wglMakeCurrent(hdc, ctx):
        sys.exit("no OpenGL context")
    return hwnd, hdc, ctx


VS = """#version 330
layout(location = 0) in vec2 pos;
void main() { gl_Position = vec4(pos, 0.0, 1.0); }
"""

FRACTAL = """#version 330
uniform vec2 res;
uniform float t;
out vec4 o;
vec3 pal(float x) { return 0.5 + 0.5 * cos(6.2831853 * (x + vec3(0.0, 0.33, 0.67))); }
vec3 env(vec3 r, float hue) {               // chrome: what the surface reflects
    float h = r.y * 0.8 + r.z * 0.6;
    vec3 sky = mix(vec3(1.0), pal(hue), 0.45) * (0.65 + 0.35 * h);
    vec3 gnd = pal(hue + 0.5) * (0.18 + 0.25 * max(h + 1.0, 0.0));
    vec3 c = h > 0.0 ? sky : gnd;
    c += vec3(1.0) * exp(-abs(h) * 28.0) * 0.9;
    float a = atan(r.x, r.y);
    c += vec3(1.0) * pow(max(0.0, cos(a * 4.0 + t * 1.7)), 60.0) * 0.8;
    return c;
}
void main() {
    const vec2 C0 = vec2(-0.743643887, 0.131825904);      // Seahorse Valley
    float zt = 0.5 - 0.5 * cos(t * 6.2831853 / 48.0);     // zoom in and back out every 48 s
    float scale = exp(mix(log(1.6), log(6e-4), zt));
    float ang = 0.05 * t;
    vec2 p = (2.0 * gl_FragCoord.xy - res) / res.y;
    p = mat2(cos(ang), sin(ang), -sin(ang), cos(ang)) * p;
    vec2 c = C0 + p * scale;
    float q = (c.x - 0.25) * (c.x - 0.25) + c.y * c.y;
    bool inside = q * (q + (c.x - 0.25)) < 0.25 * c.y * c.y || (c.x + 1.0) * (c.x + 1.0) + c.y * c.y < 0.0625;
    vec2 z = c, dz = vec2(1.0, 0.0);
    float invS = 1.0, ls = 0.0, m2 = 0.0;
    int i = 0;
    const int N = 500;
    if (!inside) {
        for (i = 0; i < N; i++) {
            dz = 2.0 * vec2(z.x * dz.x - z.y * dz.y, z.x * dz.y + z.y * dz.x) + vec2(invS, 0.0);
            z = vec2(z.x * z.x - z.y * z.y, 2.0 * z.x * z.y) + c;
            m2 = dot(z, z);
            if (m2 > 1e4) break;
            if (dot(dz, dz) > 1e20) { dz *= 1e-10; invS *= 1e-10; ls += 23.02585; }
        }
    }
    float hue = 0.06 * t;
    vec3 col;
    if (inside || i >= N) {
        col = pal(hue + 0.6) * 0.07;
    } else {
        float mu = float(i) + 1.0 - log2(0.5 * log2(m2));
        vec2 u = normalize(vec2(z.x * dz.x + z.y * dz.y, z.y * dz.x - z.x * dz.y));
        vec3 n = normalize(vec3(u, 1.1));
        vec3 r = reflect(vec3(0.0, 0.0, -1.0), n);
        vec3 ch = env(r, hue + 0.015 * mu);
        vec3 tint = pal(hue + 0.035 * mu);
        col = mix(ch, ch * tint * 1.6, 0.45);
        float d = exp(log(sqrt(m2) * 0.5 * log(m2)) - log(length(dz)) - ls) / (2.0 * scale / res.y);
        col *= 0.55 + 0.45 * smoothstep(0.0, 2.0, d);
        col += tint * exp(-d * 0.6) * 0.5;
    }
    o = vec4(clamp(col, 0.0, 1.0), 1.0);
}
"""

TO_Y = """#version 330
uniform sampler2D img;
uniform vec2 res;
out float y;
void main() {
    vec3 c = texture(img, vec2(gl_FragCoord.x / res.x, 1.0 - gl_FragCoord.y / res.y)).rgb;
    y = (16.0 + 219.0 * dot(c, vec3(0.299, 0.587, 0.114))) / 255.0;
}
"""

TO_UV = """#version 330
uniform sampler2D img;
uniform vec2 res;
out vec2 cbcr;
void main() {
    vec3 c = texture(img, vec2(gl_FragCoord.x / res.x, 1.0 - gl_FragCoord.y / res.y)).rgb;
    float yy = dot(c, vec3(0.299, 0.587, 0.114));
    cbcr = vec2(128.0 + 224.0 * 0.5643 * (c.b - yy), 128.0 + 224.0 * 0.7133 * (c.r - yy)) / 255.0;
}
"""


def program(fs):
    def sh(src, kind):
        s = GL.glCreateShader(kind)
        GL.glShaderSource(s, src)
        GL.glCompileShader(s)
        if not GL.glGetShaderiv(s, GL.GL_COMPILE_STATUS):
            sys.exit("shader: " + GL.glGetShaderInfoLog(s).decode(errors="replace"))
        return s
    p = GL.glCreateProgram()
    GL.glAttachShader(p, sh(VS, GL.GL_VERTEX_SHADER))
    GL.glAttachShader(p, sh(fs, GL.GL_FRAGMENT_SHADER))
    GL.glLinkProgram(p)
    if not GL.glGetProgramiv(p, GL.GL_LINK_STATUS):
        sys.exit("link: " + GL.glGetProgramInfoLog(p).decode(errors="replace"))
    return p


def target(w, h, ifmt, fmt):
    tex = GL.glGenTextures(1)
    GL.glBindTexture(GL.GL_TEXTURE_2D, tex)
    GL.glTexImage2D(GL.GL_TEXTURE_2D, 0, ifmt, w, h, 0, fmt, GL.GL_UNSIGNED_BYTE, None)
    for k in (GL.GL_TEXTURE_MIN_FILTER, GL.GL_TEXTURE_MAG_FILTER):
        GL.glTexParameteri(GL.GL_TEXTURE_2D, k, GL.GL_LINEAR)
    for k in (GL.GL_TEXTURE_WRAP_S, GL.GL_TEXTURE_WRAP_T):
        GL.glTexParameteri(GL.GL_TEXTURE_2D, k, GL.GL_CLAMP_TO_EDGE)
    fbo = GL.glGenFramebuffers(1)
    GL.glBindFramebuffer(GL.GL_FRAMEBUFFER, fbo)
    GL.glFramebufferTexture2D(GL.GL_FRAMEBUFFER, GL.GL_COLOR_ATTACHMENT0, GL.GL_TEXTURE_2D, tex, 0)
    if GL.glCheckFramebufferStatus(GL.GL_FRAMEBUFFER) != GL.GL_FRAMEBUFFER_COMPLETE:
        sys.exit("framebuffer incomplete")
    return tex, fbo


PATTERN = "broccoli"           # --pattern
PATTERNS = {"broccoli": lambda: FRACTAL,
            "carpet": lambda: open(os.path.join(HERE, "carpet_shader.glsl"), encoding="utf-8").read(),
            "mandel": lambda: __import__("mandel_deep").glsl(),       # deepzoom/mandel_deep.py
            "motion": lambda: open(os.path.join(HERE, "motion_shader.glsl"), encoding="utf-8").read()}


class Renderer:
    def __init__(self):
        self.win = gl_context()
        self.gpu = GL.glGetString(GL.GL_RENDERER).decode(errors="replace")
        vao = GL.glGenVertexArrays(1)
        GL.glBindVertexArray(vao)
        vbo = GL.glGenBuffers(1)
        GL.glBindBuffer(GL.GL_ARRAY_BUFFER, vbo)
        quad = np.array([-1, -1, 1, -1, -1, 1, 1, 1], dtype=np.float32)
        GL.glBufferData(GL.GL_ARRAY_BUFFER, quad.nbytes, quad, GL.GL_STATIC_DRAW)
        GL.glVertexAttribPointer(0, 2, GL.GL_FLOAT, False, 0, None)
        GL.glEnableVertexAttribArray(0)
        self.pf, self.py, self.puv = program(PATTERNS[PATTERN]()), program(TO_Y), program(TO_UV)
        self.img, self.fimg = target(W, H, GL.GL_RGBA8, GL.GL_RGBA)
        self.ytex, self.fy = target(W, H, GL.GL_R8, GL.GL_RED)
        self.uvtex, self.fuv = target(W // 2, H // 2, GL.GL_RG8, GL.GL_RG)
        GL.glPixelStorei(GL.GL_PACK_ALIGNMENT, 1)

    def pass_(self, prog, fbo, w, h, t=None):
        GL.glBindFramebuffer(GL.GL_FRAMEBUFFER, fbo)
        GL.glViewport(0, 0, w, h)
        GL.glUseProgram(prog)
        GL.glUniform2f(GL.glGetUniformLocation(prog, "res"), float(w), float(h))
        if t is None:
            GL.glActiveTexture(GL.GL_TEXTURE0)
            GL.glBindTexture(GL.GL_TEXTURE_2D, self.img)
            GL.glUniform1i(GL.glGetUniformLocation(prog, "img"), 0)
        else:
            GL.glUniform1f(GL.glGetUniformLocation(prog, "t"), t)
        GL.glDrawArrays(GL.GL_TRIANGLE_STRIP, 0, 4)

    def frame(self, t):
        """One NV12 picture (top row first) for time t, in a reused buffer."""
        self.pass_(self.pf, self.fimg, W, H, t)
        self.pass_(self.py, self.fy, W, H)
        self.pass_(self.puv, self.fuv, W // 2, H // 2)
        if getattr(self, "buf", None) is None or self.buf.size != W * H * 3 // 2:
            self.buf = np.empty(W * H * 3 // 2, np.uint8)
        b = self.buf.ctypes.data
        GL.glBindFramebuffer(GL.GL_FRAMEBUFFER, self.fy)
        rawgl.glReadPixels(0, 0, W, H, GL.GL_RED, GL.GL_UNSIGNED_BYTE, ctypes.c_void_p(b))
        GL.glBindFramebuffer(GL.GL_FRAMEBUFFER, self.fuv)
        rawgl.glReadPixels(0, 0, W // 2, H // 2, GL_RG, GL.GL_UNSIGNED_BYTE, ctypes.c_void_p(b + W * H))
        return memoryview(self.buf)


def encode_args(fps, bitrate):
    return ["-c:v", "h264_nvenc", "-preset", "p1", "-tune", "ull", "-zerolatency", "1", "-delay", "0",
            "-rc", "cbr", "-profile:v", "high", "-b:v", bitrate, "-maxrate", bitrate, "-bf", "0", "-spatial-aq", "1",
            "-g", str(fps * 2), "-an", "-color_range", "tv", "-colorspace", "bt470bg"]


def bench(n, t0=20.0):
    r = Renderer()
    print("GPU:", r.gpu, flush=True)
    r.frame(0.0)
    t0 = time.perf_counter()
    for k in range(n):
        f = r.frame(t0 + k / 100.0)
    dt = time.perf_counter() - t0
    print(f"{n} frames in {dt:.2f} s = {n / dt:.1f} fps flat out", flush=True)
    raw = os.path.join(HERE, "bench.nv12")
    with open(raw, "wb") as fh:
        fh.write(r.frame(t0))
    subprocess.run([FFMPEG, "-hide_banner", "-loglevel", "error", "-y", "-f", "rawvideo", "-pix_fmt", "nv12",
                    "-s", f"{W}x{H}", "-i", raw, os.path.join(HERE, "bench.png")])
    os.remove(raw)


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--host")
    p.add_argument("--usb", action="store_true")
    p.add_argument("--port", type=int, default=5600)
    p.add_argument("--fps", type=int, default=100)
    p.add_argument("--bitrate", default="60M")
    p.add_argument("--bench", type=int)
    p.add_argument("--size", default="1920x1080", help="1920x1080 or 1280x720")
    p.add_argument("--pattern", default="broccoli", choices=sorted(PATTERNS))
    p.add_argument("--bench-t", type=float, default=20.0, help="bench: scene time of the saved still")
    p.add_argument("--seconds", type=float, default=300, help="stop after this long (0 = until Ctrl+C)")
    a = p.parse_args()
    global W, H
    W, H = map(int, a.size.lower().split("x"))
    global PATTERN
    PATTERN = a.pattern
    if a.bench:
        return bench(a.bench, a.bench_t)
    host = USB_IP if a.usb else a.host
    if not host:
        sys.exit("give --usb or --host")
    cmd = ([FFMPEG, "-hide_banner", "-loglevel", "error", "-f", "rawvideo", "-pix_fmt", "nv12",
            "-s", f"{W}x{H}", "-framerate", str(a.fps), "-i", "pipe:0"] + encode_args(a.fps, a.bitrate)
           + ["-flush_packets", "1", "-f", "flv", "pipe:1"])
    print(f"live GPU fractal {W}x{H} at {a.fps} fps, {a.bitrate}b/s, to {host}:{a.port}. Ctrl+C stops.", flush=True)
    t_start = time.perf_counter()
    os.makedirs(os.path.join(HERE, "runs"), exist_ok=True)
    log = open(os.path.join(HERE, "runs", f"run_{W}x{H}_{time.strftime('%H%M%S')}.tsv"), "w")
    log.write("t_s\tfps\tMbps\trender_ms\tencode_send_ms\ttotal_ms\n")
    while True:
        if a.seconds and time.perf_counter() - t_start >= a.seconds:
            print(f"{a.seconds:.0f} s up: not reconnecting.", flush=True)
            return
        try:
            s = socket.create_connection((host, a.port), timeout=3)
        except OSError as e:
            print(f"goggles {host}:{a.port} not answering ({e}); retry in 2 s", flush=True)
            time.sleep(2)
            continue
        s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        s.settimeout(None)
        print(f"connected to {host}:{a.port}", flush=True)
        ff = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, bufsize=0)
        stop = threading.Event()
        stamps = collections.deque()      # (render start, handed to encoder) per frame, in order

        def render():                       # its own thread: the GL context lives here
            r = Renderer()
            print("rendering on", r.gpu, flush=True)
            k, t0 = 0, time.perf_counter()
            try:
                while not stop.is_set():
                    due = t0 + k / a.fps
                    wait = due - time.perf_counter()
                    if wait > 0:
                        time.sleep(wait)
                    tr = time.perf_counter()
                    f = r.frame(k / a.fps if PATTERN == "motion" else tr - t_start)   # motion: whole frames
                    tw = time.perf_counter()
                    ff.stdin.write(f)
                    stamps.append((tr, tw))
                    k += 1
            except OSError:
                pass

        th = threading.Thread(target=render, daemon=True)
        th.start()
        n, nb, t0 = 0, 0, time.perf_counter()
        ren, enc, tot = [], [], []
        try:
            for key, au in flv_frames(ff.stdout):
                s.sendall(struct.pack("<I", len(au)) + au)
                ts = time.perf_counter()
                if stamps:
                    tr, tw = stamps.popleft()
                    ren.append(tw - tr); enc.append(ts - tw); tot.append(ts - tr)
                n += 1
                nb += len(au)
                if ts - t0 >= 5:
                    ms = lambda v: f"{1000 * sum(v) / len(v):.1f}/{1000 * max(v):.1f}" if v else "-"
                    print(f"[{ts - t_start:5.0f} s] sent {n / (ts - t0):.1f} fps, {nb * 8 / (ts - t0) / 1e6:.1f} Mb/s"
                          f" | laptop ms avg/max: render+read {ms(ren)}, encode+send {ms(enc)}, total {ms(tot)}",
                          flush=True)
                    log.write(f"{ts - t_start:.1f}\t{n / (ts - t0):.2f}\t{nb * 8 / (ts - t0) / 1e6:.2f}\t"
                              f"{ms(ren)}\t{ms(enc)}\t{ms(tot)}\n"); log.flush()
                    n, nb, t0 = 0, 0, ts
                    ren, enc, tot = [], [], []
                if a.seconds and ts - t_start >= a.seconds:
                    print(f"{a.seconds:.0f} s done, stopping.", flush=True)
                    raise SystemExit
        except (OSError, EOFError, ValueError) as e:
            print("stream ended:", e or type(e).__name__, flush=True)
        finally:
            stop.set()
            ff.kill()
            ff.wait()
            s.close()
        time.sleep(1)


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        pass
