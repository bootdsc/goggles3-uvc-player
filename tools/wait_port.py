"""wait_port.py: poll the goggles over the Wi-Fi shell until the USB-C port changes.

    python wait_port.py [seconds=600]

Prints one line when the PC cable is gone (attach state no longer as_ufp) or a video
capture card is listed, then exits 0. Exits 1 on timeout, 2 if the goggles stop answering.
"""
import socket
import sys
import time

from _g3host import goggles_host

HOST = goggles_host()
CMD = (
    "T=/sys/class/typec_usb_0/typec_usb; "
    "C=absent; for f in /sys/bus/usb/devices/*/bInterfaceClass; do "
    '[ "$(cat $f 2>/dev/null)" = "0e" ] && C=present; done; '
    'echo "PORT $(cat $T/otg_state_str) $(cat $T/attach_state) vbus=$(cat $T/vbus_state) card=$C"'
)


def ask():
    s = socket.create_connection((HOST, 5556), timeout=6)
    s.settimeout(6)
    s.sendall(f"SH\n{CMD}\nexit\n".encode())
    s.shutdown(socket.SHUT_WR)
    out = bytearray()
    while True:
        b = s.recv(4096)
        if not b:
            break
        out += b
    s.close()
    for line in out.decode("utf-8", "replace").splitlines():
        if line.startswith("PORT "):
            return line
    return ""


def main():
    limit = float(sys.argv[1]) if len(sys.argv) > 1 else 600
    t0 = time.time()
    misses = 0
    while time.time() - t0 < limit:
        try:
            line = ask()
            misses = 0
        except OSError:
            line = ""
            misses += 1
            if misses >= 8:
                print("VERDICT: goggles stopped answering on the Wi-Fi shell")
                return 2
        if line and (" as_ufp " not in line or "card=present" in line):
            print("VERDICT: port changed:", line)
            return 0
        time.sleep(3)
    print("VERDICT: timeout, PC cable still attached")
    return 1


if __name__ == "__main__":
    sys.exit(main())
