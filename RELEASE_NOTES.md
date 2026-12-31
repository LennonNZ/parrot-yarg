# YARG Rhythm v0.23.0
Difficulty select (Craig: if games have different levels, give an
option). Picking a song whose chart carries more than one guitar
difficulty now shows Easy/Medium/Hard/Expert with note counts
before audio conversion; uncharted levels greyed out. Strum/stick
moves, frets/keypad 1-4 select, strum/fire/Start plays, * back.
Default Expert/highest present; last choice remembered for the
next song. One-level songs and autoplay go straight in. Parser
counts every difficulty (.chart sections, .mid pitch ranges) and
parses the chosen one; .mid raw collection is filtered to the
chosen range so four difficulties cannot overflow the note cap.
HUD and DONE screen name the difficulty. Host parser test:
synthetic .chart 6/4/3/2 notes Expert/Hard/Medium/Easy, each
want parses its own count; Attar/Keep Away are Expert-only and
fall back cleanly. Simulator --headless --strict, Love Me Not:
difficulty menu Easy 6 / Medium 93 / Hard 272 / Expert 401,
Easy selected+converted+played, Hard cacheload played, kernel
list check 0 truncating. Screenshot + 30 s video with sound in
screenshots/difficulty-v023/. 2,124 bytes RAM free. Real
cart/guitar/F18A/SGM: Craig's test.

# YARG Rhythm v0.22.0
.7z song archives (Craig's TBRB 1.7z, The Beatles - A Hard Day's
Night, did not list at all in v0.21.0). Solid 7z is one LZMA2
stream with a 16 MB dictionary -- bigger than the 8 MB PSRAM, and
matches really reach back to the archive start -- so on first pick
the plugin unpacks it once (frame-budgeted, progress bar, *
cancels) to /YARG/<song>.y7d/, decoding with a 6 MB PSRAM
dictionary and fetching older match bytes from the files already
extracted (vendored public-domain LZMA SDK decoder, modified for
far-history fetch; host-verified byte-exact at 256K/1M/6M
dictionary caps). Extracted stems over the 256-cluster create cap
are split into .00/.01 parts. A done.txt marker (archive size +
unpacked total + part size) makes later picks skip the unpack;
audio conversion/cache then works as for a zip. Menu label comes
from the inner folder + [7Z] until unpacked, then title/artist.
Copy/LZMA/LZMA2 single-coder folders only (BCJ/Delta/PPMd
rejected); album art inside a 7z not shown yet. RAM was full:
7z header scratch and the song list moved to PSRAM (3.5K free).
Simulator --headless --strict, archive as given: listed, unpacked
(all 8 entries byte-exact vs host extraction), converted, cached,
autoplay 889/889, DONE; second run cache-loads and plays.
Gameplay video with sound rendered from the sim capture; audio
checked (151 s song, no clipping, peak 0.19). Regression: Attar
zip + Love Me Not RB3 still list; kernel list check clean.
Real-cart unpack time/SD writes, guitar, F18A, SGM: Craig's test.

# YARG Rhythm v0.19.0
Countdown lockup fixed -- root cause found (Craig, v0.16 real
cart: still locking up on "1" from the countdown). The PCM sample
list emitted its SGM AY accompaniment as command 4 after ending
the blank part, but in the kernel's active part AY is command 3
(active has no VDP-register command); command 4 there falls
through to `jp frame` and truncates the list at its second byte.
So on hardware every sample list did nothing: no recorded audio,
no picture diff, screen frozen on the last countdown list, from
v0.9.0 (when AY accompaniment was added) through v0.18.0. The
simulator's list model accepts 4 in either part, which is why
every sim test passed. Now emits 3; new test/kernel_list_check.py
walks lists.bin exactly as the kernel does (v0.18 lists: 4,608
truncating, 0 PCM lists reach the console; v0.19: none).
Combo fixed (Craig: combo number didn't look right in video):
combo/score now count notes, not strum groups (a 3-note chord is
+3), and the combo panel is widened to 56 px with a black backing
so the third/fourth digit is no longer eaten by the highway
through the 2-colour segment encoding. No cache format change.
Simulator --headless --strict: Visions cacheload + Love Me Not
convert/cacheload, held orange+Start through the pick, kernel
list check clean. Real cart/guitar/F18A/SGM are Craig's test.

