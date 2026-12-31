# .mogg proper-music prototype notes (independent check, 2026-12-31)

Main agent already has v0.4.0 in tree (stb_vorbis pushdata, PSRAM, 5945 Hz
PSG DAC, .ypNN cache). This folder is a host prototype/validation only;
nothing here overwrites src/.

## Craig's two files (extracted with extract.py, ffprobe + bench.c)
- Love Me Not: .mogg 10,843,422 B, header 3,788 B (v10), then plain OggS.
  Vorbis 44.1 kHz, 5 ch, 550 kbit/s, 213.2 s.
- Carmilla: .mogg 6,527,149 B, header 5,308 B (v10), then plain OggS.
  Vorbis 44.1 kHz, 10 ch, 960 kbit/s, 302.7 s.
- Neither is encrypted: skip header_size bytes, check "OggS", decode.
  Encrypted .mogg (no OggS there) must fall back to synth band.

## stb_vorbis (bench.c, pushdata, host)
- Love: setup_memory_required 253,424 B; opens in 256 KiB alloc, fails 128 KiB.
- Carmilla: setup 314,192 B; needs >256 KiB, 512 KiB alloc OK.
  => 512 KiB PSRAM alloc is right; do not shrink. Temp only 4 KiB,
     max_frame 1024, header consumed ~3.9 KB of first 128 KiB feed.
- Full decode+mixdown+5945 Hz resample: host 1.33 s / 1.82 s
  (~160x realtime host). RP2350 will be far slower and alloc+input are
  in PSRAM (latency), so measure conversion time on cart; cache is
  essential, progress screen + per-frame budget are the right shape.
  Pre-convert (not realtime decode) is correct: no decode jitter in play.
- Tremor (fixed-point) alternative: lowmem ~45 KB working RAM but
  ~2x CPU of main branch; main branch several hundred KB. RP2350 has
  FPU + 8 MB PSRAM, so stb_vorbis float is simpler/smaller to integrate
  (single file, pushdata, caller alloc). Only switch if cart conversion
  time is unacceptable. Code cost here: vorbis.c.o 254 KB object,
  elf text 169 KB total.

## DAC budget (examples/samples method, already used)
- 100 samples/list, LIST_T 59,750 + ~459 kernel = 60,209 T;
  rate = 100*3,579,545/60,209 = 5,945 Hz. Nyquist ~2.97 kHz:
  lo-fi but recognisable song; low-pass ~2.7 kHz before decimation
  is right (aliasing otherwise).
- 3 PSG tones parked period 1, dac3 512 levels (measured ladder).
  AY/SGM not needed for PCM and is worse (16 log levels/channel);
  keep SGM for synth fallback only.
- Picture diff must fill between samples (31 T/byte second part);
  blank part empty; lists safe to re-run. BACK_TO_BACK required.

## Output/cache sizes at 5,945 Hz, 8-bit levels
- Love: 1,267,506 samples => cache 1,267,526 B; PSRAM uint16 2.54 MB.
- Carmilla: 1,799,405 samples => cache 1,799,425 B; PSRAM 3.60 MB.
- PCM_MAX 3M samples = 504 s, uint16 at PSRAM+2 MB ends exactly at
  8 MB. Longer songs truncate: consider uint8 levels in PSRAM too
  (halves to 3 MB, allows ~1000 s / frees PSRAM) since cache is
  already 8-bit (>>1) and DAC error 0.027 >> 1/512 step anyway.
- Cache header YPC2 {rate,samples,src_size,mogg_size}: add a hash/CRC
  of .mogg header+first block — same stem+same sizes different song
  would false-hit. Split parts <=200 clusters is fine.
- Peak after current soft-clip: Love 0.566, Carmilla 0.399 (pre-norm),
  RMS ~0.13; normalise to peak ~240/255 as done. Equal mix of all
  stem channels works; no clipping observed.

## Risks to verify on cart
1. Conversion wall time (PSRAM alloc/input + float) for 10-ch Carmilla.
2. Cache write parts on real FAT (fs_create cluster cap) + reload hit.
3. A/V sync drift: song_ms tick 100/5945 vs list period; MAME ~0.5%
   fast is model-only, console rate above is the truth.
4. Encrypted .mogg fallback, >504 s song, no-PSRAM fallback.
