#!/usr/bin/env python3
"""Kernel-faithful command-list check (src/kernel.asm vop/aop).

The simulator's list model accepts AY command 4 in either part of a
list, but the real kernel does not: in the vertical-blank part the
commands are 1 run, 2 PSG, 3 VDP reg, 4 AY, 0 end; in the active
part they are 1 run, 2 PSG, 3 AY, 4 sample stream (v0.24.0: it
ends the list, 176 slots of 9 bytes + 4 tail slots after an empty
blank part), 0 end -- anything else falls through to `jp frame`,
truncating the list. That is exactly how
YARG v0.9-v0.18 froze on Craig's cart at countdown "1": PCM lists
emitted AY as command 4 after the blank-part end, so on hardware
every sample list ended at its second byte (no samples, no picture
diff, screen frozen on the last countdown list) while the
simulator played happily.

Usage: kernel_list_check.py LISTS.bin [...]
Exits 1 if any list would truncate on the real kernel, or if no
PCM sample list (a sample-stream list, or an old-style list with
>=100 PSG sample commands) is present.
"""
import sys


def lists(path):
    data = open(path, "rb").read()
    out, p = [], 0
    while p + 9 <= len(data):
        kind, n = data[p], data[p + 3] | data[p + 4] << 8
        body = data[p + 9:p + 9 + n]
        p += 9 + n
        if kind == ord("F"):
            out.append(body)
    return out


def decode(body):
    """(error, psg_commands, ay_commands) walking body as the kernel does."""
    i, part, psg, ay = 0, "blank", 0, 0
    while True:
        if i >= len(body):
            return "ran off end of list", psg, ay
        cmd = body[i]; i += 1
        if cmd == 0:
            if part == "blank":
                part = "active"; continue
            return None, psg, ay
        if cmd == 1:                       # VRAM run: lo hi n d*n
            if i + 3 > len(body):
                return "short VRAM run", psg, ay
            n = body[i + 2]; i += 3 + n
        elif cmd == 2:                     # PSG: n d*n
            if i >= len(body):
                return "short PSG", psg, ay
            n = body[i]; i += 1 + n; psg += 1
        elif cmd == 3 and part == "blank":  # VDP register: v r
            i += 2
        elif (cmd == 4 and part == "blank") or (cmd == 3 and part == "active"):
            if i >= len(body):             # AY: n (reg val)*n
                return "short AY", psg, ay
            n = body[i]; i += 1 + 2 * n; ay += 1
        elif cmd == 4 and part == "active":
            # sample stream: n slots of 9 bytes + 20 tail bytes, and
            # it must be the whole list after the empty blank part
            if i >= len(body):
                return "short sample stream", psg, ay
            n = body[i]
            if i != 2 or i + 1 + 9 * n + 20 != len(body):
                return (f"sample stream at byte {i - 1} is not the "
                        f"whole list (n={n}, list {len(body)} bytes)"), psg, ay
            return None, psg + n + 4, ay
        else:
            return (f"command {cmd} in {part} part truncates list "
                    f"at byte {i - 1} (kernel jp frame)"), psg, ay
        if i > len(body):
            return "command overruns list", psg, ay


def main():
    bad = 0
    for path in sys.argv[1:]:
        ls = lists(path)
        pcm = 0
        for idx, body in enumerate(ls):
            err, psg, ay = decode(body)
            if psg >= 100:
                pcm += 1
            if err:
                bad += 1
                if bad <= 5:
                    print(f"{path} list {idx}: {err}")
        print(f"{path}: {len(ls)} lists, {pcm} PCM sample lists, "
              f"{bad} truncating")
        if not pcm:
            print(f"{path}: NO PCM sample list found"); bad += 1
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
