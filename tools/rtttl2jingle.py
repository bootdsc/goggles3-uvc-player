"""rtttl2jingle.py: turn an RTTTL ringtone into the player's jingle.txt.

    python rtttl2jingle.py "name:d=4,o=5,b=120:8c,8e,g" [--up OCTAVES] [--max-s SECONDS] > jingle.txt

jingle.txt is one "FREQ_HZ MS" pair per line (0 = rest). Each note is followed by a short
gap so repeated notes stay separate. The goggles' piezo is loudest at about 2 to 4 kHz:
--up 2 moves a tune written around octave 5 into that band. --max-s cuts the tune at a
whole note after that many seconds. --speed changes the tempo only; --ff fast-forwards
(tempo and pitch together, like a faster tape). Push the result to /data/local/tmp/g3/hdmi/jingle.txt.
"""
import argparse
import re
import sys

NOTES = {"c": 0, "c#": 1, "d": 2, "d#": 3, "e": 4, "f": 5, "f#": 6, "g": 7, "g#": 8,
         "a": 9, "a#": 10, "b": 11, "h": 11}


def parse(rtttl):
    parts = rtttl.strip().split(":")
    if len(parts) != 3:
        raise SystemExit("RTTTL needs three parts: name:defaults:notes")
    defs = {"d": 4, "o": 6, "b": 63}
    for kv in parts[1].split(","):
        if "=" in kv:
            k, v = kv.strip().lower().split("=", 1)
            defs[k] = int(v)
    whole_ms = 4 * 60000 / defs["b"]
    out = []
    for tok in parts[2].split(","):
        tok = tok.strip().lower()
        if not tok:
            continue
        m = re.fullmatch(r"(\d*)([a-hp]#?)(\.?)(\d?)(\.?)", tok)
        if not m:
            raise SystemExit(f"bad note: {tok}")
        dur = int(m.group(1)) if m.group(1) else defs["d"]
        ms = whole_ms / dur * (1.5 if (m.group(3) or m.group(5)) else 1)
        name = m.group(2)
        octave = int(m.group(4)) if m.group(4) else defs["o"]
        out.append((None if name == "p" else (NOTES[name], octave), ms))
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("rtttl")
    ap.add_argument("--up", type=int, default=0, help="octaves to move the tune up")
    ap.add_argument("--max-s", type=float, default=0, help="stop after this many seconds")
    ap.add_argument("--gap-ms", type=int, default=25, help="silence after each note")
    ap.add_argument("--speed", type=float, default=1.0, help="tempo factor (1.2 = 20 %% faster)")
    ap.add_argument("--ff", type=float, default=0, help="fast-forward factor: tempo AND pitch")
    a = ap.parse_args()
    t = 0.0
    tempo = a.ff or a.speed
    pitch = a.ff or 1.0
    print(f"# from RTTTL, up {a.up} octave(s), tempo x{tempo}, pitch x{pitch}")
    for note, ms in parse(a.rtttl):
        ms /= tempo
        if a.max_s and t >= a.max_s * 1000:
            break
        if note is None:
            print(f"0 {round(ms)}")
        else:
            semi, octave = note
            hz = pitch * 440.0 * 2 ** ((semi - 9) / 12 + (octave + a.up - 4))
            on = max(10, round(ms) - a.gap_ms)
            print(f"{round(hz)} {on}")
            print(f"0 {round(ms) - on}")
        t += ms
    return 0


if __name__ == "__main__":
    sys.exit(main())
