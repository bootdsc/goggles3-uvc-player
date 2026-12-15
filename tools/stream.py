"""Send the PC's screen (or a test picture) to the goggles as H.264, for `hdmiin net`.

ffmpeg captures and encodes; this script takes each encoded frame and sends it over TCP as a
u32 little-endian length plus one H.264 access unit (Annex B, SPS and PPS before every key
frame). The goggles decode it on their hardware decoder.

    python tools/stream.py [--host IP | --usb] [--port 5600] [--size 1920x1080] [--fps 60]
                           [--bitrate 20M] [--encoder nvenc|qsv|amf|x264] [--monitor N] [--test]

ffmpeg writes FLV to a pipe because FLV gives every frame with its exact size: no waiting for
the next frame to know where one ends. Capture is Desktop Duplication (ddagrab). When the
goggles drop the connection (player restart), ffmpeg restarts too, so the stream begins again
with a key frame.
"""
import argparse
import os
import socket
import struct
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
IP_FILE = os.path.join(HERE, "..", "..", "goggles-display", ".goggles_ip")
SC = b"\x00\x00\x00\x01"
AUD = SC + b"\x09\xf0"

ENC = {
    "nvenc": ["-c:v", "h264_nvenc", "-preset", "p1", "-tune", "ull", "-zerolatency", "1", "-delay", "0",
              "-rc", "cbr", "-profile:v", "high"],
    "qsv": ["-c:v", "h264_qsv", "-preset", "veryfast", "-low_power", "1", "-async_depth", "1"],
    "amf": ["-c:v", "h264_amf", "-usage", "ultralowlatency", "-quality", "speed"],
    "x264": ["-c:v", "libx264", "-preset", "ultrafast", "-tune", "zerolatency"],
}


def ffmpeg_cmd(a):
    w, h = a.size.split("x")
    # Keep the screen's shape (a 21:9 monitor gets black bars), BT.601 limited range for the goggles.
    conv = (f"scale={w}:{h}:force_original_aspect_ratio=decrease:out_color_matrix=bt601:out_range=tv:flags=bilinear,"
            f"pad={w}:{h}:-1:-1:black,format=nv12")
    if a.test:
        src = ["-re", "-f", "lavfi", "-i", a.test_src + (":" if "=" in a.test_src else "=") + f"size={a.size}:rate={a.fps}"]
        vf = ["-vf", "format=nv12"]
    else:
        src = ["-f", "lavfi", "-i", f"ddagrab=output_idx={a.monitor}:framerate={a.fps}:draw_mouse=1"]
        vf = ["-vf", "hwdownload,format=bgra," + conv]
    gop = str(int(a.fps) * 2)
    return (["ffmpeg", "-hide_banner", "-loglevel", "error", "-fflags", "nobuffer"] + src + vf + ENC[a.encoder]
            + ["-b:v", a.bitrate, "-maxrate", a.bitrate, "-bf", "0", "-g", gop, "-an",
               "-color_range", "tv", "-colorspace", "bt470bg",
               "-flush_packets", "1", "-f", "flv", "pipe:1"])


def pick_monitor(fps):
    """First Desktop Duplication output that gives a frame. On hybrid GPU laptops index 0 can fail."""
    for i in range(4):
        r = subprocess.run(["ffmpeg", "-hide_banner", "-loglevel", "error", "-f", "lavfi", "-i",
                            f"ddagrab=output_idx={i}:framerate={fps}", "-frames:v", "1", "-f", "null", "-"],
                           capture_output=True, timeout=15)
        if r.returncode == 0:
            return i
    sys.exit("no screen ddagrab can capture; try --test")


def read_exact(f, n):
    b = b""
    while len(b) < n:                       # an unbuffered pipe returns what it has
        d = f.read(n - len(b))
        if not d:
            raise EOFError("ffmpeg stopped")
        b += d
    return b


def flv_frames(f):
    """Yield (is_key, annexb_bytes) per video frame from an FLV byte stream."""
    head = read_exact(f, 9)
    if head[:3] != b"FLV":
        raise ValueError("not FLV")
    read_exact(f, struct.unpack(">I", head[5:9])[0] - 9 + 4)    # rest of header, PreviousTagSize0
    sps_pps, nls = b"", 4
    while True:
        t = read_exact(f, 11)
        typ, size = t[0], int.from_bytes(t[1:4], "big")
        data = read_exact(f, size)
        read_exact(f, 4)
        if typ != 9 or size < 5 or data[0] & 0x0F != 7:
            continue
        key, pkt, body = data[0] >> 4 == 1, data[1], data[5:]
        if pkt == 0:                                            # AVCDecoderConfigurationRecord
            nls = (body[4] & 3) + 1
            i, out = 6, b""
            for _ in range(body[5] & 0x1F):
                n = int.from_bytes(body[i:i + 2], "big"); out += SC + body[i + 2:i + 2 + n]; i += 2 + n
            for _ in range(body[i]):
                n = int.from_bytes(body[i + 1:i + 3], "big"); out += SC + body[i + 3:i + 3 + n]; i += 2 + n
            sps_pps = out
        elif pkt == 1:
            nals, i = [], 0
            while i + nls <= len(body):
                n = int.from_bytes(body[i:i + nls], "big"); i += nls
                nals.append(SC + body[i:i + n]); i += n
            # Drop any AUD the encoder wrote; ours goes first. SPS and PPS before every key frame.
            nals = [x for x in nals if x[4] & 0x1F != 9]
            yield key, AUD + (sps_pps if key and not any(x[4] & 0x1F == 7 for x in nals) else b"") + b"".join(nals)


USB_IP = "169.254.60.2"   # net.sh puts this on the goggles' rndis0


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--host")
    p.add_argument("--usb", action="store_true", help="send over the USB-C cable (goggles at 169.254.60.2; tried first anyway)")
    p.add_argument("--port", type=int, default=5600)
    p.add_argument("--size", default="1920x1080")
    p.add_argument("--fps", type=float, default=60)
    p.add_argument("--bitrate", default="20M")
    p.add_argument("--encoder", default="nvenc", choices=sorted(ENC))
    p.add_argument("--monitor", type=int, help="ddagrab output index (default: first that works)")
    p.add_argument("--test", action="store_true", help="moving test picture instead of the screen")
    p.add_argument("--test-src", default="testsrc2", help="ffmpeg lavfi source for --test (e.g. color=c=black)")
    a = p.parse_args()
    if a.usb:
        a.host = USB_IP
    if not a.host:                       # the USB cable if the goggles answer there, else Wi-Fi
        try:
            socket.create_connection((USB_IP, 5556), timeout=0.5).close()
            a.host = USB_IP
            print("goggles on the USB cable")
        except OSError:
            pass
    if not a.host:
        try:
            a.host = open(IP_FILE).read().strip()
        except OSError:
            sys.exit("give --host (no goggles-display/.goggles_ip)")
    if not a.test and a.monitor is None:
        a.monitor = pick_monitor(a.fps)
        print("screen: ddagrab output", a.monitor)
    print("ffmpeg:", " ".join(ffmpeg_cmd(a)))
    while True:
        try:
            s = socket.create_connection((a.host, a.port), timeout=3)
        except OSError as e:
            print(f"goggles {a.host}:{a.port} not answering ({e}); retry in 2 s")
            time.sleep(2)
            continue
        s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        s.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 256 * 1024)
        s.settimeout(None)
        print(f"connected to {a.host}:{a.port}")
        ff = subprocess.Popen(ffmpeg_cmd(a), stdout=subprocess.PIPE, bufsize=0)
        n, nb, t0 = 0, 0, time.time()
        try:
            for key, au in flv_frames(ff.stdout):
                s.sendall(struct.pack("<I", len(au)) + au)
                n += 1; nb += len(au)
                t = time.time()
                if t - t0 >= 5:
                    print(f"{n / (t - t0):.1f} fps, {nb * 8 / (t - t0) / 1e6:.1f} Mb/s")
                    n, nb, t0 = 0, 0, t
        except (OSError, EOFError, ValueError) as e:
            print("stream ended:", e or type(e).__name__)
        finally:
            ff.kill(); ff.wait()
            s.close()
        time.sleep(1)


if __name__ == "__main__":
    main()
