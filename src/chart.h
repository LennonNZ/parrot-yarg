// chart.h -- YARG/Clone Hero chart parsing, plain C (host-testable).
// Supports notes.chart (text: [Song] Resolution/Offset, [SyncTrack]
// B=milli-BPM, [ExpertSingle] etc N fret sustain; fret 0-4, 7=open)
// and notes.mid (PART GUITAR track, expert 96-100, hard 84-88,
// medium 72-76, easy 60-64; tempo meta 0x51). Notes become ms times.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#define CHART_MAX_NOTES 4096
#define CHART_MAX_TEMPOS 512
#define CHART_MAX_VOX 1024
#define CHART_MAX_DRUMS 2048
#define CHART_MAX_BASS 1536
typedef struct { int32_t ms; int32_t end_ms; uint8_t lane; uint8_t hit; } note_t; // lane 0-4, 5=open
typedef struct { int32_t tick; int32_t milli_bpm; } tempo_t;
// Auxiliary tracks from Rock Band .mid, for sound only: vocals carry
// real pitches, drums/bass carry the real rhythm. pitch = MIDI note
// (vox) or lane/kind (bass 0-5, drums 0 kick 1 snare 2 hat 3 tom
// 4 crash). dur is ms (ticks only while parsing).
typedef struct { int32_t ms; int16_t dur; uint8_t pitch; uint8_t kind; } aux_t;
typedef struct {
  note_t notes[CHART_MAX_NOTES]; int nnotes;
  tempo_t tempos[CHART_MAX_TEMPOS]; int ntempos;
  aux_t vox[CHART_MAX_VOX]; int nvox;
  aux_t drums[CHART_MAX_DRUMS]; int ndrums;
  aux_t bass[CHART_MAX_BASS]; int nbass;
  int resolution; int32_t offset_ms; int32_t length_ms;
  int key_pc; bool key_minor; // inferred from vocals, -1 = unknown
  char title[48]; char artist[48]; char diff[12];
  int diff_idx;                 // 0 Expert 1 Hard 2 Medium 3 Easy
  int diff_avail;               // bitmask, bit = 1<<diff_idx
  int diff_notes[4];            // notes charted at each difficulty
} chart_t;
static inline const char *chart_diff_name(int d) {
  static const char *dn[4] = {"Expert", "Hard", "Medium", "Easy"};
  return dn[d & 3];
}

static inline int32_t chart_tick_ms(const chart_t *c, int32_t tick) {
  // walk tempo map: ms = sum over segments dtick/res * 60000/bpm
  int64_t ms = c->offset_ms; int32_t prev = 0; int32_t bpm = 120000;
  for (int i = 0; i <= c->ntempos; i++) {
    int32_t t = i < c->ntempos ? c->tempos[i].tick : tick;
    if (t > tick) t = tick;
    if (t > prev) {
      ms += (int64_t)(t - prev) * 60000000LL / ((int64_t)c->resolution * bpm);
      prev = t;
    }
    if (i < c->ntempos && c->tempos[i].tick <= tick) bpm = c->tempos[i].milli_bpm;
    if (prev >= tick) break;
  }
  return (int32_t)ms;
}
static inline void chart_sort_aux(aux_t *a, int n) {
  for (int gap = n / 2; gap > 0; gap /= 2)
    for (int i = gap; i < n; i++) {
      aux_t v = a[i]; int j = i;
      while (j >= gap && a[j - gap].ms > v.ms) { a[j] = a[j - gap]; j -= gap; }
      a[j] = v;
    }
}
static inline void chart_finish(chart_t *c) {
  // sort notes by ms (insertion-ish qsort via simple shell sort)
  for (int gap = c->nnotes / 2; gap > 0; gap /= 2)
    for (int i = gap; i < c->nnotes; i++) {
      note_t v = c->notes[i]; int j = i;
      while (j >= gap && c->notes[j - gap].ms > v.ms) { c->notes[j] = c->notes[j - gap]; j -= gap; }
      c->notes[j] = v;
    }
  chart_sort_aux(c->vox, c->nvox);
  chart_sort_aux(c->drums, c->ndrums);
  chart_sort_aux(c->bass, c->nbass);
  c->length_ms = c->nnotes ? c->notes[c->nnotes - 1].end_ms + 2000 : 0;
  // Infer the key from the vocal pitches (duration-weighted pitch
  // classes against Krumhansl major/minor profiles) so lane tones
  // and the bass can be transposed into the song's actual key.
  // Carmilla's vocals are G minor; guessing A minor over them was
  // the main reason the old backing band sounded wrong.
  c->key_pc = -1; c->key_minor = true;
  if (c->nvox >= 20) {
    static const float prof_maj[12] =
      {6.35f,2.23f,3.48f,2.33f,4.38f,4.09f,2.52f,5.19f,2.39f,3.66f,2.29f,2.88f};
    static const float prof_min[12] =
      {6.33f,2.68f,3.52f,5.38f,2.60f,3.53f,2.54f,4.75f,3.98f,2.69f,3.34f,3.17f};
    float w[12] = {0};
    for (int i = 0; i < c->nvox; i++) {
      float d = c->vox[i].dur > 60 ? (float)c->vox[i].dur : 60.0f;
      w[c->vox[i].pitch % 12] += d;
    }
    float best = -1e30f;
    for (int minor = 0; minor < 2; minor++)
      for (int root = 0; root < 12; root++) {
        const float *p = minor ? prof_min : prof_maj;
        float mw = 0, mp = 0;
        for (int i = 0; i < 12; i++) { mw += w[i]; mp += p[i]; }
        mw /= 12; mp /= 12;
        float cov = 0, vw = 0, vp = 0;
        for (int i = 0; i < 12; i++) {
          float dw = w[(root + i) % 12] - mw, dp = p[i] - mp;
          cov += dw * dp; vw += dw * dw; vp += dp * dp;
        }
        float corr = cov / (vw > 0 && vp > 0 ? __builtin_sqrtf(vw * vp) : 1.0f);
        if (corr > best) { best = corr; c->key_pc = root; c->key_minor = minor != 0; }
      }
  }
}
static inline void chart_add(chart_t *c, int32_t tick, int lane, int32_t sustain) {
  if (c->nnotes >= CHART_MAX_NOTES || lane < 0 || lane > 5) return;
  note_t *n = &c->notes[c->nnotes++];
  n->ms = chart_tick_ms(c, tick);
  n->end_ms = sustain > 0 ? chart_tick_ms(c, tick + sustain) : n->ms;
  n->lane = (uint8_t)lane; n->hit = 0;
}
// Two passes over .chart text: tempos+resolution+difficulty counts
// first, then notes for the chosen difficulty section. want is
// 0 Expert..3 Easy, or -1 for the highest present (the default
// the difficulty menu starts on). An unavailable want falls back
// to the highest present, so a stale choice never breaks a song.
static inline const char *chart_parse_chart(chart_t *c, const char *text,
                                            size_t len, int want) {
  memset(c, 0, sizeof *c); c->resolution = 192;
  if (len >= 3 && (uint8_t)text[0] == 0xEF) { text += 3; len -= 3; } // UTF-8 BOM
  strcpy(c->diff, "Expert");
  const char *diffs[4] = {"ExpertSingle", "HardSingle", "MediumSingle", "EasySingle"};
  int want_diff = 0;
  for (int pass = 0; pass < 2; pass++) {
    char section[40] = "";
    size_t i = 0;
    while (i < len) {
      size_t j = i; while (j < len && text[j] != '\n') j++;
      char line[256]; size_t n = j - i; if (n > 255) n = 255;
      memcpy(line, text + i, n); line[n] = 0; i = j + 1;
      char *s = line; while (*s == ' ' || *s == '\t' || *s == '\r') s++;
      if (s[0] == '[') {
        char *e = strchr(s, ']'); if (e) { *e = 0; snprintf(section, sizeof section, "%s", s + 1); }
        continue;
      }
      if (pass == 0 && !strcmp(section, "Song")) {
        char *eq = strchr(s, '='); if (!eq) continue;
        if (!strncmp(s, "Resolution", 10)) c->resolution = atoi(eq + 1);
        else if (!strncmp(s, "Offset", 6)) { const char *v = eq + 1; while (*v == ' ') v++;
          int sign = 1; if (*v == '-') { sign = -1; v++; }
          int32_t whole = 0; while (*v >= '0' && *v <= '9') whole = whole * 10 + *v++ - '0';
          int32_t frac = 0, scale = 100;
          if (*v == '.') { v++; while (*v >= '0' && *v <= '9' && scale) { frac += (*v++ - '0') * scale; scale /= 10; } }
          c->offset_ms = sign * (whole * 1000 + frac); }
        else if (!strncmp(s, "Name", 4)) { char *q = strchr(eq, '"'); if (q) { snprintf(c->title, 48, "%s", q + 1); char *e2 = strchr(c->title, '"'); if (e2) *e2 = 0; } }
        else if (!strncmp(s, "Artist", 6)) { char *q = strchr(eq, '"'); if (q) { snprintf(c->artist, 48, "%s", q + 1); char *e2 = strchr(c->artist, '"'); if (e2) *e2 = 0; } }
      } else if (pass == 0) {
        // count notes per difficulty section for the menu
        for (int d = 0; d < 4; d++) if (!strcmp(section, diffs[d])) {
          const char *np = strstr(s, "= N ");
          long fret = np ? strtol(np + 4, NULL, 10) : -1;
          if (np && ((fret >= 0 && fret <= 4) || fret == 7))
            c->diff_notes[d]++;
          break;
        }
        if (!strcmp(section, "SyncTrack")) {
        long tick = strtol(s, NULL, 10);
        const char *bp = strstr(s, "= B ");
        long val = bp ? strtol(bp + 4, NULL, 10) : 0;
        if (bp && c->ntempos < CHART_MAX_TEMPOS && val > 0) {
          c->tempos[c->ntempos].tick = (int32_t)tick;
          c->tempos[c->ntempos].milli_bpm = (int32_t)val; c->ntempos++;
        }
        }
      } else if (pass == 1 && !strcmp(section, diffs[want_diff])) {
        long tick = strtol(s, NULL, 10);
        const char *np = strstr(s, "= N ");
        long fret = np ? strtol(np + 4, NULL, 10) : -1;
        const char *sp = np ? strchr(np + 4, ' ') : NULL;
        long sustain = sp ? strtol(sp + 1, NULL, 10) : 0;
        if (np) {
          int lane = fret == 7 ? 5 : (fret >= 0 && fret <= 4 ? (int)fret : -1);
          if (lane >= 0) chart_add(c, (int32_t)tick, lane, (int32_t)sustain);
        }
      }
    }
    if (pass == 0) { // difficulties present, then the chosen one
      c->diff_avail = 0;
      for (int d = 0; d < 4; d++)
        if (c->diff_notes[d] > 0) c->diff_avail |= 1 << d;
      if (!c->diff_avail) return "no Single guitar section";
      want_diff = (want >= 0 && want < 4 && (c->diff_avail & (1 << want)))
                      ? want : 0;
      while (!(c->diff_avail & (1 << want_diff))) want_diff++;
      c->diff_idx = want_diff;
      strcpy(c->diff, chart_diff_name(want_diff));
      if (c->resolution <= 0) c->resolution = 192;
    }
  }
  if (!c->nnotes) return "no notes in chart";
  chart_finish(c);
  return NULL;
}
// song.ini: name/artist/delay (ms)
static inline void chart_parse_ini(chart_t *c, const char *text, size_t len) {
  size_t i = 0;
  while (i < len) {
    size_t j = i; while (j < len && text[j] != '\n') j++;
    char line[256]; size_t n = j - i; if (n > 255) n = 255;
    memcpy(line, text + i, n); line[n] = 0; i = j + 1;
    char *eq = strchr(line, '='); if (!eq) continue;
    *eq = 0; char *v = eq + 1; while (*v == ' ') v++;
    char *e = v + strlen(v); while (e > v && (e[-1] == '\r' || e[-1] == ' ')) *--e = 0;
    char *k = line; while (*k == ' ') k++;
    for (char *p = k; *p; p++) *p = tolower((unsigned char)*p);
    char *ke = k + strlen(k); while (ke > k && ke[-1] == ' ') *--ke = 0;
    if (!strcmp(k, "name") && v[0]) snprintf(c->title, 48, "%s", v);
    else if (!strcmp(k, "artist") && v[0]) snprintf(c->artist, 48, "%s", v);
    else if (!strcmp(k, "delay")) c->offset_ms += atoi(v);
  }
}
// notes.mid: tempo map from track 0/all, notes from PART GUITAR (or first
// track with expert-range notes). VLQ, running status handled.
static inline uint32_t midi_vlq(const uint8_t *p, size_t len, size_t *used) {
  uint32_t v = 0; size_t i = 0;
  while (i < len && i < 5) { v = (v << 7) | (p[i] & 0x7F); if (!(p[i++] & 0x80)) break; }
  *used = i; return v;
}
typedef struct { int32_t tick, end; uint8_t pitch; } raw_note_t;
// Track name (first meta 0x03), walking events; "" if none.
static inline void midi_track_name(const uint8_t *d, size_t p, size_t end,
                                   char *out, size_t cap) {
  out[0] = 0; uint8_t status = 0;
  while (p < end) {
    size_t used; midi_vlq(d + p, end - p, &used); p += used;
    if (p >= end) break;
    if (d[p] & 0x80) status = d[p++];
    if (status == 0xFF) {
      if (p >= end) break;
      uint8_t meta = d[p++]; uint32_t ml = midi_vlq(d + p, end - p, &used); p += used;
      if (meta == 0x03) {
        size_t n = ml < cap - 1 ? ml : cap - 1;
        if (p + n <= end) { memcpy(out, d + p, n); out[n] = 0; }
        return;
      }
      p += ml;
    } else if (status == 0xF0 || status == 0xF7) {
      uint32_t ml = midi_vlq(d + p, end - p, &used); p += used + ml;
    } else {
      int hi = status & 0xF0;
      p += (hi == 0xC0 || hi == 0xD0) ? 1 : 2;
    }
  }
}
// want: 0 Expert..3 Easy, -1 = highest present (menu default);
// unavailable want falls back to highest present.
static inline const char *chart_parse_mid(chart_t *c, const uint8_t *d,
                                          size_t len, int want) {
  memset(c, 0, sizeof *c); c->resolution = 480; strcpy(c->diff, "Expert");
  if (len < 14 || memcmp(d, "MThd", 4)) return "not a MIDI file";
  int ntracks = (d[10] << 8) | d[11];
  c->resolution = (d[12] << 8) | d[13];
  if (c->resolution <= 0 || c->resolution & 0x8000) c->resolution = 480;
  // Pre-scan track names: Rock Band .mid (e.g. inside .rb3con) has
  // PART DRUMS/BASS/VOCALS in the same pitch ranges as PART GUITAR,
  // so gameplay notes must come from the guitar track only. The
  // other tracks are kept for sound: vocals have real pitches,
  // drums/bass the real rhythm. Prefer exact "PART GUITAR", else a
  // GUITAR track that is not REAL_GUITAR.
  int guitar_track = -1, guitar_fallback = -1;
  int vox_track = -1, harm_track = -1, drums_track = -1, bass_track = -1;
  {
    size_t pos = 14;
    for (int tr = 0; tr < ntracks && pos + 8 <= len; tr++) {
      if (memcmp(d + pos, "MTrk", 4)) break;
      uint32_t tlen = (d[pos+4]<<24)|(d[pos+5]<<16)|(d[pos+6]<<8)|d[pos+7];
      size_t p = pos + 8, end = p + tlen; if (end > len) end = len;
      char tname[32]; midi_track_name(d, p, end, tname, sizeof tname);
      if (!strcmp(tname, "PART GUITAR")) guitar_track = tr;
      else if (!strcmp(tname, "PART VOCALS")) vox_track = tr;
      else if (!strcmp(tname, "HARM1")) harm_track = tr;
      else if (!strcmp(tname, "PART DRUMS")) drums_track = tr;
      else if (!strcmp(tname, "PART BASS")) bass_track = tr;
      else if (guitar_fallback < 0 && strstr(tname, "GUITAR") &&
               !strstr(tname, "REAL")) guitar_fallback = tr;
      pos = end;
    }
    if (guitar_track < 0) guitar_track = guitar_fallback;
    if (vox_track < 0) vox_track = harm_track;
  }
  raw_note_t *raw = (raw_note_t *)c->notes; int nraw = 0; // reuse note storage
  // Two passes: pass 0 collects tempos and which drum/bass
  // difficulty ranges exist (highest present wins -- Carmilla's
  // drums top out at Hard 84-88, Love Me Not has Expert 96-100);
  // pass 1 collects the notes themselves.
  static uint8_t drum_seen[128], bass_seen[128];
  memset(drum_seen, 0, sizeof drum_seen);
  memset(bass_seen, 0, sizeof bass_seen);
  int drum_base = -1, bass_base = -1;
  int chosen = -1; // guitar difficulty, settled after pass 0
  for (int pass = 0; pass < 2; pass++) {
    if (pass == 1) {
      const int bases[4] = {96, 84, 72, 60};
      c->diff_avail = 0;
      for (int i = 0; i < 4; i++)
        if (c->diff_notes[i] > 0) c->diff_avail |= 1 << i;
      if (!c->diff_avail) return "no guitar notes in .mid";
      chosen = (want >= 0 && want < 4 && (c->diff_avail & (1 << want)))
                   ? want : 0;
      while (!(c->diff_avail & (1 << chosen))) chosen++;
      c->diff_idx = chosen;
      strcpy(c->diff, chart_diff_name(chosen));
      for (int i = 0; i < 4 && drum_base < 0; i++)
        for (int k = 0; k < 5; k++)
          if (drum_seen[bases[i] + k]) { drum_base = bases[i]; break; }
      for (int i = 0; i < 4 && bass_base < 0; i++)
        for (int k = 0; k < 5; k++)
          if (bass_seen[bases[i] + k]) { bass_base = bases[i]; break; }
    }
    size_t pos = 14;
    for (int tr = 0; tr < ntracks && pos + 8 <= len; tr++) {
      if (memcmp(d + pos, "MTrk", 4)) break;
      uint32_t tlen = (d[pos+4]<<24)|(d[pos+5]<<16)|(d[pos+6]<<8)|d[pos+7];
      size_t p = pos + 8, end = p + tlen; if (end > len) end = len;
      bool is_guitar = guitar_track < 0 || tr == guitar_track;
      int aux_kind = tr == vox_track ? 1 : tr == drums_track ? 2 :
                     tr == bass_track ? 3 : 0;
      int32_t tick = 0; uint8_t status = 0;
      int32_t on_tick[128]; for (int i = 0; i < 128; i++) on_tick[i] = -1;
      while (p < end) {
        size_t used; tick += (int32_t)midi_vlq(d + p, end - p, &used); p += used;
        if (p >= end) break;
        if (d[p] & 0x80) status = d[p++];
        if (status == 0xFF) {
          if (p >= end) break;
          uint8_t meta = d[p++]; uint32_t ml = midi_vlq(d + p, end - p, &used); p += used;
          if (pass == 0 && meta == 0x51 && ml == 3 && p + 3 <= end) {
            int32_t us = (d[p]<<16)|(d[p+1]<<8)|d[p+2];
            if (us > 0 && c->ntempos < CHART_MAX_TEMPOS) {
              c->tempos[c->ntempos].tick = tick;
              c->tempos[c->ntempos].milli_bpm = (int32_t)(60000000000LL / us);
              c->ntempos++;
            }
          }
          p += ml;
        } else if (status == 0xF0 || status == 0xF7) {
          uint32_t ml = midi_vlq(d + p, end - p, &used); p += used + ml;
        } else {
          int hi = status & 0xF0;
          int nbytes = (hi == 0xC0 || hi == 0xD0) ? 1 : 2;
          if (p + nbytes > end) break;
          uint8_t a = d[p], b = nbytes > 1 ? d[p+1] : 0; p += nbytes;
          int pitch = a & 127;
          if (pass == 0) {
            if (hi == 0x90 && b > 0) {
              if (aux_kind == 2) drum_seen[pitch] = 1;
              if (aux_kind == 3) bass_seen[pitch] = 1;
              if (is_guitar) {
                const int bases[4] = {96, 84, 72, 60};
                for (int i = 0; i < 4; i++)
                  if ((pitch >= bases[i] && pitch <= bases[i] + 4) ||
                      pitch == bases[i] - 1) { c->diff_notes[i]++; break; }
              }
            }
            continue;
          }
          if (!is_guitar && !aux_kind) continue;
          if (hi == 0x90 && b > 0) on_tick[pitch] = tick;
          else if (hi == 0x80 || (hi == 0x90 && b == 0)) {
            if (on_tick[pitch] < 0) continue;
            int32_t start = on_tick[pitch]; on_tick[pitch] = -1;
            int32_t dur = tick - start; if (dur > 30000) dur = 30000;
            if (is_guitar) {
              const int bases[4] = {96, 84, 72, 60};
              int base = bases[chosen];
              if ((pitch >= base - 1 && pitch <= base + 4) &&
                  nraw < CHART_MAX_NOTES) {
                raw[nraw].tick = start; raw[nraw].end = tick;
                raw[nraw].pitch = (uint8_t)pitch; nraw++;
              }
            } else if (aux_kind == 1) { // vocals: real pitches only
              if (pitch >= 40 && pitch <= 84 && c->nvox < CHART_MAX_VOX) {
                aux_t *v = &c->vox[c->nvox++];
                v->ms = start; v->dur = (int16_t)dur;
                v->pitch = (uint8_t)pitch; v->kind = 0;
              }
            } else if (aux_kind == 2) { // drums: kind 0-4
              if (drum_base >= 0 && pitch >= drum_base &&
                  pitch <= drum_base + 4 && c->ndrums < CHART_MAX_DRUMS) {
                aux_t *v = &c->drums[c->ndrums++];
                v->ms = start; v->dur = 0;
                v->pitch = (uint8_t)(pitch - drum_base); v->kind = 0;
              }
            } else if (aux_kind == 3) { // bass: lane 0-4, 5 = open
              int lane = bass_base < 0 ? -1 :
                pitch >= bass_base && pitch <= bass_base + 4 ?
                  pitch - bass_base :
                pitch == bass_base - 1 ? 5 : -1;
              if (lane >= 0 && c->nbass < CHART_MAX_BASS) {
                aux_t *v = &c->bass[c->nbass++];
                v->ms = start; v->dur = (int16_t)dur;
                v->pitch = (uint8_t)lane; v->kind = 0;
              }
            }
          }
        }
      }
      pos = end;
    }
  }
  // aux events were stored in ticks; convert with the tempo map
  {
    aux_t *sets[3] = {c->vox, c->drums, c->bass};
    int counts[3] = {c->nvox, c->ndrums, c->nbass};
    for (int s = 0; s < 3; s++)
      for (int i = 0; i < counts[s]; i++) {
        int32_t tick = sets[s][i].ms, dur = sets[s][i].dur;
        sets[s][i].ms = chart_tick_ms(c, tick);
        int32_t dms = chart_tick_ms(c, tick + dur) - sets[s][i].ms;
        sets[s][i].dur = (int16_t)(dms > 30000 ? 30000 : dms);
      }
  }
  const int bases[4] = {96, 84, 72, 60};
  int base = bases[chosen];
  // snapshot raw into tempos area is too small; convert in place from
  // the end: note_t and raw_note_t are both 12 bytes, fields differ,
  // so first copy tick/end/pitch to a compact pass via ms fields
  for (int i = 0; i < nraw; i++) {
    int32_t tick = raw[i].tick, end = raw[i].end; uint8_t pitch = raw[i].pitch;
    c->notes[i].ms = tick; c->notes[i].end_ms = end;
    c->notes[i].lane = pitch; c->notes[i].hit = 0;
  }
  c->nnotes = 0;
  // read snapshot fields before chart_add overwrites slot i (writes
  // only go to slots <= i because filtering only shrinks)
  for (int i = 0; i < nraw; i++) {
    int32_t tick = c->notes[i].ms, end = c->notes[i].end_ms;
    int pitch = c->notes[i].lane, lane = -1;
    if (pitch >= base && pitch <= base + 4) lane = pitch - base;
    else if (pitch == base - 1) lane = 5; // open
    if (lane >= 0) chart_add(c, tick, lane, end - tick);
  }
  if (!c->nnotes) return "no notes in .mid";
  chart_finish(c);
  return NULL;
}
// Built-in original demo chart (no copyrighted material): 120 BPM riff.
static inline void chart_demo(chart_t *c) {
  memset(c, 0, sizeof *c); c->resolution = 192;
  strcpy(c->title, "Parrot Demo Riff"); strcpy(c->artist, "Muse (original)");
  strcpy(c->diff, "Expert");
  c->diff_idx = 0; c->diff_avail = 1; c->diff_notes[0] = 256;
  c->tempos[0].tick = 0; c->tempos[0].milli_bpm = 132000; c->ntempos = 1;
  static const uint8_t riff[64] = {
    0,0,2,0, 0,0,3,2, 0,0,2,0, 4,3,2,1,
    0,0,2,0, 0,0,3,2, 1,1,2,3, 4,4,3,2,
    2,2,3,2, 1,1,2,1, 0,0,1,0, 2,3,4,3,
    0,0,2,0, 3,3,2,1, 0,2,0,2, 0,0,0,5};
  for (int rep = 0; rep < 4; rep++)
    for (int i = 0; i < 64; i++) {
      int tick = 768 + (rep * 64 + i) * 96; // eighth notes
      int sustain = (i % 16 == 15) ? 288 : 0;
      chart_add(c, tick, riff[i], sustain);
      if (i % 32 == 0 && riff[i] != 5) chart_add(c, tick, (riff[i] + 2) % 5, 0);
    }
  chart_finish(c);
}
