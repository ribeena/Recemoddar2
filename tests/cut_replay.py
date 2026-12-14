#!/usr/bin/env python3
"""Cut a recorded replay at a timestamp so a run can stop on one screen.

The DirectInput injector replays key edges at their original millisecond offsets,
so a truncated file reaches exactly the same game state at the cut point and then
sits there with no further input. That makes a recorded play-through reusable as
a set of per-screen tests:

    python tests/cut_replay.py tests/replays/session1.txt 55000 tests/replays/shop_item_menu.txt

Then the harness can capture a late frame and log settled HUD batches.
"""

import sys


def main(argv):
    if len(argv) != 4:
        print(__doc__)
        return 2
    src, cut_ms, dst = argv[1], int(argv[2]), argv[3]
    edges = []
    with open(src, "r", encoding="ascii", errors="replace") as f:
        for line in f:
            parts = line.split()
            if len(parts) < 2:
                continue
            try:
                ms = int(parts[0])
            except ValueError:
                continue
            if ms <= cut_ms:
                edges.append(line.rstrip("\r\n"))
    with open(dst, "w", encoding="ascii", newline="\n") as f:
        for line in edges:
            f.write(line + "\n")
    print(f"{len(edges)} edge(s) kept -> {dst}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
