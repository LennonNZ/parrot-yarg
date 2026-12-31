#!/usr/bin/env python3
"""tools/patch-test-models.py test/host/host.c: teaches the kit's models
(test/, from the starter kit) this kernel's sample-stream command, for
sim/run.sh and the tests. Idempotent. From the v0.20.0 sound-A fix
(tools/patch-test-models.py there also adds the AY command to a stock
host.c; this tree's host.c already models AY, so only the stream is
added here, with the same costs/timings)."""
import sys
p = sys.argv[1]; s = open(p).read()
if "PCM_SLOT_T" in s:
    print(f"{p}: sample stream already modelled, nothing to do"); sys.exit(0)
def r(a, b, n=1):
    global s
    assert s.count(a) == n, (a, s.count(a)); s = s.replace(a, b)
r("typedef struct { uint32_t kit, vb, real, vb_vram; } f_cost_t;",
"""typedef struct { uint32_t kit, vb, real, vb_vram; bool pcm; } f_cost_t;
// yargkernel.asm: AY pairs (4 in the blank part, 3 in the other), and the
// sample stream (4 in the second part; it ends the list): n slots of 3 PSG
// bytes, an address and 4 bytes of VRAM, then 4 slots with the frame's
// chores (3, 3 + 2 park bytes, 3 + 3 AY pairs, 3), all PCM_SLOT_T long
#define PCM_SLOT_T 333
#define PCM_LIST_BYTES(n) (2u + 9u * (n) + 20u)""")
r("*c = (f_cost_t){START_T, 0, 0, 0};", "*c = (f_cost_t){START_T, 0, 0, 0, false};")
r("""            c->kit += 90 + 45u * s[i + 1];
            c->real += 90 + 45u * s[i + 1];
            i += 2u + 2u * s[i + 1];
        } else if (op == 0) {""",
"""            c->kit += 90 + 45u * s[i + 1];
            c->real += 90 + 45u * s[i + 1];
            i += 2u + 2u * s[i + 1];
        } else if (op == 4) {
            // the sample stream: the whole list after an empty blank part
            if (!f_b2b || i != 1 || i + PCM_LIST_BYTES(s[i + 1]) != n) { if (loud) fail("a sample stream that isn't the whole list"); return false; }
            c->pcm = true;
            c->real = PCM_SLOT_T * (s[i + 1] + 4u);
            c->kit += c->real;
            return true;
        } else if (op == 0) {""")
r("""            logline("ay%s", hex);
            t += 90 + 45u * s[i + 1];
            i += 2u + 2u * s[i + 1];
        } else if (vblank) { vblank = false; t += 54; i++; }""",
"""            logline("ay%s", hex);
            t += 90 + 45u * s[i + 1];
            i += 2u + 2u * s[i + 1];
        } else if (op == 4) {
            // the sample stream: 3 PSG bytes a slot, 4 VRAM bytes with
            // them, then the 4 tail slots (park bytes in the second)
            const unsigned sn = s[i + 1];
            i += 2;
            for (unsigned k = 0; k < sn; k++, i += 9, t += PCM_SLOT_T) {
                SIM_PSG(s + i, 3, t - 67);
                const uint16_t a = (uint16_t)((s[i + 3] | s[i + 4] << 8) & 0x3FFF);
                if (!(s[i + 4] & 0x40)) fail("a sample slot's VRAM address without $40");
                for (int b = 0; b < 4; b++) f_vram[(a + b) & 0x3FFF] = s[i + 5 + b];
            }
            SIM_PSG(s + i, 3, t - 67); SIM_PSG(s + i + 3, 5, t + PCM_SLOT_T - 67);
            SIM_PSG(s + i + 8, 3, t + 2 * PCM_SLOT_T - 67); SIM_PSG(s + i + 17, 3, t + 3 * PCM_SLOT_T - 67);
            f_psg_bytes += 3 * (sn + 4) + 2;
            break;
        } else if (vblank) { vblank = false; t += 54; i++; }""")
r("const uint32_t period = NOWAIT_T + c.real + NMI_T;",
  "const uint32_t period = c.pcm ? c.real : NOWAIT_T + c.real + NMI_T;")
r("static void f_take(uint32_t t0, bool in_blank, uint32_t *real) {",
  "static bool f_pcm;                      // the list just taken was a sample stream\n"
  "static void f_take(uint32_t t0, bool in_blank, uint32_t *real) {")
r("    *real = c.real;\n", "    *real = c.real;\n    f_pcm = c.pcm;\n")
r("        bool past = false;\n",
"""        bool past = false;
        if (f_pcm) {                    // no NMI in it, no wait after it
            f_next = (int64_t)end;
            in_blank = false;
            continue;
        }
""")
open(p, 'w').write(s)
print(f"{p}: sample stream modelled")
