"""video_stream.py: play a video file on the laptop and stream it live to the Goggles 3 player
(hdmiin net) over USB, at 1920x1080 and the file's own frame rate. Nothing is stored on the goggles.

    python video_stream.py FILE [--usb | --host IP] [--seconds 300] [--bitrate 120M] [--start S]

The file is decoded on the GPU (NVDEC), scaled to 1920x1080 (letterboxed if it is not 16:9),
encoded with NVENC the same way as the fractal (gpu_fractal.encode_args) and sent framed as the
player expects, one frame every 1/fps on this script's own clock. It loops if it is shorter than
--seconds. FILE may also be an ffmpeg concat list (.txt, one "file 'name.mp4'" per line): its
files then play back to back with no gap.

For a steady 100 fps on the goggles' 100 Hz panels, give it a 100 fps file (see README).
"""
import argparse
import json
import os
import shutil
import socket
import struct
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import gpu_fractal as G  # noqa: E402  (encode_args, FFMPEG, flv_frames, USB_IP)

FFPROBE = os.environ.get("FFPROBE") or shutil.which("ffprobe") or "ffprobe"


def probe(path):
    out = subprocess.run([FFPROBE, "-v", "error", "-select_streams", "v:0", "-show_entries",
                          "stream=width,height,r_frame_rate,avg_frame_rate,codec_name:format=duration",
                          "-of", "json", path], capture_output=True, text=True, check=True).stdout
    j = json.loads(out)
    st = j["streams"][0]
    num, den = map(int, st["r_frame_rate"].split("/"))
    return {"w": st["width"], "h": st["height"], "fps": num / den, "codec": st["codec_name"],
            "duration": float(j.get("format", {}).get("duration", 0) or 0)}


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("file")
    p.add_argument("--host")
    p.add_argument("--usb", action="store_true")
    p.add_argument("--port", type=int, default=5600)
    p.add_argument("--bitrate", default="120M")
    p.add_argument("--seconds", type=float, default=300)
    p.add_argument("--start", type=float, default=0, help="start this far into the file")
    p.add_argument("--cpu-decode", action="store_true", help="decode on the CPU instead of the GPU")
    a = p.parse_args()
    host = G.USB_IP if a.usb else a.host
    if not host:
        sys.exit("give --usb or --host")
    # A .txt file is an ffmpeg concat list ("file 'a.mp4'" per line): its files play back to back
    # with no gap and no joined copy on disk. Size and rate come from the first file.
    lst = a.file.lower().endswith(".txt")
    first = a.file
    if lst:
        for ln in open(a.file, encoding="utf-8"):
            if ln.strip().startswith("file "):
                first = os.path.join(os.path.dirname(os.path.abspath(a.file)), ln.strip()[5:].strip().strip("'"))
                break
    info = probe(first)
    fps = info["fps"]
    print(f"{os.path.basename(a.file)}: {info['w']}x{info['h']} {info['codec']} {fps:.3f} fps, "
          f"{info['duration']:.1f} s -> 1920x1080 at {fps:.3f} fps, {a.bitrate}b/s, to {host}:{a.port}", flush=True)
    # Decode on the GPU (NVDEC), frames copied back for the filter. On the CPU a dense file held
    # 100 fps only for the first ~10 s (boost clock), then 82 to 90 (2026-12-15). Frame rate first.
    # The generic "-hwaccel cuda" failed to open the decoder on our 100 fps files (CUDA_ERROR_INVALID_VALUE)
    # and fell back to the CPU unnoticed; the named NVDEC decoders work.
    cuvid = {"h264": "h264_cuvid", "hevc": "hevc_cuvid", "av1": "av1_cuvid", "vp9": "vp9_cuvid"}.get(info["codec"])
    HWDEC = [] if a.cpu_decode or not cuvid else ["-c:v", cuvid]
    vf = ("scale=1920:1080:force_original_aspect_ratio=decrease:flags=lanczos,"
          "pad=1920:1080:(ow-iw)/2:(oh-ih)/2:black,format=nv12")
    # No -re: ffmpeg's own real-time reading slips to about 0.9x after 10 s (measured 2026-12-15 into
    # a local receiver: 89 to 91 fps from a 100 fps file). ffmpeg runs ahead until the pipe fills and
    # this loop sends each frame on its own clock, k / fps after the first, as gpu_fractal does.
    cmd = ([G.FFMPEG, "-hide_banner", "-loglevel", "error", "-stream_loop", "-1",
            "-ss", str(a.start)] + (["-f", "concat", "-safe", "0"] if lst else []) + HWDEC + ["-i", a.file, "-an", "-vf", vf]
           + G.encode_args(max(1, round(fps)), a.bitrate) + ["-flush_packets", "1", "-f", "flv", "pipe:1"])
    t_start = time.perf_counter()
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
        ff = subprocess.Popen(cmd, stdout=subprocess.PIPE, bufsize=0)
        n, nb, t0 = 0, 0, time.perf_counter()
        k, tk = 0, None                      # frames sent, time of the first
        try:
            for key, au in G.flv_frames(ff.stdout):
                if tk is None:
                    tk = time.perf_counter()
                wait = tk + k / fps - time.perf_counter()
                if wait > 0:
                    time.sleep(wait)
                elif wait < -0.5:            # far behind (a stall): start the clock again, no burst
                    tk, k = time.perf_counter(), 0
                k += 1
                s.sendall(struct.pack("<I", len(au)) + au)
                n += 1
                nb += len(au)
                ts = time.perf_counter()
                if ts - t0 >= 5:
                    print(f"[{ts - t_start:5.0f} s] sent {n / (ts - t0):.1f} fps, {nb * 8 / (ts - t0) / 1e6:.1f} Mb/s", flush=True)
                    n, nb, t0 = 0, 0, ts
                if a.seconds and ts - t_start >= a.seconds:
                    print(f"{a.seconds:.0f} s done, stopping.", flush=True)
                    raise SystemExit
        except (OSError, EOFError, ValueError) as e:
            print("stream ended:", e or type(e).__name__, flush=True)
        finally:
            ff.kill()
            ff.wait()
            s.close()
        time.sleep(1)


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        pass
