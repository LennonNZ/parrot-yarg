#!/usr/bin/env python3
# PSG DAC levels for YARG from dac3.h's measured ladder.
#
# The three tone volumes are written one after another, 52 T apart
# (the chip's READY wait), inside a ~494 T sample slot. So a level
# change is heard through two intermediate sums, and if neighbouring
# levels use wildly different attenuation triples those intermediates
# can sit 0.3-0.8 (30-90 DAC steps) away from the target for 52 T
# each: a broadband impulse on every sample, i.e. static/crackle
# louder than the quantiser noise by an order of magnitude (v0.12.0
# table: adjacent-level intermediate deviation RMS 0.20, measured
# error -11 dB against the signal loud, -3 dB in a quiet intro).
# Writing the three volumes in the best order for the transition
# (main.c does) halves that; it cannot remove it.
#
# So the levels are chosen by dynamic programming over candidate
# triples near each evenly spaced target, minimising the sum over
# adjacent levels of the best-order intermediate-deviation energy
# plus a level-error term, with monotonic steps. 159 levels (step
# ~0.011) beat 189: fewer, slightly coarser levels can follow a much
# more continuous path through triple space, and the transition-
# aware quantiser in main.c (which also picks levels partly for a
# clean transition from the previous sample) more than covers the
# coarser step. Measured on Love Me Not against the source, TV
# low-passed: error -29 dB loud / -22 dB intro, from -11 / -3 dB.
import re, pathlib
import numpy as np
root = pathlib.Path(__file__).resolve().parent.parent
s = (root / 'src/dac3.h').read_text()
lad = []
for row in re.findall(r'\{([0-9.,f ]+)\}', s[s.index('ladder[3][16]'):]):
    lad.append([float(x.strip().rstrip('f')) for x in row.split(',') if x.strip()])
lad = np.array(lad)
combos = []
for a in range(16):
    for b in range(16):
        for c in range(16):
            combos.append((lad[0][a] + lad[1][b] + lad[2][c], (a, b, c)))
AMP = {tr: np.array([lad[0][tr[0]], lad[1][tr[1]], lad[2][tr[2]]])
       for _, tr in combos}

N, CENTRE_I, SWING, CENTRE = 159, 79, 0.867, 1.2072
step = 2 * SWING / (N - 1)
targets = CENTRE + (np.arange(N) - CENTRE_I) * step
layers = [sorted([x for x in combos if abs(x[0] - t) < 1.4 * step])
          for t in targets]
assert all(layers)
cost, back = [], []
for i in range(N):
    # level error, pinned hard at the centre and the ends so the
    # swing stays symmetric around silence
    w = 1 + (50 if i == CENTRE_I else 5 if i in (0, N - 1) else 0)
    c = np.array([w * ((lvl - targets[i]) / step) ** 2 for lvl, _ in layers[i]])
    if i == 0:
        cost.append(c)
        continue
    prev, cur = layers[i - 1], layers[i]
    pa = np.array([AMP[tr] for _, tr in prev])
    ca = np.array([AMP[tr] for _, tr in cur])
    d = ca[None, :, :] - pa[:, None, :]        # per-channel amp change
    ds = d.sum(2)                              # total level change
    # Best write order: first write leaves deviation d[first] - ds,
    # second leaves -d[last]; minimise the sum of squares.
    g = np.full(ds.shape, 1e18)
    for first in range(3):
        for last in range(3):
            if first != last:
                g = np.minimum(g, (d[:, :, first] - ds) ** 2 + d[:, :, last] ** 2)
    g /= step ** 2
    dl = np.array([lvl for lvl, _ in cur])[None, :] - \
        np.array([lvl for lvl, _ in prev])[:, None]
    g = np.where((dl < 0.35 * step) | (dl > 2.2 * step), 1e9, g)  # monotonic
    tot = cost[-1][:, None] + g
    j = np.argmin(tot, axis=0)
    back.append(j)
    cost.append(c + tot[j, np.arange(len(cur))])
k = int(np.argmin(cost[-1]))
path = [k]
for i in range(N - 1, 0, -1):
    k = int(back[i - 1][k])
    path.append(k)
items = [layers[i][path[::-1][i]] for i in range(N)]
levels = [lvl for lvl, _ in items]
assert all(levels[i] < levels[i + 1] for i in range(N - 1))
out = ["// dac_levels.h -- made by tools/mkdaclevels.py from dac3.h's measured",
       "// ladder: 159 DAC levels around silence (index 79), chosen by",
       "// dynamic programming so neighbouring levels use similar attenuation",
       "// triples: the three volume writes land 52 T apart, and a triple swap",
       "// between samples is heard as a static impulse (see the tool).",
       "#pragma once", "#include <stdint.h>",
       f"#define DAC_LEVELS {N}",
       f"#define DAC_CENTRE {CENTRE_I}",
       f"static const float dac_level[{N}] = {{"]
for i in range(0, N, 8):
    out.append("    " + " ".join(f"{lvl:.4f}f," for lvl in levels[i:i + 8]))
out.append("};")
out.append(f"static const uint16_t dac_triple[{N}] = {{")
for i in range(0, N, 8):
    out.append("    " + " ".join(
        f"0x{(tr[0] << 8) | (tr[1] << 4) | tr[2]:03X},"
        for _, tr in items[i:i + 8]))
out.append("};")
(root / 'src/dac_levels.h').write_text("\n".join(out) + "\n")
steps = np.diff(levels)
adj = []
for i in range(N - 1):
    d = AMP[items[i + 1][1]] - AMP[items[i][1]]
    adj.append(min((d[f] - d.sum()) ** 2 + d[l] ** 2
                   for f in range(3) for l in range(3) if f != l) / 2)
print(N, 'levels', round(levels[0], 3), '..', round(levels[-1], 3),
      'centre', items[CENTRE_I], 'step min/max',
      round(steps.min(), 4), round(steps.max(), 4),
      'adjacent intermediate dev RMS', round(float(np.sqrt(np.mean(adj))), 4))
