"""wait_shell.py: wait until the goggles' Wi-Fi shell (gshd, port 5556) answers.

    python wait_shell.py [seconds=110]

Exit 0 and "VERDICT: up" when it answers, exit 1 and "VERDICT: no answer" on timeout.
"""
import socket
import sys
import time

from _g3host import goggles_host

HOST = goggles_host()


def main():
    limit = float(sys.argv[1]) if len(sys.argv) > 1 else 110
    t0 = time.time()
    while time.time() - t0 < limit:
        try:
            s = socket.create_connection((HOST, 5556), timeout=4)
            s.close()
            print(f"VERDICT: up after {time.time() - t0:.0f} s")
            return 0
        except OSError:
            time.sleep(4)
    print(f"VERDICT: no answer in {limit:.0f} s")
    return 1


if __name__ == "__main__":
    sys.exit(main())
