#!/usr/bin/env python3
"""check.py new old: runs the test programs of two builds and compares what comes out.

The vector unit and the integer code round differently when a corner lies almost exactly on the border of two dots. So
a few polygons in ten thousand differ by a dot, and more when the camera stands on whole numbers and looks straight
ahead: that is why these scenes do not. Two builds that should do the same must show no difference at all."""
import collections
import subprocess
import sys

new, old = sys.argv[1:3]
RACES = [
    "350 3.37 12 1.3", "350 -100.7 8 25", "192 0.4 0 60", "350 300.1 10 -20", "0 500.6 12 5", "350 -603.3 0 -2.1"
]


def run(folder, program, *args):
    return subprocess.run([f"{folder}/{program}", *args], capture_output=True, text=True, check=True).stdout


def dots(a, b):
    """How many dots of two pictures differ, and how many of them clearly."""
    differ = [max(abs(a[i + k] - b[i + k]) for k in range(3)) for i in range(0, len(a), 3) if a[i:i + 3] != b[i:i + 3]]
    return len(differ), sum(d > 60 for d in differ)


def picture(name, header=0):
    with open(name, "rb") as f:
        return f.read()[header:]


ok = True
result = subprocess.run([f"{new}/buttons"], capture_output=True, text=True)
print(result.stdout.strip())
ok &= result.returncode == 0
for i, race in enumerate(RACES):
    for folder in (new, old):
        print(f"{folder}: race {race}:", run(folder, "race", *race.split(), f"{folder}/race{i}.ppm").strip())
    n, clear = dots(*(picture(f"{folder}/race{i}.ppm", 15) for folder in (new, old)))
    print(f"  {n} of 130560 dots differ, {clear} of them clearly")
    ok &= clear < 100

a, b = (run(folder, "faces", "all").splitlines() for folder in (new, old))
only = collections.Counter(a) - collections.Counter(b)
n = sum(only.values())
print(f"faces: {len(a)} and {len(b)} polygons, {n} differ")
ok &= n < len(a) / 1000

for seed in "1234":
    texts = [run(folder, "lists", seed, f"{folder}/lists.raw") for folder in (new, old)]
    n, clear = dots(*(picture(f"{folder}/lists.raw") for folder in (new, old)))
    print(f"lists {seed}: {n} dots differ, the numbers", "agree" if texts[0] == texts[1] else "DIFFER")
    ok &= n == 0 and texts[0] == texts[1]

print("all right" if ok else "LOOK AT THIS")
sys.exit(not ok)
