"""find_goggles.py: find the goggles' network shell (gshd, TCP 5556) from this PC.

    python find_goggles.py [--save]

Looks at every IPv4 network this PC is on (Wi-Fi, Ethernet, and the USB network link the
goggles offer when plugged in), tries port 5556 on each address of each /24, and checks
that the answer is really gshd (it runs `echo` through it). Prints the addresses found and
a VERDICT line. --save writes the first one to .goggles_ip in the repo root (gitignored).
Exit 0 = found, 1 = not found.
"""
import re
import socket
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

from _g3host import IPFILE

PORT = 5556


def local_nets():
    out = subprocess.run(["ipconfig"], capture_output=True, text=True, errors="replace").stdout
    nets = []
    for ip in re.findall(r"IPv4[^:]*:\s*([0-9.]+)", out):
        if ip.startswith("127.") or ip.startswith("169.254."):
            continue
        base = ip.rsplit(".", 1)[0]
        if base not in [n for n, _ in nets]:
            nets.append((base, ip))
    return nets


def is_open(ip):
    try:
        s = socket.create_connection((ip, PORT), timeout=0.6)
        s.close()
        return ip
    except OSError:
        return None


def is_gshd(ip):
    try:
        s = socket.create_connection((ip, PORT), timeout=3)
        s.settimeout(3)
        s.sendall(b"SH\necho GSHD_$((6*7))\nexit\n")
        s.shutdown(socket.SHUT_WR)
        data = b""
        while True:
            b = s.recv(4096)
            if not b:
                break
            data += b
        s.close()
        return b"GSHD_42" in data
    except OSError:
        return False


def main():
    nets = local_nets()
    print("networks this PC is on:", ", ".join(f"{b}.0/24" for b, _ in nets) or "none")
    found = []
    for base, mine in nets:
        ips = [f"{base}.{i}" for i in range(1, 255) if f"{base}.{i}" != mine]
        with ThreadPoolExecutor(max_workers=128) as ex:
            for ip in ex.map(is_open, ips):
                if ip and is_gshd(ip):
                    found.append(ip)
    for ip in found:
        print("goggles shell at", ip)
    if found and "--save" in sys.argv:
        IPFILE.write_text(found[0] + "\n")
        print("saved", found[0], "to", IPFILE)
    print("VERDICT:", f"found {len(found)}" if found else "not found on any network of this PC")
    return 0 if found else 1


if __name__ == "__main__":
    sys.exit(main())
