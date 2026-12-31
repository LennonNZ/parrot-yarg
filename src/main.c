// YARG-style 5-lane rhythm game for Parrot Cart (frame kernel).
// Charts: Rock Band .rb3con STFS packages and Clone Hero/YARG
// song .zip files (notes.chart/notes.mid + song.ini) in /YARG --
// loose .chart/.mid/.sng files are not shown in the chooser -- or
// the built-in original demo. Sound: the song's own audio
// (.mogg in an RB3 package, song.mp3/song.ogg in a zip),
// pre-converted in the plugin before play (stb_vorbis/minimp3
// decode, mixdown, resample to 10,749 Hz, one of 256 DAC levels a
// byte in PSRAM, cached in /YARG for next time) and played through
// the PSG as a DAC by the kernel's sample stream (333 T a sample,
// no gaps between lists; v0.20.0 sound-A fix, ported in v0.24.0).
// Without a usable .mogg, a synthesised
// band plays instead: PSG always, AY-3-8910 via the custom
// kernel's command 4 when an SGM is detected. See README.md.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <strings.h>
#include <math.h>
#include "pico/stdlib.h"
#include "cvframes.h"
#include "cvdiag.h"
#include "cvinput.h"
#include "cvsd.h"
#include "cvusb.h"
#include "yargkernel.h"
#include "handoff.h"
#include "frame.h"
#include "chart.h"
#include "cvpsram.h"
#include "vorbis.h"
#include "zip.h"
#include "lzma2_dec.h"
#include "minimp3.inc"
#include "pcm_table.h"          // made by tools/mkpcmtable.py

static uint8_t list[FRAME_LIST_MAX];
static cvin_t pad;
static fs_t fs;
static chart_t *chart_p;
#define chart (*chart_p)   // in PSRAM (90 KB of notes/tracks)
static char status[64] = "DEMO READY - FIRE TO PLAY";
static bool mounted, tried;

#define MAX_ENTRIES 48
typedef struct {
  fs_file_t f; char path[96]; char label[48]; uint32_t size;
  int zip_entry; // -1 loose, -2 .sng, -3 STFS, else entry in the one open zip
  bool is_mid;
  uint32_t sng_off; uint8_t sng_mask[16]; // .sng chart location+mask
  // STFS (.rb3con): .mid location inside the package + songs.dta info
  uint32_t stfs_base; uint8_t stfs_shift; bool stfs_consecutive;
  uint32_t stfs_mid_block;
  uint32_t stfs_mogg_block, stfs_mogg_size; bool stfs_mogg_consecutive;
  // extras in the package: album art (.png_xbox) and .milo_xbox
  uint32_t stfs_art_block, stfs_art_size; bool stfs_art_consecutive;
  bool stfs_has_milo;
  // zip song (zip_entry == -4): entry indices inside the .zip;
  // title/artist/album/genre/year below are shared with STFS
  int zip_chart, zip_ini, zip_audio, zip_art;
  bool is_7z; // solid 7z: unpacked to /YARG/<stem>.y7d on first pick
  int zip_stems[12]; int zip_nstems;  // Clone Hero multi-stem audio
  uint32_t zip_audio_size;  // total of all stems
  char stfs_title[48]; char stfs_artist[48];
  char stfs_album[48]; char stfs_genre[24]; int stfs_year;
} entry_t;
static entry_t *entries; // PSRAM (RAM is full; see main layout)
static int nentries, sel;
// .ypcm audio caches the plugin made on an earlier play (not shown
// in the chooser; matched to an RB3 file by stem)
typedef struct { fs_file_t f; char stem[64]; char dir[96]; int part; } cache_t;
static cache_t *caches;  // PSRAM (RAM is full; see main layout)
#define MAX_CACHES 64
static int ncaches;
static uint8_t *psram_base;          // NULL: no PSRAM, no PCM audio
// One sample slot of the kernel's stream (kernel.asm, a_pcm) is 333 T, and
// a list is 176 of them with picture bytes and 4 with the frame's chores.
#define PCM_SLOTS 176
#ifndef YARG_VOICING
#define YARG_VOICING 1             // voicings[]: 0 plain, 1 for a TV
#endif
#define CACHE_TAG (YARG_VOICING ? "YPCB" : "YPCA")  // the cache file's first bytes
// (v0.21-v0.23 caches were also "YPCA" but int16 at 5,950 Hz: the rate
// check in conv_try_cache rejects them, and voicing 1 writes "YPCB")
#define PCM_SAMPLES (PCM_SLOTS + 4)  // DAC samples a list
#define PCM_RATE 10749               // 3579545 / 333
// PSRAM from PCM_OFF up. While a song is decoded its mix is kept there in 12
// bits a sample (mix_get); finished, it is a pcm_table.h level a byte.
#define PCM_OFF 0x160000u
#define PCM_MAX_SAMPLES ((8u * 1024 * 1024 - PCM_OFF) / 3 * 2)
static uint8_t *pcm_levels;
static uint32_t pcm_samples;
static bool pcm_ready;               // play pcm_levels, not the synth band
static char cache_diag[24] = "";
static uint8_t *file_buf; static uint32_t file_cap;
static uint8_t secbuf[512];

static bool has_ext(const char *n, const char *e) {
  size_t a = strlen(n), b = strlen(e);
  return a >= b && !strcasecmp(n + a - b, e);
}
static void add_entry(const fs_file_t *f, const char *path, const char *label,
                      int zip_entry, uint32_t size) {
  if (!entries || nentries >= MAX_ENTRIES) return;
  entry_t *e = &entries[nentries++];
  memset(e, 0, sizeof *e);
  e->f = *f; e->zip_entry = zip_entry; e->size = size;
  e->is_mid = has_ext(label, ".mid");
  snprintf(e->path, sizeof e->path, "%s", path);
  snprintf(e->label, sizeof e->label, "%.47s", label);
}
static bool read_at(fs_file_t *f, uint32_t off, uint8_t *buf, uint32_t len) {
  if (fs_open(&fs, f) != FS_OK) return false;
  while (len) {
    uint32_t lba = fs_lba(&fs, off / 512);
    if (!lba || !cvsd_read(lba, secbuf)) return false;
    uint32_t n = 512 - off % 512; if (n > len) n = len;
    memcpy(buf, secbuf + off % 512, n); buf += n; off += n; len -= n;
  }
  return true;
}
// ---- STFS (Xbox 360 CON/LIVE/PIRS, e.g. Rock Band .rb3con) ----
// Read-only: find the .mid (PART GUITAR) and songs.dta (title/artist)
// in the file table; the .mogg audio is skipped like other stems.
// Data blocks are 4K, interleaved with hash tables every 170 blocks
// (one hash block per table, or two when block separation says so).
static uint32_t stfs_offset(uint32_t base, int shift, uint32_t block) {
  uint32_t b = block;
  static const uint32_t levels[3] = {170, 28900, 4913000};
  for (int i = 0; i < 3; i++) {
    b += ((block + levels[i]) / levels[i]) << shift;
    if (block < levels[i]) break;
  }
  return base + b * 4096;
}
static bool stfs_next_block(fs_file_t *f, uint32_t base, int shift,
                            uint32_t block, uint32_t *next) {
  uint32_t table = block / 170 * 170;
  uint32_t hash_off = stfs_offset(base, shift, table) - (4096u << shift);
  if (table && table % 28900 == 0) hash_off -= 4096u << shift;
  uint8_t e[24];
  if (!read_at(f, hash_off + (block % 170) * 0x18, e, sizeof e)) return false;
  *next = ((uint32_t)e[21] << 16) | ((uint32_t)e[22] << 8) | e[23];
  return true;
}
static bool stfs_read(fs_file_t *f, uint32_t base, int shift, bool consecutive,
                      uint32_t start_block, uint8_t *buf, uint32_t size) {
  uint32_t block = start_block, done = 0;
  while (done < size) {
    if (block == 0xFFFFFF) return false;
    uint32_t n = size - done; if (n > 4096) n = 4096;
    if (!read_at(f, stfs_offset(base, shift, block), buf + done, n))
      return false;
    done += n;
    if (done >= size) break;
    if (consecutive) block++;
    else if (!stfs_next_block(f, base, shift, block, &block)) return false;
  }
  return true;
}
static bool stfs_magic(fs_file_t *f) {
  uint8_t m[4]; fs_file_t ff = *f;
  return read_at(&ff, 0, m, 4) &&
         (!memcmp(m, "CON ", 4) || !memcmp(m, "LIVE", 4) ||
          !memcmp(m, "PIRS", 4));
}
// songs.dta: first name/artist, in either style:
//   (name "Love Me Not")  or  ('name' \n "Carmilla")
static void dta_field(const char *dta, const char *key, char *out, size_t cap) {
  out[0] = 0;
  size_t klen = strlen(key);
  for (const char *p = dta; (p = strstr(p, key)) != NULL; p += klen) {
    char before = p > dta ? p[-1] : '(';
    char after = p[klen];
    if (before != '(' && before != '\'' && before != '"') continue;
    if (after != '\'' && after != '"' && after != ' ' && after != '\n' &&
        after != '\t' && after != '\r') continue;
    const char *q = strchr(p + klen, '"');
    if (!q || q - p > 40) continue;
    const char *e = strchr(q + 1, '"');
    if (!e) return;
    size_t n = (size_t)(e - (q + 1)); if (n >= cap) n = cap - 1;
    memcpy(out, q + 1, n); out[n] = 0;
    return;
  }
}
static void add_stfs(const fs_file_t *f, const char *path, const char *label) {
  static uint8_t hdr[1024];
  fs_file_t ff = *f;
  if (f->size < 0xC000 || !read_at(&ff, 0, hdr, sizeof hdr)) return;
  if (memcmp(hdr, "CON ", 4) && memcmp(hdr, "LIVE", 4) &&
      memcmp(hdr, "PIRS", 4)) return;
  uint32_t header_size = ((uint32_t)hdr[0x340] << 24) | (hdr[0x341] << 16) |
                         (hdr[0x342] << 8) | hdr[0x343];
  uint32_t base = (header_size + 0xFFF) & ~0xFFFu;
  if (base < 0x1000 || base > 0x40000 || base >= (uint32_t)f->size) return;
  const uint8_t *vd = hdr + 0x379; // volume descriptor
  int shift = (base == 0xB000 || (vd[2] & 1)) ? 0 : 1;
  int ft_count = vd[3] | (vd[4] << 8);
  uint32_t ft_block = vd[5] | (vd[6] << 8) | ((uint32_t)vd[7] << 16);
  if (ft_count < 1 || ft_count > 64) return;
  uint32_t mid_block = 0, mid_size = 0, dta_block = 0, dta_size = 0;
  uint32_t mogg_block = 0, mogg_size = 0;
  uint32_t art_block = 0, art_size = 0;
  bool mid_consecutive = false, dta_consecutive = false, have_mid = false;
  bool mogg_consecutive = false, art_consecutive = false, has_milo = false;
  static uint8_t tbl[4096];
  for (int t = 0; t < ft_count; t++) {
    if (!read_at(&ff, stfs_offset(base, shift, ft_block + t), tbl, sizeof tbl))
      return;
    for (int i = 0; i < 64; i++) {
      const uint8_t *e = tbl + i * 64;
      char name[41]; memcpy(name, e, 40); name[40] = 0;
      if (!name[0] || (e[0x28] & 0x80)) continue; // empty or directory
      uint32_t start = e[0x2F] | (e[0x30] << 8) | ((uint32_t)e[0x31] << 16);
      uint32_t size = ((uint32_t)e[0x34] << 24) | (e[0x35] << 16) |
                      (e[0x36] << 8) | e[0x37];
      if (has_ext(name, ".mid") && !have_mid) {
        mid_block = start; mid_size = size;
        mid_consecutive = (e[0x28] & 0x40) != 0; have_mid = true;
      } else if (has_ext(name, ".mogg")) {
        mogg_block = start; mogg_size = size;
        mogg_consecutive = (e[0x28] & 0x40) != 0;
      } else if (has_ext(name, ".png_xbox")) {
        art_block = start; art_size = size;
        art_consecutive = (e[0x28] & 0x40) != 0;
      } else if (has_ext(name, ".milo_xbox")) {
        has_milo = true;   // lip-sync/venue data; noted, not rendered
      } else if (!strcasecmp(name, "songs.dta")) {
        dta_block = start; dta_size = size;
        dta_consecutive = (e[0x28] & 0x40) != 0;
      }
    }
  }
  if (!have_mid || !mid_size) return;
  int before = nentries;
  add_entry(f, path, label, -3, mid_size);
  if (nentries == before) return;
  entry_t *e = &entries[nentries - 1];
  e->is_mid = true; e->stfs_base = base; e->stfs_shift = (uint8_t)shift;
  e->stfs_consecutive = mid_consecutive; e->stfs_mid_block = mid_block;
  e->stfs_mogg_block = mogg_block; e->stfs_mogg_size = mogg_size;
  e->stfs_mogg_consecutive = mogg_consecutive;
  e->stfs_art_block = art_block; e->stfs_art_size = art_size;
  e->stfs_art_consecutive = art_consecutive;
  e->stfs_has_milo = has_milo;
  e->stfs_album[0] = e->stfs_genre[0] = 0; e->stfs_year = 0;
  e->stfs_title[0] = e->stfs_artist[0] = 0;
  if (dta_size && dta_size < 8192) {
    static uint8_t dta[8192];
    if (stfs_read(&ff, base, shift, dta_consecutive, dta_block, dta, dta_size)) {
      dta[dta_size] = 0;
      dta_field((char *)dta, "name", e->stfs_title, sizeof e->stfs_title);
      dta_field((char *)dta, "artist", e->stfs_artist, sizeof e->stfs_artist);
      dta_field((char *)dta, "album_name", e->stfs_album,
                sizeof e->stfs_album);
      { const char *g = strstr((char *)dta, "'genre'");
        if (g) { const char *q = strchr(g + 7, '\'');
          if (q) { const char *en = strchr(q + 1, '\'');
            if (en && en - q < 24) {
              memcpy(e->stfs_genre, q + 1, en - q - 1);
              e->stfs_genre[en - q - 1] = 0; } } }
        const char *y = strstr((char *)dta, "year_released");
        if (y) { const char *dgt = y + 13; while (*dgt && !isdigit((unsigned char)*dgt) && dgt - y < 24) dgt++; e->stfs_year = atoi(dgt); } }
      if (e->stfs_title[0]) {
        char lab[48];
        snprintf(lab, sizeof lab, "%.24s - %.10s [RB3]",
                 e->stfs_title, e->stfs_artist);
        snprintf(e->label, sizeof e->label, "%s", lab);
      }
    }
  }
}
// ---- song .zip (Clone Hero/YARG: notes.chart + song.ini +
// song.mp3/song.ogg + album.png in a folder inside the zip) ----
// The zip is never extracted whole: chart/ini/art are read out
// through the streaming inflate in zip.c, audio is fed to the
// decoder the same way during pre-conversion.
static zip_t zip_state;
static uint8_t *zip_window;  // PSRAM 32K inflate window
#define ZIP_WINDOW_OFF 0x148000u
static bool zip_file_read(void *ctx, uint32_t off, uint8_t *buf,
                          uint32_t len) {
  return read_at((fs_file_t *)ctx, off, buf, len);
}
static bool open_zip(entry_t *e) {
  return zip_window &&
         zip_open(&zip_state, zip_file_read, &e->f,
                  (uint32_t)e->f.size, zip_window) > 0;
}
static const char *base_name(const char *path) {
  const char *b = strrchr(path, '/');
  return b ? b + 1 : path;
}
// song.ini field into out (key matched case-insensitively)
static void ini_field(const char *ini, const char *key, char *out,
                      size_t cap) {
  out[0] = 0;
  size_t klen = strlen(key);
  for (const char *p = ini; *p; p++) {
    if (p != ini && p[-1] != '\n') continue;
    const char *q = p;
    while (*q == ' ' || *q == '\t') q++;
    if (strncasecmp(q, key, klen)) continue;
    q += klen;
    while (*q == ' ' || *q == '\t') q++;
    if (*q != '=') continue;
    q++;
    while (*q == ' ' || *q == '\t') q++;
    const char *e = q;
    while (*e && *e != '\n' && *e != '\r') e++;
    while (e > q && (e[-1] == ' ' || e[-1] == '\t')) e--;
    size_t n = (size_t)(e - q); if (n >= cap) n = cap - 1;
    memcpy(out, q, n); out[n] = 0;
    return;
  }
}
static void add_zip(const fs_file_t *f, const char *path,
                    const char *label) {
  if (!zip_window) return;
  fs_file_t ff = *f;
  int n = zip_open(&zip_state, zip_file_read, &ff, (uint32_t)f->size,
                   zip_window);
  if (n <= 0) return;
  int chart_i = -1, mid_i = -1, ini_i = -1, art_i = -1, audio_i = -1;
  int audio_rank = 99;
  int stem_i[12]; int nstem_cand = 0;
  for (int i = 0; i < n; i++) {
    const char *name = zip_state.entries[i].name;
    const char *base = base_name(name);
    uint32_t size = zip_state.entries[i].uncomp_size;
    if (!strcasecmp(base, "notes.chart")) chart_i = i;
    else if (!strcasecmp(base, "notes.mid")) mid_i = i;
    else if (!strcasecmp(base, "song.ini")) ini_i = i;
    else if (!strcasecmp(base, "album.png")) art_i = i;
    else if (art_i < 0 && has_ext(base, ".png")) art_i = i;
    if (has_ext(base, ".mp3") || has_ext(base, ".ogg")) {
      int rank = !strncasecmp(base, "song.", 5) ? 0 :
                 !strncasecmp(base, "guitar.", 7) ? 1 : 2;
      if (rank < audio_rank ||
          (rank == audio_rank && audio_i >= 0 &&
           size > zip_state.entries[audio_i].uncomp_size)) {
        audio_i = i; audio_rank = rank;
      }
      // Multi-stem Clone Hero/YARG zips carry the song split over
      // song/guitar/rhythm/bass/vocals/drums[_N]/keys .ogg files;
      // song.ogg alone is only the backing (Visions: mean -28 dB,
      // the quietest stem). Collect every stem to mix; preview
      // clips are not part of the song.
      static const char *stems[] = {"song.", "guitar.", "rhythm.",
        "bass.", "vocals.", "vocal.", "drums", "keys.", "crowd."};
      for (unsigned k = 0; k < sizeof stems / sizeof *stems; k++)
        if (!strncasecmp(base, stems[k], strlen(stems[k])) &&
            nstem_cand < 12) { stem_i[nstem_cand++] = i; break; }
    }
  }
  if (chart_i < 0) chart_i = mid_i;
  if (chart_i < 0) return;  // not a song zip
  uint32_t chart_size = zip_state.entries[chart_i].uncomp_size;
  if (!chart_size || chart_size > file_cap) return;
  bool is_mid = has_ext(zip_state.entries[chart_i].name, ".mid");
  // keep only stems in the chart's own folder
  const char *chart_name = zip_state.entries[chart_i].name;
  const char *chart_slash = strrchr(chart_name, '/');
  int chart_dir = chart_slash ? (int)(chart_slash - chart_name) : 0;
  int stems[12]; int nstems = 0; uint32_t audio_size = 0;
  for (int k = 0; k < nstem_cand; k++) {
    const char *nm = zip_state.entries[stem_i[k]].name;
    const char *sl = strrchr(nm, '/');
    int d = sl ? (int)(sl - nm) : 0;
    if (d != chart_dir || strncasecmp(nm, chart_name, chart_dir))
      continue;
    stems[nstems++] = stem_i[k];
    audio_size += zip_state.entries[stem_i[k]].uncomp_size;
  }
  if (!nstems && audio_i >= 0) {
    stems[0] = audio_i; nstems = 1;
    audio_size = zip_state.entries[audio_i].uncomp_size;
  }
  if (nstems) audio_i = stems[0];
  bool is_7z = zip_state.is_7z;
  int before = nentries;
  add_entry(f, path, label, -4, chart_size);
  if (nentries == before) return;
  entry_t *e = &entries[nentries - 1];
  e->is_mid = is_mid;
  e->zip_chart = chart_i; e->zip_ini = ini_i;
  e->zip_audio = audio_i; e->zip_art = art_i;
  e->is_7z = is_7z;
  e->zip_nstems = nstems;
  for (int k = 0; k < nstems; k++) e->zip_stems[k] = stems[k];
  e->zip_audio_size = audio_size;
  // a solid 7z is not random-access: song.ini is read after the
  // one-time unpack on first pick, not at scan (that would decode
  // most of the archive just to list it)
  if (!is_7z && ini_i >= 0 && zip_state.entries[ini_i].uncomp_size < 8192) {
    static uint8_t ini[8192];
    uint32_t ilen = zip_state.entries[ini_i].uncomp_size;
    // zip_state.ctx points at ff, still valid here
    if (zip_read(&zip_state, ini_i, 0, ini, ilen)) {
      ini[ilen] = 0;
      ini_field((char *)ini, "name", e->stfs_title,
                sizeof e->stfs_title);
      ini_field((char *)ini, "artist", e->stfs_artist,
                sizeof e->stfs_artist);
      ini_field((char *)ini, "album", e->stfs_album,
                sizeof e->stfs_album);
      ini_field((char *)ini, "genre", e->stfs_genre,
                sizeof e->stfs_genre);
      char year[16];
      ini_field((char *)ini, "year", year, sizeof year);
      e->stfs_year = atoi(year);
    }
  }
  if (e->stfs_title[0]) {
    char lab[48];
    snprintf(lab, sizeof lab, "%.24s - %.10s [%s]",
             e->stfs_title, e->stfs_artist, is_7z ? "7Z" : "ZIP");
    snprintf(e->label, sizeof e->label, "%s", lab);
  } else if (is_7z) {
    // label from the song folder inside the archive until unpacked
    char lab[48];
    const char *cn = zip_state.entries[chart_i].name;
    const char *sl = strrchr(cn, '/');
    snprintf(lab, sizeof lab, "%.*s [7Z]",
             sl ? (int)(sl - cn) : 24, cn);
    snprintf(e->label, sizeof e->label, "%s", lab);
  }
}
static void scan_dir(const char *path, int depth) {
  static fs_dir_t dirs[4];
  if (depth > 3) return;
  fs_dir_t *dir = &dirs[depth];
  if (fs_dir_open_path(&fs, dir, path) != FS_OK) return;
  fs_file_t e;
  while (fs_dir_next(&fs, dir, &e) == 1) {
    static char full[96];
    snprintf(full, sizeof full, "%s/%s", path, e.name);
    if (e.is_dir) scan_dir(full, depth + 1);
    else if (caches && ncaches < MAX_CACHES && strlen(e.name) > 5 &&
             (has_ext(e.name, ".ypcm") ||
              (e.name[strlen(e.name) - 5] == '.' &&
               (e.name[strlen(e.name) - 4] == 'y' ||
                e.name[strlen(e.name) - 4] == 'Y') &&
               (e.name[strlen(e.name) - 3] == 'p' ||
                e.name[strlen(e.name) - 3] == 'P') &&
               isdigit((unsigned char)e.name[strlen(e.name) - 2]) &&
               isdigit((unsigned char)e.name[strlen(e.name) - 1])))) {
      // audio cache: <stem>.yp00, .yp01, ... (parts, see conv code)
      cache_t *c = &caches[ncaches++];
      c->f = e;
      snprintf(c->stem, sizeof c->stem, "%.*s",
               (int)strlen(e.name) - 5, e.name);
      snprintf(c->dir, sizeof c->dir, "%s", path);
      c->part = has_ext(e.name, ".ypcm") ? -1
          : (e.name[strlen(e.name) - 2] - '0') * 10 +
            (e.name[strlen(e.name) - 1] - '0');
    }
    // RB3 packages and song zips in the chooser; loose
    // .chart/.mid/.sng files are skipped
    else if (has_ext(e.name, ".zip") || has_ext(e.name, ".7z"))
      add_zip(&e, full, e.name);
    else if (has_ext(e.name, ".rb3con") || has_ext(e.name, "_rb3con") ||
             has_ext(e.name, ".con"))
      add_stfs(&e, full, e.name);
    else if (e.size >= 0xC000 && stfs_magic(&e))
      add_stfs(&e, full, e.name); // STFS with some other/no extension
    if (nentries >= MAX_ENTRIES) return;
  }
}
// ---- 7z unpack (once, budgeted, to /YARG/<stem>.y7d/) ----
// A solid 7z song archive is one LZMA stream whose dictionary can
// be bigger than PSRAM (Craig's TBRB: 16 MB), so it cannot be
// random-read like a zip. On first pick each folder is decoded
// sequentially here, in frame-budgeted slices with a progress bar,
// writing every entry to /YARG/<stem>.y7d/<basename>. The PSRAM
// dictionary buffer is 6 MB; match sources older than that are
// fetched from the already-extracted files through a page cache
// (the decoder's histFetch hook). A done.txt marker (archive size
// + unpacked total) makes later picks skip straight to the chart;
// cancelling leaves no marker, so a partial unpack is redone.
static char unp_dir[96], unp_chart[32], unp_ini[32];
static char unp_stems[12][24];
static uint32_t unp_stem_sizes[12];
static void begin_unpack(entry_t *e);
static void unpack_frame(void);
static bool read_loose(const char *path, uint8_t *buf, uint32_t size) {
  fs_file_t f;
  if (fs_find(&fs, path, &f) != FS_OK || (uint32_t)f.size < size)
    return false;
  return read_at(&f, 0, buf, size);
}
// extracted entries bigger than fs_create's 256-cluster cap are
// split into parts like the audio cache: <basename>.00, .01, ...
static uint32_t unp_part_cap(void) {
  uint32_t cap = 200u << fs.spc_shift << 9;
  return cap > 1024u * 1024 ? 1024u * 1024 : cap;
}
static void unp_part_path(const char *base, uint32_t size, int part,
                          char *out, size_t cap) {
  if (size <= unp_part_cap())
    snprintf(out, cap, "%s/%s", unp_dir, base);
  else
    snprintf(out, cap, "%s/%s.%02d", unp_dir, base, part);
}
// read an extracted entry (single file or parts) into buf
static bool read_extracted(const char *base, uint8_t *buf,
                           uint32_t size) {
  uint32_t cap = unp_part_cap(), done = 0;
  for (int part = 0; done < size; part++) {
    char path[160];
    unp_part_path(base, size, part, path, sizeof path);
    uint32_t n = size - done;
    if (n > cap) n = cap;
    if (!read_loose(path, buf + done, n)) return false;
    done += n;
  }
  return true;
}
static bool read_entry(entry_t *e, uint32_t *len) {
  if (e->size > file_cap) return false;
  if (e->zip_entry == -3) { // STFS: extract the .mid only
    if (!stfs_read(&e->f, e->stfs_base, e->stfs_shift, e->stfs_consecutive,
                   e->stfs_mid_block, file_buf, e->size)) return false;
    *len = e->size; return true;
  }
  if (e->zip_entry == -4 && e->is_7z) { // extracted by begin_unpack
    if (!read_extracted(unp_chart, file_buf, e->size)) return false;
    *len = e->size; return true;
  }
  if (e->zip_entry == -4) { // zip song: inflate the chart out
    if (!open_zip(e) ||
        !zip_read(&zip_state, e->zip_chart, 0, file_buf, e->size))
      return false;
    *len = e->size; return true;
  }
  if (fs_open(&fs, &e->f) != FS_OK) return false;
  uint32_t done = 0;
  while (done < e->size) {
    uint32_t lba = fs_lba(&fs, done / 512);
    if (!lba || !cvsd_read(lba, secbuf)) return false;
    uint32_t n = e->size - done; if (n > 512) n = 512;
    memcpy(file_buf + done, secbuf, n); done += n;
  }
  *len = done; return true;
}
// sibling song.ini (same folder) for title/artist/delay
static void load_ini(entry_t *e) {
  if (e->zip_entry == -3) return; // songs.dta already parsed
  if (e->zip_entry == -4 && e->is_7z) { // extracted song.ini
    if (e->zip_ini < 0) return;
    static uint8_t ini[8192];
    char path[160];
    unp_part_path(unp_ini, 1, 0, path, sizeof path);
    fs_file_t f;
    if (fs_find(&fs, path, &f) != FS_OK || f.size >= sizeof ini) return;
    if (read_at(&f, 0, ini, (uint32_t)f.size)) {
      ini[f.size] = 0;
      chart_parse_ini(&chart, (char *)ini, (uint32_t)f.size);
    }
    return;
  }
  if (e->zip_entry == -4) {       // song.ini inside the zip
    if (e->zip_ini < 0 || !open_zip(e)) return;
    uint32_t ilen = zip_state.entries[e->zip_ini].uncomp_size;
    if (ilen >= 8192) return;
    static uint8_t ini[8192];
    if (zip_read(&zip_state, e->zip_ini, 0, ini, ilen)) {
      ini[ilen] = 0;
      chart_parse_ini(&chart, (char *)ini, ilen);
    }
    return;
  }
  char path[96]; snprintf(path, sizeof path, "%s", e->path);
  char *slash = strrchr(path, '/');
  if (slash) snprintf(slash + 1, sizeof path - (slash + 1 - path), "song.ini");
  fs_file_t f;
  if (fs_find(&fs, path, &f) != FS_OK || f.size > 8192) return;
  entry_t ie; ie.f = f; ie.zip_entry = -1; ie.size = (uint32_t)f.size;
  uint8_t *save = file_buf; uint32_t savecap = file_cap;
  static uint8_t buf[8192]; file_buf = buf; file_cap = sizeof buf;
  uint32_t len;
  if (read_entry(&ie, &len)) chart_parse_ini(&chart, (char *)buf, len);
  file_buf = save; file_cap = savecap;
}

// ---- game state ----
enum { ST_MENU, ST_PLAY, ST_DONE, ST_CONVERT, ST_DIFF };
static int state = ST_MENU;
static int32_t song_ms;         // chart time, starts at -2000 (count-in)
static int song_ms_acc;         // fractional ms remainder (1000/60)
static int score, combo, max_combo, hits, misses, judgement; // 0 none 1 perfect 2 good 3 miss
static int judge_timer, fret_mask, prev_fret_mask;
static uint32_t pad_disp_buttons; static int pad_disp_lx, pad_disp_ly; static bool pad_disp_present;
static int next_note;           // first not-yet-missed note index
static bool demo_loaded = true;
static int hit_flash[5], miss_flash;
typedef struct { int x, y, vx, vy, life; uint8_t col; } particle_t;
static particle_t particles[64];
static bool autoplay;
static bool sgm;                 // kernel probe: a Super Game Module
static bool sgm_band;            // keypad 9: its AY plays along with the recording
static bool f18a; // kernel probe: fire-report bit 2 (F18A palette loaded)
static int star_meter;          // 0..1000, activates at 500
static bool star_active, paused;
// Held-button guard at song start (Craig, v0.14: locked up as soon
// as the song started with orange pressed): non-fret guitar buttons
// already held when the song starts (menu pick grip, orange/L plus
// a shoulder/start/back) must not fire pause/star/solo edges into
// the first play frames. Clears once they are all released; frets
// themselves (incl. orange = L) are never guarded.
static bool gtr_guard;
// Difficulty select (Craig: if games have different levels, give
// an option): after a song loads, if its chart carries more than
// one guitar difficulty, ST_DIFF offers Easy/Medium/Hard/Expert
// (only the ones charted, with note counts) before audio
// conversion. Default is Expert/highest present; the last choice
// is remembered for the next song when that level exists there.
// Autoplay skips the screen (attract/demo flow unchanged).
static entry_t *diff_entry;
static int diff_sel;        // diff_idx highlighted, 0 Expert..3 Easy
static int diff_pref = -1;  // last chosen, -1 = highest present
static void begin_audio(entry_t *e);
#define GTR_GUARD_MASK (GP_PLUS | GP_MINUS | GP_R | GP_ZL | GP_ZR | \
                        GP_HOME | GP_CAPTURE | GP_LSTICK | GP_RSTICK)
static void audio_reset(void); // with the audio engine below

static void start_song(void) {
  for (int i = 0; i < chart.nnotes; i++) chart.notes[i].hit = 0;
  song_ms = -2000; song_ms_acc = 0; score = combo = max_combo = hits = misses = 0;
  judgement = judge_timer = next_note = 0;
  star_meter = 0; star_active = false; paused = false;
  gtr_guard = true;
  memset(particles, 0, sizeof particles);
  memset(hit_flash, 0, sizeof hit_flash); miss_flash = 0;
  audio_reset();
  state = ST_PLAY;
  static char note[48];
  snprintf(note, sizeof note, "YARG: %.12s %s", chart.title[0] ? chart.title : "chart", cache_diag);
  cvf_note(note);
}
static bool load_entry_diff(entry_t *e, int want) {
  uint32_t len;
  if (!read_entry(e, &len)) {
    snprintf(status, sizeof status, "FILE TOO BIG / WON'T OPEN");
    return false;
  }
  const char *err = e->is_mid ? chart_parse_mid(&chart, file_buf, len, want)
                              : chart_parse_chart(&chart, (char *)file_buf, len, want);
  if (err) { snprintf(status, sizeof status, "CHART: %s", err); return false; }
  load_ini(e);
  if ((e->zip_entry == -3 || e->zip_entry == -4) && e->stfs_title[0]) {
    snprintf(chart.title, 48, "%s", e->stfs_title);
    snprintf(chart.artist, 48, "%s", e->stfs_artist);
  }
  if (!chart.title[0]) snprintf(chart.title, 48, "%.47s", e->label);
  demo_loaded = false;
  snprintf(status, sizeof status, "%d NOTES %s", chart.nnotes, chart.diff);
  return true;
}
static bool load_entry(entry_t *e) { return load_entry_diff(e, -1); }
// Song loaded: offer the difficulty choice when there is one.
static void after_load(entry_t *e) {
  int n = 0;
  for (int d = 0; d < 4; d++) if (chart.diff_avail & (1 << d)) n++;
  if (n > 1 && !autoplay) {
    diff_entry = e;
    diff_sel = (diff_pref >= 0 && (chart.diff_avail & (1 << diff_pref)))
                   ? diff_pref : chart.diff_idx;
    state = ST_DIFF;
    snprintf(status, sizeof status, "CHOOSE DIFFICULTY");
  } else begin_audio(e);
}


// ---- in-plugin audio pre-conversion ----------------------------------
// On selecting an RB3 song the plugin itself converts the .mogg:
// stb_vorbis pushdata decode fed from the STFS package on the card,
// all stem channels mixed to mono, low-passed, resampled to the
// DAC rate and stored as DAC levels in PSRAM. The result is cached
// as <stem>.ypcm beside the song (a file the plugin made), so the
// next play just loads it. No computer-side conversion. Encrypted
// .mogg (no Ogg stream after the header) falls back to the synth
// band. Work is budgeted per frame so the task function, progress
// screen and RESET stay alive.
enum { CV_DECODE, CV_WRITE_CACHE, CV_LOAD_CACHE, CV_UNPACK };
static struct {
  entry_t *e;
  int phase, percent;
  int audio_kind;  // 0 Ogg Vorbis (.mogg/song.ogg), 1 MP3 (song.mp3)
  uint32_t zip_pos;  // sequential audio read inside a zip song
  fs_file_t stem_f;  // extracted 7z stem part being converted
  int stem_part;
  stb_vorbis *v;
  mp3dec_t mp3;
  uint8_t *in; uint32_t in_len, in_pos;  // PSRAM input buffer
  uint32_t block, block_off;           // sequential .mogg reader
  uint32_t mogg_left, mogg_total;
  int channels, rate_in;
  int fir_rate;                      // the input rate fir[] is made for
  uint32_t in_n, out_i, out_f;       // resampler: samples in, the next one out
  uint32_t out_idx; int peak;        // peak raw sample, for normalising
  uint32_t io_off, io_total;           // cache read/write progress
  fs_file_t cache_f; char cache_dir[96]; char cache_name[80];
  bool cache_open;
  // fs_create caps a file at 256 clusters, so the cache is split
  // into parts of at most 200 clusters (one part on a real card)
  int part; uint32_t part_cap, part_off, part_size;
  int stem_idx, nstems; uint32_t stems_done, stems_total;
  uint32_t mix_len;  // longest stem so far, in output samples
} conv;
#define CONV_IN_CAP (128u * 1024)
// (both inside file_buf, which nothing else uses while a song is decoded;
// the 7z unpacker keeps its history pages in file_buf's first 512 KB and
// its LZMA probs at PCM_OFF instead -- see unp_start_folder)
#define CONV_ALLOC_OFF 0x30000u
#define CONV_IN_OFF 0xB0000u

static void stem_of(const char *path, char *out, size_t cap) {
  const char *base = strrchr(path, '/');
  base = base ? base + 1 : path;
  snprintf(out, cap, "%s", base);
  char *dot = strrchr(out, '.');
  if (dot && (!strcasecmp(dot, ".rb3con") || !strcasecmp(dot, ".con") ||
              !strcasecmp(dot, ".zip") || !strcasecmp(dot, ".7z")))
    *dot = 0;
  size_t n = strlen(out);
  if (n > 7 && !strcasecmp(out + n - 7, "_rb3con")) out[n - 7] = 0;
}
static void dir_of(const char *path, char *out, size_t cap) {
  const char *slash = strrchr(path, '/');
  if (!slash || slash == path) snprintf(out, cap, "/");
  else snprintf(out, cap, "%.*s", (int)(slash - path), path);
}
static const char *fs_err_name(int r) {
  switch (r) {
    case FS_OK: return "OK"; case FS_EIO: return "CARD IO";
    case FS_ENOFS: return "NO FS"; case FS_ENOFILE: return "NO FILE/DIR";
    case FS_ECHAIN: return "CHAIN"; case FS_ENOTDIR: return "NOT DIR";
    case FS_EFULL: return "CARD/FOLDER FULL"; case FS_ENAME: return "BAD NAME";
    case FS_ENOWRITE: return "READ-ONLY"; default: return "FS ERROR";
  }
}
// The cache always lives in the plugin home /YARG, wherever the song
// was launched from, and the folder is made if it isn't there. Before
// v0.7.0 it was written beside the song but only ever scanned for in
// /YARG at start-up, so a song launched from elsewhere reconverted
// every play and the cache looked like it was never saved.
static int ensure_yarg_dir(void) {
  fs_file_t f;
  if (fs_find(&fs, "/YARG", &f) == FS_OK) return f.is_dir ? FS_OK : FS_ENOTDIR;
  static const uint16_t name[4] = {'Y','A','R','G'};
  bool made = false;
  fs_set_writer(&fs, cvsd_write);
  return fs_mkdir(&fs, "/", name, 4, &f, &made);
}
// Fresh cache scan of one folder (non-recursive), replacing any stale
// entries for that folder. Called before every cache lookup, not just
// at start-up, so a cache written earlier in the session is found.
static void scan_caches(const char *path) {
  if (!caches) return;
  for (int i = 0; i < ncaches;) {
    if (!strcasecmp(caches[i].dir, path)) caches[i] = caches[--ncaches];
    else i++;
  }
  static fs_dir_t dir;
  if (fs_dir_open_path(&fs, &dir, path) != FS_OK) return;
  fs_file_t e;
  while (fs_dir_next(&fs, &dir, &e) == 1) {
    size_t n = strlen(e.name);
    if (e.is_dir || n <= 5 || ncaches >= MAX_CACHES) continue;
    bool part = e.name[n-5]=='.' && (e.name[n-4]=='y'||e.name[n-4]=='Y') &&
      (e.name[n-3]=='p'||e.name[n-3]=='P') &&
      isdigit((unsigned char)e.name[n-2]) && isdigit((unsigned char)e.name[n-1]);
    if (!part && !has_ext(e.name, ".ypcm")) continue;
    cache_t *c = &caches[ncaches++];
    c->f = e;
    snprintf(c->stem, sizeof c->stem, "%.*s", (int)n - 5, e.name);
    snprintf(c->dir, sizeof c->dir, "%s", path);
    c->part = part ? (e.name[n-2]-'0')*10 + (e.name[n-1]-'0') : -1;
  }
}
static uint32_t entry_audio_size(entry_t *e) {
  return e->zip_entry == -4 ? e->zip_audio_size : e->stfs_mogg_size;
}
static int16_t mp3_pcm[MINIMP3_MAX_SAMPLES_PER_FRAME];
// read n bytes of the .mogg stream (sequential, across STFS blocks)
static bool read_opened(uint32_t off, uint8_t *buf, uint32_t len) {
  while (len) {
    uint32_t lba = fs_lba(&fs, off / 512);
    if (!lba || !cvsd_read(lba, secbuf)) return false;
    uint32_t n = 512 - off % 512; if (n > len) n = len;
    memcpy(buf, secbuf + off % 512, n); buf += n; off += n; len -= n;
  }
  return true;
}
static uint32_t mogg_read(uint8_t *buf, uint32_t n) {
  entry_t *e = conv.e;
  if (fs_open(&fs, &e->f) != FS_OK) return 0;
  uint32_t done = 0;
  while (done < n && conv.mogg_left) {
    if (conv.block_off >= 4096) {
      uint32_t next;
      if (e->stfs_mogg_consecutive) next = conv.block + 1;
      else if (!stfs_next_block(&e->f, e->stfs_base, e->stfs_shift,
                                conv.block, &next)) break;
      conv.block = next; conv.block_off = 0;
    }
    uint32_t chunk = 4096 - conv.block_off;
    if (chunk > n - done) chunk = n - done;
    if (chunk > conv.mogg_left) chunk = conv.mogg_left;
    if (!read_opened(stfs_offset(e->stfs_base, e->stfs_shift, conv.block) +
                         conv.block_off, buf + done, chunk))
      break;
    done += chunk; conv.block_off += chunk; conv.mogg_left -= chunk;
  }
  return done;
}
static uint32_t audio_read(uint8_t *buf, uint32_t n) {
  if (conv.e->zip_entry != -4) return mogg_read(buf, n);
  if (n > conv.mogg_left) n = conv.mogg_left;
  if (!n) return 0;
  if (conv.e->is_7z) { // extracted stem, sequential across parts
    uint32_t cap = unp_part_cap(), done = 0;
    while (done < n) {
      int part = (int)(conv.zip_pos / cap);
      if (part != conv.stem_part) {
        char path[160];
        unp_part_path(unp_stems[conv.stem_idx],
                      unp_stem_sizes[conv.stem_idx], part,
                      path, sizeof path);
        if (fs_find(&fs, path, &conv.stem_f) != FS_OK) return done;
        conv.stem_part = part;
      }
      uint32_t m = cap - conv.zip_pos % cap;
      if (m > n - done) m = n - done;
      if (!read_at(&conv.stem_f, conv.zip_pos % cap, buf + done, m))
        return done;
      done += m; conv.zip_pos += m;
    }
    conv.mogg_left -= n;
    return n;
  } else if (!zip_read(&zip_state, conv.e->zip_stems[conv.stem_idx],
                conv.zip_pos, buf, n))
    return 0;
  conv.zip_pos += n; conv.mogg_left -= n;
  return n;
}
static void conv_fill(void) {
  if (conv.in_pos) {
    memmove(conv.in, conv.in + conv.in_pos, conv.in_len - conv.in_pos);
    conv.in_len -= conv.in_pos; conv.in_pos = 0;
  }
  if (conv.in_len >= CONV_IN_CAP) return;
  conv.in_len += audio_read(conv.in + conv.in_len,
                            CONV_IN_CAP - conv.in_len);
}
// The mix while it's decoded, in PSRAM: 12 bits a sample, two samples in
// three bytes. A sign, a 3-bit range and 8 bits in it (as G.711's A-law, with
// four more bits), so quiet stems keep their detail: the error is 54 dB or
// more under the sound at any level, below the DAC's own.
static uint32_t mix_pack(int v) {
  uint32_t neg = v < 0 ? 0x800u : 0, a = (uint32_t)(v < 0 ? -v : v);
  if (a > 32767) a = 32767;
  if (a < 256) return neg | a;
  uint32_t seg = 1;
  while (a >> (seg + 8)) seg++;
  return neg | seg << 8 | (a >> (seg - 1) & 255);
}
static int mix_unpack(uint32_t c) {
  uint32_t seg = c >> 8 & 7, m = c & 255;
  int a = seg ? (int)((256 + m) << (seg - 1) | ((1u << (seg - 1)) >> 1))
              : (int)m;
  return c & 0x800 ? -a : a;
}
static int mix_get(uint32_t i) {
  const uint8_t *p = pcm_levels + i / 2 * 3;
  return mix_unpack(i & 1 ? (uint32_t)(p[1] >> 4 | p[2] << 4)
                          : (uint32_t)(p[0] | (p[1] & 15) << 8));
}
static void mix_put(uint32_t i, int v) {
  uint8_t *p = pcm_levels + i / 2 * 3;
  uint32_t c = mix_pack(v);
  if (i & 1) { p[1] = (uint8_t)((p[1] & 15) | c << 4); p[2] = (uint8_t)(c >> 4); }
  else { p[0] = (uint8_t)c; p[1] = (uint8_t)((p[1] & 0xF0) | c >> 8); }
}

// Resampling to PCM_RATE: a Kaiser-windowed sinc, each output sample made at
// its own time (the movie converter's way). Averaging the 4 or 5 input
// samples nearest, as this did before, puts them up to 11 us off, which is
// noise, and lets cymbals fold back as hiss. fir[] is half the (symmetric)
// kernel, FIR_OS points an input sample, blended between points.
#define FIR_TAPS 96
#define FIR_OS 16
static int16_t fir[FIR_TAPS / 2 * FIR_OS + 2];
static float fir_in[2 * FIR_TAPS];       // the last FIR_TAPS samples, twice
static float bessel_i0(float x) {
  float sum = 1, term = 1;
  for (int k = 1; k < 30; k++) { term *= x / (2 * k) * (x / (2 * k)); sum += term; }
  return sum;
}
static void conv_resample_start(void) {
  conv.fir_rate = 0; conv.in_n = conv.out_i = conv.out_f = 0;
  memset(fir_in, 0, sizeof fir_in);
}
static void conv_fir_make(void) {
  conv.fir_rate = conv.rate_in;
  // the middle of the roll-off, in cycles an input sample
  float low = conv.rate_in < PCM_RATE ? conv.rate_in : PCM_RATE;
  float fc = 0.455f * low / conv.rate_in;
  const float beta = 5.0f, i0b = bessel_i0(beta);
  for (int k = 0; k <= FIR_TAPS / 2 * FIR_OS + 1; k++) {
    float t = (float)k / FIR_OS, u = t / (FIR_TAPS / 2);
    float w = 6.2831853f * fc * t, h = 0;
    if (u < 1) h = (k ? sinf(w) / w : 1.0f) * bessel_i0(beta * sqrtf(1 - u * u)) / i0b;
    fir[k] = (int16_t)lrintf(h * 32767);
  }
}
static void conv_put(float out) {
  // stems are decoded one after another and summed here; scaled
  // down by sqrt(n) so the sum stays inside 16 bits
  float scale = conv.nstems > 1 ? 12000.0f / sqrtf((float)conv.nstems)
                                : 30000.0f;
  if (conv.out_idx >= PCM_MAX_SAMPLES) return;
  int raw = (int)lrintf(out * scale);
  if (conv.stem_idx > 0 && conv.out_idx < conv.mix_len)
    raw += mix_get(conv.out_idx);
  if (raw > 32000) raw = 32000;
  if (raw < -32000) raw = -32000;
  int dev = raw < 0 ? -raw : raw;
  if (dev > conv.peak) conv.peak = dev;
  mix_put(conv.out_idx++, raw);
}
static void conv_emit(float mono) {
  if (conv.fir_rate != conv.rate_in) conv_fir_make();
  uint32_t at = conv.in_n++ % FIR_TAPS;
  fir_in[at] = fir_in[at + FIR_TAPS] = mono;
  // an output sample at input time out_i + out_f / PCM_RATE, once the half
  // of the kernel after it is in
  while (conv.in_n >= conv.out_i + FIR_TAPS / 2 + 1) {
    // x[0..TAPS-1]: input samples out_i - TAPS/2 + 1 .. out_i + TAPS/2
    const float *x = fir_in + (conv.in_n % FIR_TAPS);
    uint32_t extra = conv.in_n - (conv.out_i + FIR_TAPS / 2 + 1);
    (void)extra;                         // (0: outputs keep up with inputs)
    float pos = (float)conv.out_f * FIR_OS / PCM_RATE;
    int i = (int)pos; float f = pos - i;
    float a = 0, b = 0;
    // before the output's time: distances frac, 1 + frac, ...
    const float *q = x + FIR_TAPS / 2 - 1; const int16_t *h = fir + i;
    for (int k = 0; k < FIR_TAPS / 2; k++, q--, h += FIR_OS) { a += *q * h[0]; b += *q * h[1]; }
    float sum = a + (b - a) * f;
    // after it: 1 - frac, 2 - frac, ...
    a = b = 0; q = x + FIR_TAPS / 2; h = fir + FIR_OS - i - 1;
    for (int k = 0; k < FIR_TAPS / 2; k++, q++, h += FIR_OS) { a += *q * h[1]; b += *q * h[0]; }
    sum += a + (b - a) * f;
    float low = conv.rate_in < PCM_RATE ? conv.rate_in : PCM_RATE;
    conv_put(sum * (2 * 0.455f / 32767.0f) * low / conv.rate_in);
    conv.out_f += conv.rate_in;
    conv.out_i += conv.out_f / PCM_RATE; conv.out_f %= PCM_RATE;
  }
}

// ---- the sound of it ----
// What the movie player found on a real console (A/B, 2026-11-10): even
// levels on the measured ladder, plain rounding, the whole 0.15 to 2.40
// swing and a limiter. Dither, error feedback, and picking levels by the
// partial sums between a sample's three writes all sounded worse there.
typedef struct {
  float hp_hz;                       // 2-pole high-pass, 0: none
  float shelf_db;                    // high shelf at 2.5 kHz
  float agc_max;                     // most a quiet passage is lifted
  float comp_at, comp_ratio, makeup; // compressor, on the RMS
  float limit;                       // look-ahead limiter: peaks to here are full scale
} voicing_t;
static const voicing_t voicings[] = {
    {0, 0, 1, 1, 1, 1, 0.70f},               // 0: the movie player's Music
    {70, 4.0f, 4, 0.14f, 3.0f, 3.8f, 0.70f}, // 1: for a TV's speaker
};
typedef struct { float b0, b1, b2, a1, a2, x1, x2, y1, y2; } biquad_t;
static float biquad(biquad_t *q, float x) {
  float y = q->b0 * x + q->b1 * q->x1 + q->b2 * q->x2 - q->a1 * q->y1 - q->a2 * q->y2;
  q->x2 = q->x1; q->x1 = x; q->y2 = q->y1; q->y1 = y;
  return y;
}
static biquad_t biquad_highpass(float hz) {
  float w = 6.2831853f * hz / PCM_RATE, c = cosf(w), al = sinf(w) / 1.4142f, a0 = 1 + al;
  return (biquad_t){(1 + c) / 2 / a0, -(1 + c) / a0, (1 + c) / 2 / a0, -2 * c / a0, (1 - al) / a0, 0, 0, 0, 0};
}
static biquad_t biquad_highshelf(float hz, float db) {
  float a = powf(10, db / 40), w = 6.2831853f * hz / PCM_RATE, c = cosf(w);
  float k = 2 * sqrtf(a) * sinf(w) / 1.4f, a0 = (a + 1) - (a - 1) * c + k;
  return (biquad_t){a * ((a + 1) + (a - 1) * c + k) / a0, -2 * a * ((a - 1) + (a + 1) * c) / a0,
                    a * ((a + 1) + (a - 1) * c - k) / a0, 2 * ((a - 1) - (a + 1) * c) / a0,
                    ((a + 1) - (a - 1) * c - k) / a0, 0, 0, 0, 0};
}
static void conv_finish_decode(void) {
  if (conv.v) { stb_vorbis_close(conv.v); conv.v = NULL; }
  pcm_samples = conv.out_idx > conv.mix_len ? conv.out_idx
                                            : conv.mix_len;
  if (conv.peak > 0) {
    const voicing_t *v = &voicings[YARG_VOICING];
    // Some songs' intros sit 25-30 dB under the chorus: a slow gain, one a
    // quarter second, lifts them part of the way, smoothed both ways so
    // it's down again before a loud entry. gain * 16 in a byte.
    static uint8_t agc[1765];
    const uint32_t blk = PCM_RATE / 4;
    uint32_t nblk = (pcm_samples + blk - 1) / blk;
    if (nblk > sizeof agc) nblk = sizeof agc;
    const float norm = 1.0f / conv.peak;
    for (uint32_t b = 0; b < nblk; b++) {
      if (!(b & 7)) cvf_task(time_us_32());
      float ss = 0; uint32_t n = 0;
      for (uint32_t i = b * blk; i < pcm_samples && i < (b + 1) * blk; i++, n++) {
        float y = mix_get(i) * norm;
        ss += y * y;
      }
      float rms = n ? sqrtf(ss / n) : 0, g = 1.0f;
      if (rms > 0.0012f) {
        g = powf(0.085f / rms, 0.7f);
        if (g < 1.0f) g = 1.0f;
        if (g > v->agc_max) g = v->agc_max;
      }
      agc[b] = (uint8_t)(g * 16.0f + 0.5f);
    }
    for (uint32_t b = 1; b < nblk; b++)
      agc[b] = (uint8_t)((agc[b] * 5 + agc[b - 1]) / 6);
    for (uint32_t b = nblk - 1; b-- > 0;)
      agc[b] = (uint8_t)((agc[b] * 5 + agc[b + 1]) / 6);
    biquad_t hp = biquad_highpass(v->hp_hz > 0 ? v->hp_hz : 1);
    biquad_t hs = biquad_highshelf(2500, v->shelf_db);
    const float atk = 1.0f - expf(-1.0f / (PCM_RATE * 0.005f));
    const float rel = 1.0f - expf(-1.0f / (PCM_RATE * 0.150f));
    const float lrel = 1.0f - expf(-1.0f / (PCM_RATE * 0.050f));
    enum { LA = 21 };                    // the limiter looks 2 ms ahead
    float ahead[LA + 1] = {0}, need[LA + 1];
    for (int k = 0; k <= LA; k++) need[k] = 1;
    float env = 0, cgain = 1, lg = 1;
    int busy = 0;                        // samples until need[] is all 1 again
    // the sound's sample i goes out LA later, so the bytes written stay
    // behind the 12-bit ones still to be read
    for (uint32_t i = 0; i < pcm_samples + LA; i++) {
      if (!(i & 2047)) cvf_task(time_us_32());
      float y = i < pcm_samples ? mix_get(i) * norm : 0;
      if (v->hp_hz > 0) y = biquad(&hp, y);
      if (v->shelf_db > 0) y = biquad(&hs, y);
      if (v->agc_max > 1) {
        uint32_t b = i / blk; if (b >= nblk) b = nblk - 1;
        uint32_t b2 = b + 1 < nblk ? b + 1 : b;
        float frac = (float)(i % blk) / blk;
        y *= (agc[b] + (agc[b2] - agc[b]) * frac) / 16.0f;
      }
      if (v->comp_ratio > 1) {
        float e = y * y;
        env += (e > env ? atk : rel) * (e - env);
        if (!(i & 7)) {                  // (the envelope is slow: 8 samples are nothing)
          float over = sqrtf(env) / v->comp_at;
          cgain = v->makeup * (over > 1 ? powf(over, 1 / v->comp_ratio - 1) : 1);
        }
        y *= cgain;
      }
      uint32_t at = i % (LA + 1);
      float ay = y < 0 ? -y : y;
      ahead[at] = y;
      need[at] = ay > v->limit ? v->limit / ay : 1;
      if (need[at] < 1) busy = LA + 1;
      float target = 1;
      if (busy) {
        busy--;
        for (int d = 0; d <= LA; d++) {  // d samples after the one going out
          float n = need[(at + 1 + d) % (LA + 1)];
          if (n < 1) { n += (1 - n) * d / LA; if (n < target) target = n; }
        }
      }
      if (target < lg) lg = target;
      else { lg += (1 - lg) * lrel; if (lg > target) lg = target; }
      if (i < LA) continue;
      y = ahead[(at + 1) % (LA + 1)] * lg / v->limit;
      int lv = (int)lrintf(127.5f + 127.5f * y);
      pcm_levels[i - LA] = (uint8_t)(lv < 0 ? 0 : lv > 255 ? 255 : lv);
    }
  }
  pcm_ready = pcm_samples > PCM_RATE;   // at least a second of audio
  if (!pcm_ready) { start_song(); return; }
  // cache it in /YARG for next time (best effort), in
  // parts of at most 200 clusters: <stem>.yp00, .yp01, ...
  char stem[64]; stem_of(conv.e->path, stem, sizeof stem);
  int dr = ensure_yarg_dir();
  if (dr != FS_OK) {
    snprintf(cache_diag, sizeof cache_diag, "cachefail%d", dr);
    snprintf(status, sizeof status, "CACHE DIR: %s", fs_err_name(dr));
    start_song(); return;
  }
  snprintf(conv.cache_dir, sizeof conv.cache_dir, "/YARG");
  snprintf(conv.cache_name, sizeof conv.cache_name, "%s", stem);
  conv.io_total = 20 + pcm_samples;  // one DAC index byte a sample
  conv.io_off = 0; conv.cache_open = false;
  conv.part = 0; conv.part_off = 0;
  conv.part_cap = 200u << fs.spc_shift << 9;
  if (conv.part_cap > 1024 * 1024) conv.part_cap = 1024 * 1024;
  fs_set_writer(&fs, cvsd_write);
  conv.phase = CV_WRITE_CACHE;
  snprintf(cache_diag, sizeof cache_diag, "cachewrite");
  snprintf(status, sizeof status, "SAVING AUDIO CACHE");
}
static bool conv_open_decoder(void) {
  conv.audio_kind = 0;
  if (conv.e->zip_entry == -4) {
    // song.mp3 / song.ogg inside the zip, streamed via inflate;
    // a 7z song's stems were extracted by begin_unpack instead
    if (conv.e->zip_audio < 0) return false;
    conv.zip_pos = 0;
    if (conv.e->is_7z) {
      char path[160];
      unp_part_path(unp_stems[conv.stem_idx],
                    unp_stem_sizes[conv.stem_idx], 0,
                    path, sizeof path);
      if (fs_find(&fs, path, &conv.stem_f) != FS_OK) return false;
      conv.stem_part = 0;
      conv.mogg_left = conv.mogg_total =
          unp_stem_sizes[conv.stem_idx];
    } else {
      if (!open_zip(conv.e)) return false;
      conv.mogg_left = conv.mogg_total =
          zip_state.entries[conv.e->zip_stems[conv.stem_idx]].uncomp_size;
    }
    conv.in = psram_base + CONV_IN_OFF; conv.in_len = conv.in_pos = 0;
    conv_fill();
    if (conv.in_len < 4) return false;
    if (memcmp(conv.in, "OggS", 4)) {
      // MP3 (minimp3 skips any ID3 tag itself)
      conv.audio_kind = 1;
      mp3dec_init(&conv.mp3);
      conv.channels = 0; conv.rate_in = 0;
      conv_resample_start();
      conv.out_idx = 0; if (!conv.stem_idx) conv.peak = 0;
      return true;
    }
    // Ogg Vorbis: fall through to the shared open below, with
    // conv.in already filled
    stb_vorbis_alloc alloc = {(char *)psram_base + CONV_ALLOC_OFF,
                              512 * 1024};
    int used = 0, err = 0;
    conv.v = stb_vorbis_open_pushdata(conv.in, conv.in_len, &used,
                                      &err, &alloc);
    if (!conv.v) return false;
    stb_vorbis_info info = stb_vorbis_get_info(conv.v);
    conv.channels = info.channels; conv.rate_in = info.sample_rate;
    if (conv.channels < 1 || conv.channels > 16 ||
        conv.rate_in < 8000 || conv.rate_in > 48000) {
      stb_vorbis_close(conv.v); conv.v = NULL; return false;
    }
    conv.in_pos = used;
    conv_resample_start();
    conv.out_idx = 0; if (!conv.stem_idx) conv.peak = 0;
    return true;
  }
  // .mogg header: version, header size, then (unencrypted) OggS
  uint8_t hdr[16];
  conv.block = conv.e->stfs_mogg_block; conv.block_off = 0;
  conv.mogg_left = conv.e->stfs_mogg_size;
  conv.mogg_total = conv.e->stfs_mogg_size;
  if (mogg_read(hdr, 16) < 16) return false;
  uint32_t hdr_size = hdr[4] | hdr[5] << 8 | hdr[6] << 16 |
                      (uint32_t)hdr[7] << 24;
  if (memcmp(hdr, "OggS", 4)) {
    if (hdr_size < 16 || hdr_size > 65536 ||
        hdr_size >= conv.e->stfs_mogg_size) return false;
    // skip the rest of the header, check the Ogg stream starts there
    uint32_t skip = hdr_size - 16;
    static uint8_t sink[4096];
    while (skip) {
      uint32_t n = skip > sizeof sink ? sizeof sink : skip;
      if (mogg_read(sink, n) < n) return false;
      skip -= n;
    }
  } else {  // bare Ogg: rewind
    conv.block = conv.e->stfs_mogg_block; conv.block_off = 0;
    conv.mogg_left = conv.e->stfs_mogg_size;
  }
  conv.in = psram_base + CONV_IN_OFF; conv.in_len = conv.in_pos = 0;
  conv_fill();
  if (conv.in_len < 4 || memcmp(conv.in, "OggS", 4)) return false;
  stb_vorbis_alloc alloc = {(char *)psram_base + CONV_ALLOC_OFF,
                            512 * 1024};
  int used = 0, err = 0;
  conv.v = stb_vorbis_open_pushdata(conv.in, conv.in_len, &used, &err,
                                    &alloc);
  if (!conv.v) return false;
  stb_vorbis_info info = stb_vorbis_get_info(conv.v);
  conv.channels = info.channels; conv.rate_in = info.sample_rate;
  if (conv.channels < 1 || conv.channels > 16 ||
      conv.rate_in < 8000 || conv.rate_in > 48000) {
    stb_vorbis_close(conv.v); conv.v = NULL; return false;
  }
  conv.in_pos = used;
  conv_resample_start();
  conv.out_idx = 0; if (!conv.stem_idx) conv.peak = 0;
  return true;
}
// One stem decoded: mix the next one in, or finish. A stem that
// will not open is skipped rather than losing the whole song.
static void conv_stem_done(void) {
  if (conv.v) { stb_vorbis_close(conv.v); conv.v = NULL; }
  if (conv.out_idx > conv.mix_len) conv.mix_len = conv.out_idx;
  conv.stems_done += conv.mogg_total;
  while (++conv.stem_idx < conv.nstems)
    if (conv_open_decoder()) return;
  conv_finish_decode();
}
// cache header: CACHE_TAG, rate, samples, source file size, .mogg size
static bool conv_try_cache(entry_t *e) {
  char stem[64], dir[96];
  stem_of(e->path, stem, sizeof stem);
  ensure_yarg_dir();
  scan_caches("/YARG");
  dir_of(e->path, dir, sizeof dir);
  if (strcasecmp(dir, "/YARG")) scan_caches(dir);
  else snprintf(dir, sizeof dir, "/YARG");
  for (int i = 0; i < ncaches; i++) {
    if (strcasecmp(caches[i].stem, stem) ||
        (strcasecmp(caches[i].dir, "/YARG") && strcasecmp(caches[i].dir, dir)) ||
        (caches[i].part != 0 && caches[i].part != -1)) continue;
    uint8_t hdr[20]; fs_file_t ff = caches[i].f;
    if (!read_at(&ff, 0, hdr, sizeof hdr) || memcmp(hdr, CACHE_TAG, 4))
      continue;  // older cache format: reconvert below
    uint32_t rate, samples, src, mogg;
    memcpy(&rate, hdr + 4, 4); memcpy(&samples, hdr + 8, 4);
    memcpy(&src, hdr + 12, 4); memcpy(&mogg, hdr + 16, 4);
    if (rate != PCM_RATE || !samples || samples > PCM_MAX_SAMPLES ||
        src != (uint32_t)e->f.size || mogg != entry_audio_size(e))
      continue;
    conv.io_total = 20 + samples; conv.io_off = 0;
    conv.part = 0; conv.part_off = 0; conv.cache_open = false;
    snprintf(conv.cache_name, sizeof conv.cache_name, "%s", stem);
    snprintf(conv.cache_dir, sizeof conv.cache_dir, "%s", caches[i].dir);
    pcm_samples = samples;
    conv.phase = CV_LOAD_CACHE;
    snprintf(status, sizeof status, "LOADING AUDIO CACHE");
    return true;
  }
  return false;
}
static void begin_audio(entry_t *e) {
  pcm_ready = false; pcm_samples = 0;
  memset(&conv, 0, sizeof conv);
  conv.e = e; conv.percent = 0;
  if (!psram_base || !entry_audio_size(e)) { start_song(); return; }
  state = ST_CONVERT;
  conv.nstems = e->zip_entry == -4 && e->zip_nstems > 0
      ? e->zip_nstems : 1;
  conv.stem_idx = 0; conv.stems_done = 0; conv.mix_len = 0;
  conv.stems_total = entry_audio_size(e);
  if (conv_try_cache(e)) return;
  snprintf(status, sizeof status, "CONVERTING AUDIO");
  { static char note[48];
    snprintf(note, sizeof note, "YARG: converting %.12s", chart.title);
    cvf_note(note); }
  conv.phase = CV_DECODE;
  if (!conv_open_decoder()) {
    snprintf(status, sizeof status, "AUDIO: SYNTH BAND");
    state = ST_MENU; start_song();
  }
}
// ---- 7z unpack implementation (see the note by unp_dir) ----
#define UNP_DIC_OFF (2u * 1024 * 1024)        // 6 MB dictionary buffer
#define UNP_DIC_SIZE (6u * 1024 * 1024)
#define UNP_PAGE 4096
#define UNP_PAGES 128                          // in file_buf (512 KB)
static struct {
  entry_t *e;
  int folder, entry_idx;
  uint32_t folder_out, pack_pos, pack_left;
  uint8_t *in; uint32_t in_len, in_pos;
  CLzma2Dec d2; CLzmaDec d1; bool dec_init;
  fs_file_t out_f;
  bool out_open, map_dirty;
  uint32_t entry_off;
  int part; uint32_t part_cap;
  uint8_t sec[512]; int sec_len; uint32_t sec_off;
  uint32_t total_done, total;
  uint32_t page_tag[UNP_PAGES];
  int page_age[UNP_PAGES], page_clock;
} unp;
static uint8_t *unp_probs;
static size_t unp_probs_used;
static void *unp_alloc(ISzAllocPtr p, size_t size) {
  (void)p;
  size = (size + 15) & ~(size_t)15;
  if (unp_probs_used + size > 512u * 1024) return NULL;
  void *r = unp_probs + unp_probs_used;
  unp_probs_used += size;
  return r;
}
static void unp_free(ISzAllocPtr p, void *a) { (void)p; (void)a; }
// history fetch: absolute offset within the current folder stream,
// served from the extracted entry files through a page cache
static int unp_hist_fetch(void *ctx, uint32_t abs_pos, uint8_t *buf,
                          uint32_t len) {
  (void)ctx;
  while (len) {
    uint32_t page = abs_pos / UNP_PAGE;
    uint32_t tag = page | ((uint32_t)unp.folder << 24);
    int slot = -1, oldest = 0;
    for (int i = 0; i < UNP_PAGES; i++) {
      if (unp.page_tag[i] == tag) { slot = i; break; }
      if (unp.page_age[i] < unp.page_age[oldest]) oldest = i;
    }
    if (slot < 0) {
      slot = oldest;
      uint8_t *pg = file_buf + (size_t)slot * UNP_PAGE;
      memset(pg, 0, UNP_PAGE);
      // find the entry holding this page and read what it has
      uint32_t at = page * UNP_PAGE;
      for (int i = 0; i < zip_state.nentries; i++) {
        zip_entry_t *en = &zip_state.entries[i];
        if (en->folder != unp.folder) continue;
        if (at < en->folder_off ||
            at >= en->folder_off + en->uncomp_size) continue;
        uint32_t off = at - en->folder_off;
        // the page may span a part boundary: fill it in pieces
        uint32_t filled = 0;
        while (filled < UNP_PAGE && off + filled < en->uncomp_size) {
          int part = (int)((off + filled) / unp.part_cap);
          char path[160];
          unp_part_path(base_name(en->name), en->uncomp_size, part,
                        path, sizeof path);
          fs_file_t pf;
          if (fs_find(&fs, path, &pf) != FS_OK) return 0;
          uint32_t within = (off + filled) % unp.part_cap;
          uint32_t n = unp.part_cap - within;
          if (n > UNP_PAGE - filled) n = UNP_PAGE - filled;
          if (n > en->uncomp_size - off - filled)
            n = en->uncomp_size - off - filled;
          if (!read_at(&pf, within, pg + filled, n)) return 0;
          filled += n;
        }
        unp.map_dirty = true;
        break;
      }
      unp.page_tag[slot] = tag;
    }
    unp.page_age[slot] = ++unp.page_clock;
    uint32_t within = abs_pos % UNP_PAGE;
    uint32_t n = UNP_PAGE - within;
    if (n > len) n = len;
    memcpy(buf, file_buf + (size_t)slot * UNP_PAGE + within, n);
    buf += n; abs_pos += n; len -= n;
  }
  return 1;
}
static bool unp_flush_sector(void) {
  if (!unp.sec_len) return true;
  memset(unp.sec + unp.sec_len, 0, 512 - unp.sec_len);
  if (unp.map_dirty) {
    if (fs_open(&fs, &unp.out_f) != FS_OK) return false;
    unp.map_dirty = false;
  }
  fs_set_writer(&fs, cvsd_write);
  if (fs_write_sec(&fs, unp.sec_off / 512, unp.sec) != FS_OK)
    return false;
  unp.sec_off += 512; unp.sec_len = 0;
  return true;
}
static bool unp_write(const uint8_t *buf, uint32_t len) {
  while (len) {
    uint32_t n = 512 - unp.sec_len;
    if (n > len) n = len;
    memcpy(unp.sec + unp.sec_len, buf, n);
    unp.sec_len += (int)n; buf += n; len -= n;
    if (unp.sec_len == 512 && !unp_flush_sector()) return false;
  }
  return true;
}
static bool unp_open_part(int idx, int part) {
  zip_entry_t *en = &zip_state.entries[idx];
  char name[48];
  if (en->uncomp_size <= unp.part_cap)
    snprintf(name, sizeof name, "%s", base_name(en->name));
  else
    snprintf(name, sizeof name, "%s.%02d", base_name(en->name), part);
  uint32_t size = en->uncomp_size - (uint32_t)part * unp.part_cap;
  if (size > unp.part_cap) size = unp.part_cap;
  uint16_t name16[64]; int nn = 0;
  for (const char *p = name; *p && nn < 63; p++)
    name16[nn++] = (uint8_t)*p;
  fs_set_writer(&fs, cvsd_write);
  bool made = false;
  int cr = fs_create(&fs, unp_dir, name16, nn, size,
                     &unp.out_f, &made);
  if (cr == FS_OK && (uint32_t)unp.out_f.size != size) {
    fs_delete(&fs, unp_dir, name16, nn);
    cr = fs_create(&fs, unp_dir, name16, nn, size,
                   &unp.out_f, &made);
  }
  if (cr != FS_OK || fs_open(&fs, &unp.out_f) != FS_OK) return false;
  unp.part = part;
  unp.out_open = true; unp.map_dirty = false;
  unp.sec_len = 0; unp.sec_off = 0;
  return true;
}
static bool unp_open_entry(int idx) {
  unp.entry_off = 0;
  return unp_open_part(idx, 0);
}
static bool unp_start_folder(int folder) {
  zip_folder_t *fo = &zip_state.folders[folder];
  unp.folder = folder; unp.folder_out = 0;
  unp.pack_pos = fo->pack_off; unp.pack_left = fo->pack_size;
  unp.in_len = unp.in_pos = 0;
  unp.dec_init = false;
  for (int i = 0; i < UNP_PAGES; i++) unp.page_tag[i] = 0xFFFFFFFFu;
  if (fo->coder == ZIP_CODER_COPY) { unp.dec_init = true; return true; }
  unp_probs = psram_base + PCM_OFF;  // not file_buf: its first 512 KB
  // is the history page cache; PCM isn't made until after the unpack,
  // and 512 KB of probs fits before the 6 MB dictionary at 2 MB
  unp_probs_used = 0;
  ISzAlloc alloc = {unp_alloc, unp_free};
  uint8_t *dic = psram_base + UNP_DIC_OFF;
  if (fo->coder == ZIP_CODER_LZMA2) {
    Lzma2Dec_CONSTRUCT(&unp.d2);
    if (Lzma2Dec_AllocateProbs(&unp.d2, fo->props[0], &alloc))
      return false;
    unp.d2.decoder.dic = dic; unp.d2.decoder.dicBufSize = UNP_DIC_SIZE;
    unp.d2.decoder.histFetch = unp_hist_fetch;
    Lzma2Dec_Init(&unp.d2);
  } else {
    LzmaDec_CONSTRUCT(&unp.d1);
    if (LzmaDec_AllocateProbs(&unp.d1, fo->props, fo->props_size,
                              &alloc))
      return false;
    unp.d1.dic = dic; unp.d1.dicBufSize = UNP_DIC_SIZE;
    unp.d1.histFetch = unp_hist_fetch;
    LzmaDec_Init(&unp.d1);
  }
  unp.dec_init = true;
  return true;
}
static void unpack_fail(const char *why) {
  snprintf(status, sizeof status, "7Z UNPACK: %s", why);
  state = ST_MENU;
}
static void unpack_finish(void) {
  // marker last: its presence means the extraction completed
  char marker[64];
  int mlen = snprintf(marker, sizeof marker, "Y7D1 %u %u %u\n",
                      (unsigned)unp.e->f.size, unp.total,
                      unp.part_cap);
  uint16_t name16[16]; const char *nm = "done.txt"; int nn = 0;
  for (const char *p = nm; *p; p++) name16[nn++] = (uint8_t)*p;
  fs_set_writer(&fs, cvsd_write);
  bool made = false; fs_file_t f;
  int cr = fs_create(&fs, unp_dir, name16, nn, 64, &f, &made);
  if (cr == FS_OK && (uint32_t)f.size != 64) {
    fs_delete(&fs, unp_dir, name16, nn);
    cr = fs_create(&fs, unp_dir, name16, nn, 64, &f, &made);
  }
  if (cr != FS_OK || fs_open(&fs, &f) != FS_OK) {
    unpack_fail("MARKER WRITE");
    return;
  }
  uint8_t sec[512]; memset(sec, 0, sizeof sec);
  memcpy(sec, marker, mlen);
  if (fs_write_sec(&fs, 0, sec) != FS_OK) {
    unpack_fail("MARKER WRITE");
    return;
  }
  entry_t *e = unp.e;
  if (load_entry(e)) {
    if (chart.title[0])
      snprintf(e->label, sizeof e->label, "%.24s - %.10s [7Z]",
               chart.title, chart.artist);
    after_load(e);
  } else state = ST_MENU;
}
// one frame of unpacking (budgeted like conversion)
static void unpack_frame(void) {
  uint32_t deadline = time_us_32() + 30000;
  uint8_t *out = psram_base + CONV_IN_OFF + CONV_IN_CAP; // 32K scratch
  while (time_us_32() < deadline) {
    if (unp.entry_idx >= zip_state.nentries) { unpack_finish(); return; }
    zip_entry_t *en = &zip_state.entries[unp.entry_idx];
    if (!unp.out_open) {
      if (en->folder != unp.folder &&
          !unp_start_folder(en->folder)) {
        unpack_fail("DECODER");
        return;
      }
      if (!unp_open_entry(unp.entry_idx)) {
        unpack_fail("CREATE FILE");
        return;
      }
    }
    // decode one chunk of the folder stream
    if (unp.in_pos >= unp.in_len) {
      uint32_t n = unp.pack_left;
      if (n > CONV_IN_CAP) n = CONV_IN_CAP;
      if (!n) { unpack_fail("SHORT ARCHIVE"); return; }
      if (!read_at(&unp.e->f, unp.pack_pos, unp.in, n)) {
        unpack_fail("CARD READ");
        return;
      }
      unp.map_dirty = true; // read_at remapped fs to the archive
      unp.pack_pos += n; unp.pack_left -= n;
      unp.in_len = n; unp.in_pos = 0;
    }
    zip_folder_t *fo = &zip_state.folders[unp.folder];
    uint32_t want = fo->unpack_size - unp.folder_out;
    if (want > 32768) want = 32768;
    size_t dl = want, sl = unp.in_len - unp.in_pos;
    ELzmaStatus st = LZMA_STATUS_NOT_FINISHED;
    SRes res = SZ_OK;
    if (fo->coder == ZIP_CODER_COPY) {
      dl = sl < want ? sl : want;
      memcpy(out, unp.in + unp.in_pos, dl);
      sl = dl;
    } else if (fo->coder == ZIP_CODER_LZMA2) {
      res = Lzma2Dec_DecodeToBuf(&unp.d2, out, &dl,
                                 unp.in + unp.in_pos, &sl,
                                 LZMA_FINISH_ANY, &st);
    } else {
      res = LzmaDec_DecodeToBuf(&unp.d1, out, &dl,
                                unp.in + unp.in_pos, &sl,
                                LZMA_FINISH_ANY, &st);
    }
    if (res) {
      static char why[40];
      snprintf(why, sizeof why, "BAD DATA %d AT %u", (int)res,
               unp.folder_out);
      unpack_fail(why);
      return;
    }
    unp.in_pos += (uint32_t)sl;
    if (!dl && !sl) {
      if (unp.pack_left) { unp.in_len = unp.in_pos = 0; continue; }
      unpack_fail("SHORT ARCHIVE");
      return;
    }
    // write the chunk, splitting at entry boundaries
    uint32_t done = 0;
    while (done < dl) {
      en = &zip_state.entries[unp.entry_idx];
      uint32_t n = en->uncomp_size - unp.entry_off;
      uint32_t part_left = unp.part_cap -
          (unp.entry_off - (uint32_t)unp.part * unp.part_cap);
      if (n > part_left) n = part_left;
      if (n > dl - done) n = (uint32_t)dl - done;
      if (n && !unp_write(out + done, n)) {
        unpack_fail("CARD WRITE");
        return;
      }
      done += n; unp.entry_off += n;
      unp.folder_out += n; unp.total_done += n;
      if (unp.entry_off < en->uncomp_size &&
          unp.entry_off >= (uint32_t)(unp.part + 1) * unp.part_cap) {
        if (!unp_flush_sector() ||
            !unp_open_part(unp.entry_idx, unp.part + 1)) {
          unpack_fail("CREATE FILE");
          return;
        }
      }
      if (unp.entry_off >= en->uncomp_size) {
        if (!unp_flush_sector()) { unpack_fail("CARD WRITE"); return; }
        unp.out_open = false;
        unp.entry_idx++;
        if (done < dl) {
          // next entry is in this same folder chunk
          if (unp.entry_idx >= zip_state.nentries ||
              zip_state.entries[unp.entry_idx].folder != unp.folder) {
            unpack_fail("ENTRY MISMATCH");
            return;
          }
          if (!unp_open_entry(unp.entry_idx)) {
            unpack_fail("CREATE FILE");
            return;
          }
        }
      }
    }
    conv.percent = unp.total
        ? (int)((uint64_t)unp.total_done * 100 / unp.total) : 100;
    cvf_task(time_us_32());
  }
}
static void begin_unpack(entry_t *e) {
  memset(&conv, 0, sizeof conv);
  conv.e = e; conv.phase = CV_UNPACK; conv.percent = 0;
  pcm_ready = false;
  if (!psram_base || !open_zip(e)) {
    snprintf(status, sizeof status, "7Z WON'T OPEN");
    state = ST_MENU;
    return;
  }
  char stem[64];
  stem_of(e->path, stem, sizeof stem);
  snprintf(unp_dir, sizeof unp_dir, "/YARG/%.80s.y7d", stem);
  snprintf(unp_chart, sizeof unp_chart, "%s",
           base_name(zip_state.entries[e->zip_chart].name));
  unp_ini[0] = 0;
  if (e->zip_ini >= 0)
    snprintf(unp_ini, sizeof unp_ini, "%s",
             base_name(zip_state.entries[e->zip_ini].name));
  for (int i = 0; i < e->zip_nstems && i < 12; i++) {
    snprintf(unp_stems[i], sizeof unp_stems[i], "%s",
             base_name(zip_state.entries[e->zip_stems[i]].name));
    unp_stem_sizes[i] =
        zip_state.entries[e->zip_stems[i]].uncomp_size;
  }
  uint32_t total = 0;
  for (int i = 0; i < zip_state.nentries; i++)
    total += zip_state.entries[i].uncomp_size;
  // already unpacked? marker + chart size check
  char path[144], marker[64], want[64];
  snprintf(path, sizeof path, "%s/done.txt", unp_dir);
  snprintf(want, sizeof want, "Y7D1 %u %u %u\n",
           (unsigned)e->f.size, total, unp_part_cap());
  if (read_loose(path, (uint8_t *)marker, strlen(want)) &&
      !memcmp(marker, want, strlen(want))) {
    if (load_entry(e)) {
      if (chart.title[0])
        snprintf(e->label, sizeof e->label, "%.24s - %.10s [7Z]",
                 chart.title, chart.artist);
      after_load(e);
    } else state = ST_MENU;
    return;
  }
  if (ensure_yarg_dir() != FS_OK) {
    snprintf(status, sizeof status, "7Z: /YARG NOT WRITABLE");
    state = ST_MENU;
    return;
  }
  { // make /YARG/<stem>.y7d
    char dirname[96];
    snprintf(dirname, sizeof dirname, "%.80s.y7d", stem);
    uint16_t name16[96]; int nn = 0;
    for (const char *p = dirname; *p && nn < 95; p++)
      name16[nn++] = (uint8_t)*p;
    fs_file_t f; bool made = false;
    fs_set_writer(&fs, cvsd_write);
    int cr = fs_mkdir(&fs, "/YARG", name16, nn, &f, &made);
    if (cr != FS_OK && fs_find(&fs, unp_dir, &f) != FS_OK) {
      snprintf(status, sizeof status, "7Z: %s", fs_err_name(cr));
      state = ST_MENU;
      return;
    }
  }
  memset(&unp, 0, sizeof unp);
  unp.e = e; unp.folder = -1; unp.entry_idx = 0;
  unp.part_cap = unp_part_cap();
  unp.total = total;
  unp.in = psram_base + CONV_IN_OFF;
  snprintf(chart.title, sizeof chart.title, "%.47s", e->label);
  snprintf(status, sizeof status, "UNPACKING 7Z (ONCE)");
  state = ST_CONVERT;
}
static void conv_cancel(void) {
  if (conv.v) { stb_vorbis_close(conv.v); conv.v = NULL; }
  pcm_ready = false;
  state = ST_MENU;
  snprintf(status, sizeof status, "%d SONGS IN /YARG + DEMO", nentries);
}
// one frame's worth of conversion work (budgeted, task-friendly)
static void conv_frame(void) {
  if (conv.phase == CV_UNPACK) { unpack_frame(); return; }
  uint32_t deadline = time_us_32() +
      (conv.phase == CV_DECODE ? 30000 : 200000);
  if (conv.phase == CV_DECODE && conv.audio_kind == 1) {
    while (time_us_32() < deadline) {
      if (conv.in_len - conv.in_pos < CONV_IN_CAP / 2) conv_fill();
      uint32_t avail = conv.in_len - conv.in_pos;
      if (!avail) {
        if (!conv.mogg_left) { conv_stem_done(); return; }
        conv_fill();
        if (conv.in_len == conv.in_pos) {
          conv_stem_done(); return;
        }
        continue;
      }
      mp3dec_frame_info_t info;
      int samples = mp3dec_decode_frame(
          &conv.mp3, conv.in + conv.in_pos, (int)avail, mp3_pcm,
          &info);
      if (info.frame_bytes > 0) conv.in_pos += info.frame_bytes;
      if (samples > 0 && info.channels > 0 && info.hz > 0) {
        conv.channels = info.channels; conv.rate_in = info.hz;
        for (int i = 0; i < samples; i++) {
          int mono = mp3_pcm[i * info.channels];
          if (info.channels > 1) mono += mp3_pcm[i * info.channels + 1];
          conv_emit((float)mono /
                    (32768.0f * (info.channels > 1 ? 2 : 1)));
        }
      } else if (!info.frame_bytes) {
        if (!conv.mogg_left) { conv_stem_done(); return; }
        uint32_t before = conv.in_len - conv.in_pos;
        conv_fill();
        if (conv.in_len - conv.in_pos == before) {
          if (before >= CONV_IN_CAP) conv.in_pos++;  // resync
          else { conv_stem_done(); return; }
        }
      }
      cvf_task(time_us_32());
    }
    uint32_t done = conv.mogg_total - conv.mogg_left -
                    (conv.in_len - conv.in_pos);
    conv.percent = conv.stems_total
        ? (int)((uint64_t)(conv.stems_done + done) * 100 /
                conv.stems_total) : 0;
  } else if (conv.phase == CV_DECODE) {
    while (time_us_32() < deadline) {
      if (conv.in_len - conv.in_pos < CONV_IN_CAP / 2) conv_fill();
      float **out; int ch = 0, samples = 0;
      int used = stb_vorbis_decode_frame_pushdata(
          conv.v, conv.in + conv.in_pos, conv.in_len - conv.in_pos,
          &ch, &out, &samples);
      if (used > 0) conv.in_pos += used;
      if (samples > 0 && ch > 0) {
        for (int i = 0; i < samples; i++) {
          float mono = 0;
          for (int c = 0; c < ch; c++) mono += out[c][i];
          conv_emit(mono / ch);
        }
      } else if (!used) {
        if (!conv.mogg_left) { conv_stem_done(); return; }
        uint32_t before = conv.in_len - conv.in_pos;
        conv_fill();
        if (conv.in_len - conv.in_pos == before) {
          conv_stem_done(); return;
        }
      }
      cvf_task(time_us_32());
    }
    uint32_t done = conv.mogg_total - conv.mogg_left -
                    (conv.in_len - conv.in_pos);
    conv.percent = conv.stems_total
        ? (int)((uint64_t)(conv.stems_done + done) * 100 /
                conv.stems_total) : 0;
  } else if (conv.phase == CV_WRITE_CACHE) {
    static uint8_t sector[512];
    while (time_us_32() < deadline && conv.io_off < conv.io_total) {
      if (!conv.cache_open) {
        char name[80];
        snprintf(name, sizeof name, "%.70s.yp%02d", conv.cache_name,
                 conv.part);
        uint16_t name16[80]; int nn = 0;
        for (const char *p = name; *p && nn < 79; p++)
          name16[nn++] = (uint8_t)*p;
        conv.part_size = conv.io_total - conv.io_off;
        if (conv.part_size > conv.part_cap) conv.part_size = conv.part_cap;
        bool made = false;
        int cr = fs_create(&fs, conv.cache_dir, name16, nn,
                           conv.part_size, &conv.cache_f, &made);
        if (cr == FS_OK && (uint32_t)conv.cache_f.size != conv.part_size) {
          // stale part from an older conversion: fs_create returns it
          // as-is, so delete it and make it at the right size
          fs_delete(&fs, conv.cache_dir, name16, nn);
          cr = fs_create(&fs, conv.cache_dir, name16, nn,
                         conv.part_size, &conv.cache_f, &made);
        }
        if (cr != FS_OK || (uint32_t)conv.cache_f.size != conv.part_size ||
            fs_open(&fs, &conv.cache_f) != FS_OK) {
          snprintf(cache_diag, sizeof cache_diag, "cachefail%d", cr);
          snprintf(status, sizeof status, "CACHE %s: %s", name, fs_err_name(cr));
          start_song();
          return;
        }
        conv.cache_open = true; conv.part_off = 0;
      }
      uint32_t n = conv.part_size - conv.part_off;
      if (n > 512) n = 512;
      memset(sector, 0, sizeof sector);
      for (uint32_t i = 0; i < n; i++) {
        uint32_t at = conv.io_off + i;
        if (at < 20) {
          uint8_t hdr[20];
          memcpy(hdr, CACHE_TAG, 4);
          uint32_t rate = PCM_RATE, src = conv.e->f.size,
                   mogg = entry_audio_size(conv.e);
          memcpy(hdr + 4, &rate, 4); memcpy(hdr + 8, &pcm_samples, 4);
          memcpy(hdr + 12, &src, 4); memcpy(hdr + 16, &mogg, 4);
          sector[i] = hdr[at];
        } else sector[i] = pcm_levels[at - 20];
      }
      int wr = fs_write_sec(&fs, conv.part_off / 512, sector);
      if (wr != FS_OK) {
        snprintf(cache_diag, sizeof cache_diag, "cachewrerr%d", wr);
        snprintf(status, sizeof status, "CACHE WRITE: %s", fs_err_name(wr));
        start_song();
        return;
      }
      conv.io_off += n; conv.part_off += n;
      if (conv.part_off >= conv.part_size) {
        conv.cache_open = false; conv.part++;
      }
      cvf_task(time_us_32());
    }
    conv.percent = (int)((uint64_t)conv.io_off * 100 / conv.io_total);
    if (conv.io_off >= conv.io_total) {
      // read the header back off the card: only claim cached if the
      // file is really there and readable for next time
      scan_caches(conv.cache_dir);
      bool ok = false;
      for (int i = 0; i < ncaches && !ok; i++) {
        if (strcasecmp(caches[i].stem, conv.cache_name) ||
            strcasecmp(caches[i].dir, conv.cache_dir) ||
            (caches[i].part != 0 && caches[i].part != -1)) continue;
        uint8_t hdr[20]; fs_file_t ff = caches[i].f;
        uint32_t samples; 
        ok = read_at(&ff, 0, hdr, sizeof hdr) && !memcmp(hdr, CACHE_TAG, 4);
        if (ok) { memcpy(&samples, hdr + 8, 4); ok = samples == pcm_samples; }
      }
      if (ok) snprintf(cache_diag, sizeof cache_diag, "cached");
      else {
        snprintf(cache_diag, sizeof cache_diag, "cacheverifyfail");
        snprintf(status, sizeof status, "CACHE NOT ON CARD - CHECK SD");
      }
      start_song();
    }
  } else {  // CV_LOAD_CACHE
    while (time_us_32() < deadline && conv.io_off < conv.io_total) {
      if (!conv.cache_open) {
        bool found = false;
        for (int i = 0; i < ncaches; i++)
          if (!strcasecmp(caches[i].stem, conv.cache_name) &&
              !strcasecmp(caches[i].dir, conv.cache_dir) &&
              (caches[i].part == conv.part || caches[i].part == -1)) {
            conv.cache_f = caches[i].f;
            conv.part_size = (uint32_t)caches[i].f.size;
            found = true;
            break;
          }
        if (!found || fs_open(&fs, &conv.cache_f) != FS_OK) {
          // cache incomplete: convert instead
          conv.phase = CV_DECODE;
          conv.stem_idx = 0; conv.stems_done = 0; conv.mix_len = 0;
          snprintf(status, sizeof status, "CONVERTING AUDIO");
          if (!conv_open_decoder()) {
            snprintf(status, sizeof status, "AUDIO: SYNTH BAND");
            start_song();
          }
          return;
        }
        conv.cache_open = true; conv.part_off = 0;
      }
      uint32_t n = conv.part_size - conv.part_off;
      if (n > 32768) n = 32768;
      if (n > conv.io_total - conv.io_off) n = conv.io_total - conv.io_off;
      if (!read_opened(conv.part_off, file_buf, n)) break;
      for (uint32_t i = 0; i < n; i++)
        if (conv.io_off + i >= 20)
pcm_levels[conv.io_off + i - 20] = file_buf[i];
      conv.io_off += n; conv.part_off += n;
      if (conv.part_off >= conv.part_size) {
        conv.cache_open = false; conv.part++;
      }
      cvf_task(time_us_32());
    }
    conv.percent = (int)((uint64_t)conv.io_off * 100 / conv.io_total);
    if (conv.io_off >= conv.io_total) {
      pcm_ready = pcm_samples > PCM_RATE;
      snprintf(cache_diag, sizeof cache_diag, "cacheload");
      start_song();
    }
  }
}

// ---- album art extras (.png_xbox in the RB3 package) ----
// Harmonix bitmap: 32-byte header, then DXT1/DXT5 blocks with
// big-endian 5:6:5 endpoints and little-endian indices, square,
// with a mip chain (Carmilla's is DXT5 512x512). Decoded once
// when a song is highlighted, quantised to the Coleco palette
// at 192x192 in PSRAM, shown as a menu thumbnail and dimmed
// behind the highway in game. No art (or an unrecognised
// variant) keeps the sunset backdrop. .milo_xbox in these
// packages is lip-sync data, not a venue, so it is only noted.
#define ART_OFF 0x130000u
#define ART_W 192
static uint8_t *art_fb;              // PSRAM 192x192 Coleco colours
static bool art_ready;
static int art_sel = -2;             // menu sel the art belongs to
static const uint8_t coleco_rgb[16][3] = {
  {0,0,0},{0,0,0},{33,200,66},{94,220,120},{84,85,237},
  {125,118,252},{212,82,77},{66,235,245},{252,85,84},
  {255,121,120},{212,193,84},{230,206,128},{33,176,59},
  {201,91,186},{204,204,204},{255,255,255}};
static uint8_t quantise(int r, int g, int b, int dim) {
  r = r * dim / 256; g = g * dim / 256; b = b * dim / 256;
  int best = 1, bd = 1 << 30;
  for (int i = 1; i < 16; i++) {
    int dr = r - coleco_rgb[i][0], dg = g - coleco_rgb[i][1],
        db = b - coleco_rgb[i][2];
    int d = dr * dr * 3 + dg * dg * 4 + db * db * 2;
    if (d < bd) { bd = d; best = i; }
  }
  return (uint8_t)best;
}
// album.png inside a song zip: minimal PNG reader (8-bit,
// non-interlaced, grey/RGB/palette/grey+alpha/RGBA). The IDAT
// zlib stream is inflated with zip.c's inflate, fed from memory
// through a fake zip entry; rows are unfiltered and point-sampled
// down to 192x192 as they arrive.
static bool mem_read(void *ctx, uint32_t off, uint8_t *buf,
                     uint32_t len) {
  memcpy(buf, (uint8_t *)ctx + off, len);
  return true;
}
static void art_decode_png(entry_t *e) {
  if (!open_zip(e) || e->zip_art < 0) return;
  uint32_t size = zip_state.entries[e->zip_art].uncomp_size;
  if (!size || size > file_cap) return;
  if (!zip_read(&zip_state, e->zip_art, 0, file_buf, size)) return;
  static const uint8_t sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
  if (size < 8 || memcmp(file_buf, sig, 8)) return;
  int w = 0, h = 0, depth = 0, ctype = -1, interlace = 1;
  static uint8_t palette[768];
  int palette_n = 0;
  uint32_t idat_len = 0, pos = 8;
  while (pos + 12 <= size) {
    uint32_t clen = (uint32_t)file_buf[pos] << 24 |
                    file_buf[pos + 1] << 16 | file_buf[pos + 2] << 8 |
                    file_buf[pos + 3];
    const uint8_t *type = file_buf + pos + 4;
    const uint8_t *data = file_buf + pos + 8;
    if (pos + 12 + clen > size) return;
    if (!memcmp(type, "IHDR", 4) && clen >= 13) {
      w = (int)((uint32_t)data[0] << 24 | data[1] << 16 |
                data[2] << 8 | data[3]);
      h = (int)((uint32_t)data[4] << 24 | data[5] << 16 |
                data[6] << 8 | data[7]);
      depth = data[8]; ctype = data[9]; interlace = data[12];
    } else if (!memcmp(type, "PLTE", 4)) {
      palette_n = clen / 3; if (palette_n > 256) palette_n = 256;
      memcpy(palette, data, palette_n * 3);
    } else if (!memcmp(type, "IDAT", 4)) {
      // compact IDAT payloads to the front of file_buf
      memmove(file_buf + idat_len, data, clen);
      idat_len += clen;
    } else if (!memcmp(type, "IEND", 4)) break;
    pos += 12 + clen;
  }
  int bpp = ctype == 0 || ctype == 3 ? 1 : ctype == 4 ? 2 :
            ctype == 2 ? 3 : ctype == 6 ? 4 : 0;
  if (!bpp || depth != 8 || interlace || w < 16 || h < 16 ||
      w > 2048 || h > 2048 || idat_len < 7 ||
      (ctype == 3 && !palette_n)) return;
  uint32_t row_len = 1 + (uint32_t)w * bpp;
  static zip_t png_zip;
  memset(&png_zip, 0, sizeof png_zip);
  png_zip.read = mem_read; png_zip.ctx = file_buf;
  png_zip.window = zip_window; png_zip.cur = -1; png_zip.nentries = 1;
  png_zip.entries[0].method = 8;  // raw deflate after zlib header
  png_zip.entries[0].data_off = 2;
  png_zip.entries[0].comp_size = idat_len - 6;  // minus adler32
  png_zip.entries[0].uncomp_size = row_len * (uint32_t)h;
  uint8_t *prev = psram_base + 0x150000u;  // row buffers (8K each)
  uint8_t *cur = psram_base + 0x152000u;
  memset(prev, 0, row_len);
  int out_y = 0;
  for (int y = 0; y < h; y++) {
    if (!zip_read(&png_zip, 0, (uint32_t)y * row_len, cur, row_len))
      return;
    int filter = cur[0];
    uint8_t *px = cur + 1, *pp = prev + 1;
    for (uint32_t i = 0; i < (uint32_t)w * bpp; i++) {
      int a = i >= (uint32_t)bpp ? px[i - bpp] : 0;
      int b = pp[i];
      int c = i >= (uint32_t)bpp ? pp[i - bpp] : 0;
      int v = px[i];
      if (filter == 1) v += a;
      else if (filter == 2) v += b;
      else if (filter == 3) v += (a + b) / 2;
      else if (filter == 4) {
        int ppred = a + b - c;
        int pa = ppred > a ? ppred - a : a - ppred;
        int pb = ppred > b ? ppred - b : b - ppred;
        int pc = ppred > c ? ppred - c : c - ppred;
        v += pa <= pb && pa <= pc ? a : pb <= pc ? b : c;
      } else if (filter != 0) return;
      px[i] = (uint8_t)v;
    }
    while (out_y < ART_W && out_y * h / ART_W == y) {
      for (int x = 0; x < ART_W; x++) {
        int sx = x * w / ART_W;
        const uint8_t *q = px + sx * bpp;
        int r, g, b;
        if (ctype == 3) {
          int idx = q[0] < palette_n ? q[0] : 0;
          r = palette[idx * 3]; g = palette[idx * 3 + 1];
          b = palette[idx * 3 + 2];
        } else if (ctype == 0 || ctype == 4) {
          r = g = b = q[0];
        } else { r = q[0]; g = q[1]; b = q[2]; }
        art_fb[out_y * ART_W + x] = quantise(r, g, b, 256);
        art_fb[ART_W * ART_W + out_y * ART_W + x] =
            quantise(r, g, b, 205);
      }
      out_y++;
    }
    uint8_t *tmp = prev; prev = cur; cur = tmp;
  }
  if (out_y >= ART_W) art_ready = true;
}
static void art_decode(entry_t *e) {
  art_ready = false;
  if (!art_fb || !e) return;
  if (e->zip_entry == -4) { art_decode_png(e); return; }
  if (!e->stfs_art_size ||
      e->stfs_art_size > file_cap) return;
  fs_file_t ff = e->f;
  if (!stfs_read(&ff, e->stfs_base, e->stfs_shift,
                 e->stfs_art_consecutive, e->stfs_art_block,
                 file_buf, e->stfs_art_size)) return;
  // work out square size + DXT flavour from the mip-chain size
  int dim = 0, block_bytes = 0;
  for (int d = 1024; d >= 64 && !dim; d >>= 1)
    for (int bb = 8; bb <= 16; bb += 8) {
      uint32_t total = 32;
      for (int m = d; m >= 4; m >>= 1)
        total += (uint32_t)(m / 4) * (m / 4) * bb;
      if (total <= e->stfs_art_size &&
          e->stfs_art_size - total < 4096) { dim = d; block_bytes = bb; }
    }
  if (!dim) return;
  const uint8_t *data = file_buf + 32;
  int blocks = dim / 4;
  // sample the art down to 192x192, averaging each source cell
  for (int y = 0; y < ART_W; y++)
    for (int x = 0; x < ART_W; x++) {
      int sx = x * dim / ART_W, sy = y * dim / ART_W;
      const uint8_t *blk = data + ((sy / 4) * blocks + sx / 4) * block_bytes;
      const uint8_t *col = blk + (block_bytes - 8);
      uint32_t c0 = col[0] << 8 | col[1], c1 = col[2] << 8 | col[3];
      int r0 = (c0 >> 11 & 31) * 255 / 31, g0 = (c0 >> 5 & 63) * 255 / 63,
          b0 = (c0 & 31) * 255 / 31;
      int r1 = (c1 >> 11 & 31) * 255 / 31, g1 = (c1 >> 5 & 63) * 255 / 63,
          b1 = (c1 & 31) * 255 / 31;
      int idx = (col[4 + (sy % 4)] >> (2 * (sx % 4))) & 3;
      int r, g, b;
      if (idx == 0) { r = r0; g = g0; b = b0; }
      else if (idx == 1) { r = r1; g = g1; b = b1; }
      else if (idx == 2 && (block_bytes == 16 || c0 > c1)) {
        r = (2 * r0 + r1) / 3; g = (2 * g0 + g1) / 3; b = (2 * b0 + b1) / 3;
      } else if (idx == 3 && (block_bytes == 16 || c0 > c1)) {
        r = (r0 + 2 * r1) / 3; g = (g0 + 2 * g1) / 3; b = (b0 + 2 * b1) / 3;
      } else if (idx == 2) { r = (r0 + r1) / 2; g = (g0 + g1) / 2; b = (b0 + b1) / 2; }
      else { r = g = b = 0; }
      art_fb[y * ART_W + x] = quantise(r, g, b, 256);
      art_fb[ART_W * ART_W + y * ART_W + x] = quantise(r, g, b, 205);
    }
  art_ready = true;
}
static void art_for_sel(void) {
  if (sel == art_sel) return;
  art_sel = sel;
  art_decode(sel > 0 && sel <= nentries ? &entries[sel - 1] : NULL);
}

// ---- visuals: perspective highway on a sunset backdrop ----
// Lane colours green/red/yellow/blue/orange (Coleco palette), with
// darker shades for sustains and lane panels.
static const uint8_t lane_col[6] = {FC_LGREEN, FC_MRED, FC_LYELLOW,
                                    FC_LBLUE, FC_LRED, FC_WHITE};
static const uint8_t lane_dark[6] = {FC_DGREEN, FC_DRED, FC_DYELLOW,
                                     FC_DBLUE, FC_MRED, FC_GRAY};
#define HORIZON_Y 46
#define HIT_Y 164
#define APPROACH_MS 1700
static uint8_t fb_sram[192 * 256];
static uint8_t *fb = fb_sram;  // SRAM: PSRAM fb made render miss frames
static int frame_no;
static bool play_bg_done;  // backdrop already in fb (play fast path)

static void fb_px(int x, int y, uint8_t c) {
  if (x >= 0 && x < 256 && y >= 0 && y < 192) fb[y * 256 + x] = c;
}
static void fb_rect(int x, int y, int w, int h, uint8_t c) {
  if (x < 0) { w += x; x = 0; }
  if (y < 0) { h += y; y = 0; }
  if (x + w > 256) w = 256 - x;
  if (y + h > 192) h = 192 - y;
  if (w <= 0 || h <= 0) return;
  for (int j = y; j < y + h; j++) memset(fb + j * 256 + x, c, w);
}
static void fb_text(int x, int y, const char *s, uint8_t fg) {
  for (int r = 0; r < 8; r++) frame_stamp(fb + (y + r) * 256, x, r, s, fg);
}
static void fb_text_shadow(int x, int y, const char *s, uint8_t fg) {
  fb_text(x + 1, y + 1, s, FC_BLACK);
  fb_text(x, y, s, fg);
}
static void fb_text_big(int x, int y, const char *s, uint8_t fg, int scale) {
  for (const char *p = s; *p; p++, x += 6 * scale) {
    int ch = (unsigned char)*p;
    if (ch < 32 || ch > 126) ch = '?';
    for (int r = 0; r < 8; r++) {
      uint8_t bits = cvfont[ch - 32][r];
      for (int b = 0; b < 6; b++)
        if (bits & (0x80 >> b))
          fb_rect(x + b * scale, y + r * scale, scale, scale, fg);
    }
  }
}
static int isqrt_i(int v) { int r = 0; while ((r + 1) * (r + 1) <= v) r++; return r; }
static void fb_ellipse(int cx, int cy, int w, int h, uint8_t c) {
  if (w < 2) w = 2;
  if (h < 2) h = 2;
  for (int dy = -h / 2; dy <= h / 2; dy++) {
    int rem = 256 - (dy * dy * 4 * 256) / (h * h);
    if (rem < 0) continue;
    int dx = w * isqrt_i(rem) / 32;
    fb_rect(cx - dx, cy + dy, dx * 2 + 1, 1, c);
  }
}
static void fb_ring(int cx, int cy, int w, int h, uint8_t c) {
  if (w < 4) w = 4;
  if (h < 4) h = 4;
  for (int dy = -h / 2; dy <= h / 2; dy++) {
    int rem = 256 - (dy * dy * 4 * 256) / (h * h);
    if (rem < 0) continue;
    int dxo = w * isqrt_i(rem) / 32;
    int remi = 150 - (dy * dy * 4 * 256) / (h * h);
    if (remi < 0) { fb_rect(cx - dxo, cy + dy, dxo * 2 + 1, 1, c); continue; }
    int dxi = w * isqrt_i(remi) / 32;
    fb_rect(cx - dxo, cy + dy, dxo - dxi + 1, 1, c);
    fb_rect(cx + dxi, cy + dy, dxo - dxi + 1, 1, c);
  }
}
// depth: dt ms before the hit line -> p (256 at the line, ~60 far)
static int depth_p(int32_t dt) {
  if (dt < 0) dt = 0;
  if (dt > APPROACH_MS) dt = APPROACH_MS;
  return (520 * 256) / (520 + (int)dt);
}
static int y_of_p(int p) { return HORIZON_Y + (HIT_Y - HORIZON_Y) * p / 256; }
static int lane_x_p(int lane, int p) { return 128 + (lane - 2) * 38 * p / 256; }
static int32_t beat_ms_now(void); // defined with the audio engine

static void draw_backdrop(void) {
  if (art_ready && state != ST_MENU) {
    // the song's album art, dimmed, behind the highway
    memset(fb, FC_BLACK, 192 * 256);
    for (int y = 0; y < 192; y++)
      memcpy(fb + y * 256 + 32,
             art_fb + ART_W * ART_W + y * ART_W, ART_W);
    return;
  }
  memset(fb, FC_BLACK, 192 * 256);
  fb_rect(0, 16, 256, 14, FC_DBLUE);
  fb_rect(0, 30, 256, 10, FC_MAGENTA);
  fb_rect(0, 40, 256, 6, FC_DRED);
  // stars (deterministic)
  for (int i = 0; i < 70; i++) {
    int x = (i * 73 + 19) % 256, y = (i * 29 + 7) % 28;
    if ((i + frame_no / 20) % 5) fb_px(x, y, i % 3 ? FC_WHITE : FC_CYAN);
  }
  // skyline silhouettes
  static const uint8_t bld[16] = {7, 13, 5, 10, 15, 6, 11, 5,
                                  5, 11, 6, 15, 10, 5, 13, 7};
  for (int i = 0; i < 16; i++)
    fb_rect(i * 16, HORIZON_Y - bld[i], 13, bld[i], FC_BLACK);
  // floor grid either side of the highway
  static const int fy[5] = {58, 74, 96, 126, 164};
  for (int i = 0; i < 5; i++) fb_rect(0, fy[i], 256, 1, FC_DBLUE);
}
// Trapezoid highway; beat_time is the song clock for scrolling beat
// lines (a fake clock in the menu so the road still rolls).
static void draw_highway(int32_t beat_time) {
  for (int y = HORIZON_Y; y <= 184; y++) {
    int p = (y - HORIZON_Y) * 256 / (HIT_Y - HORIZON_Y);
    if (p > 300) p = 300;
    int bx[6];
    for (int l = 0; l < 6; l++) bx[l] = 128 + (l * 38 - 95) * p / 256;
    for (int l = 0; l < 5; l++)
      fb_rect(bx[l], y, bx[l + 1] - bx[l], 1, FC_BLACK);
    for (int l = 1; l < 5; l++) fb_px(bx[l], y, FC_DBLUE);
    fb_px(bx[0] - 2, y, FC_MAGENTA); fb_px(bx[0] - 1, y, FC_WHITE);
    fb_px(bx[5] + 1, y, FC_WHITE); fb_px(bx[5] + 2, y, FC_MAGENTA);
  }
  // scrolling beat lines (bar lines brighter and thicker)
  int32_t beat = beat_ms_now();
  if (beat > 0) {
    int32_t first = beat_time - (beat_time % beat);
    if (first < beat_time) first += beat;
    for (int32_t t = first; t - beat_time <= APPROACH_MS; t += beat) {
      int p = depth_p(t - beat_time), y = y_of_p(p);
      int x0 = 128 - 95 * p / 256, x1 = 128 + 95 * p / 256;
      bool bar = ((t / beat) & 3) == 0;
      fb_rect(x0, y, x1 - x0, bar && p > 150 ? 2 : 1,
              bar ? FC_WHITE : FC_GRAY);
    }
  }
}
static void spawn_burst(int lane) {
  int cx = lane_x_p(lane, 256);
  for (int i = 0, made = 0; i < 64 && made < 14; i++) {
    if (particles[i].life > 0) continue;
    particles[i].x = cx; particles[i].y = HIT_Y;
    particles[i].vx = (made % 7) - 3;
    particles[i].vy = -(2 + (made * 3) % 5);
    particles[i].life = 16 + (made * 5) % 12;
    particles[i].col = made % 3 ? lane_col[lane] : FC_WHITE;
    made++;
  }
  hit_flash[lane] = 12;
}
static void draw_notes(void) {
  // visible notes, including sustains whose head already passed
  static int vis[160]; int nv = 0;
  int start = next_note > 40 ? next_note - 40 : 0;
  for (int i = start; i < chart.nnotes && nv < 160; i++) {
    note_t *n = &chart.notes[i];
    if (n->ms - song_ms > APPROACH_MS) break;
    if (n->end_ms < song_ms - 60) continue;
    if (n->hit == 1 && n->end_ms <= n->ms && song_ms > n->ms + 40) continue;
    vis[nv++] = i;
  }
  // sustains first, far to near: tapered ribbons
  for (int v = nv - 1; v >= 0; v--) {
    note_t *n = &chart.notes[vis[v]];
    if (n->lane >= 5 || n->end_ms <= n->ms || n->hit == 2) continue;
    int y_head = y_of_p(depth_p(n->ms - song_ms));
    int y_tail = y_of_p(depth_p(n->end_ms - song_ms));
    bool held = n->hit == 1 && song_ms >= n->ms &&
                (autoplay || (fret_mask & (1 << n->lane)));
    for (int y = y_tail; y <= y_head; y++) {
      int p = (y - HORIZON_Y) * 256 / (HIT_Y - HORIZON_Y);
      if (p < 0) p = 0;
      if (p > 256) p = 256;
      int cx = lane_x_p(n->lane, p);
      int hw = 1 + 6 * p / 256;
      fb_rect(cx - hw, y, hw * 2 + 1, 1, lane_dark[n->lane]);
      fb_rect(cx - hw / 2, y, hw + 1, 1, held ? FC_WHITE : lane_col[n->lane]);
    }
  }
  // gems, far to near so near ones overlap
  for (int v = nv - 1; v >= 0; v--) {
    note_t *n = &chart.notes[vis[v]];
    int32_t dt = n->ms - song_ms;
    int p = depth_p(dt), y = y_of_p(p);
    int w = 6 + 28 * p / 256, h = 4 + 11 * p / 256;
    if (n->lane == 5) { // open note: bar across the road
      int x0 = 128 - 92 * p / 256, x1 = 128 + 92 * p / 256;
      fb_rect(x0, y - h / 4 - 1, x1 - x0, h / 2 + 2, FC_BLACK);
      fb_rect(x0, y - h / 4, x1 - x0, h / 2, FC_WHITE);
      fb_rect(x0, y - 1, x1 - x0, 2, FC_MAGENTA);
      continue;
    }
    int x = lane_x_p(n->lane, p);
    uint8_t col = n->hit == 2 ? FC_GRAY : lane_col[n->lane];
    fb_ellipse(x, y, w + 3, h + 3, FC_BLACK);
    fb_ellipse(x, y, w, h, col);
    fb_ellipse(x, y + h / 5, w * 2 / 3, h / 2,
               n->hit == 2 ? FC_BLACK : lane_dark[n->lane]);
    fb_ellipse(x - w / 5, y - h / 4, w / 3, h / 3, FC_WHITE);
  }
  // receptors
  for (int l = 0; l < 5; l++) {
    int x = lane_x_p(l, 256);
    bool held = (fret_mask & (1 << l)) != 0;
    fb_ellipse(x, HIT_Y, 34, 16, FC_BLACK);
    if (held) fb_ellipse(x, HIT_Y, 30, 13, lane_dark[l]);
    fb_ring(x, HIT_Y, 32, 14, held ? FC_WHITE : lane_col[l]);
    fb_ellipse(x, HIT_Y, 10, 5, held ? FC_WHITE : lane_col[l]);
    if (hit_flash[l] > 0) {
      int grow = (12 - hit_flash[l]) * 3;
      fb_ring(x, HIT_Y, 34 + grow, 16 + grow / 2, FC_WHITE);
    }
  }
  if (miss_flash > 0) fb_rect(30, HIT_Y + 12, 196, 2, FC_MRED);
  // particles
  for (int i = 0; i < 64; i++)
    if (particles[i].life > 0)
      fb_rect(particles[i].x, particles[i].y, 2, 2, particles[i].col);
}
static void pcm_pump(void);          // the recording's lists (below)
static void render(void) {
  char buf[64];
  // Play fast path: the backdrop (album art memcpy from PSRAM +
  // full memset) is static while playing, and redrawing it every
  // list ate the time to publish the next PCM list, so the console
  // repeated lists (frozen scroll, audio a little slow). Keep it in
  // fb; the highway redraw covers notes/beat lines, and the HUD
  // areas outside the trapezoid are cleared below.
  bool fast = state == ST_PLAY && play_bg_done;
  if (!fast) draw_backdrop();
  if (state != ST_PLAY) play_bg_done = false;
  if (state == ST_MENU) {
    draw_highway(frame_no * 16);
    fb_text_big(74, 2, "YARG", FC_LYELLOW, 3);
    fb_text(88, 31, "PARROT RHYTHM", FC_BLACK);
    if (f18a) fb_text_shadow(196, 8, "F18A", FC_CYAN);
    fb_rect(8, 56, 152, 104, FC_BLACK);
    fb_rect(8, 56, 152, 2, FC_MAGENTA);
    fb_rect(8, 158, 152, 2, FC_MAGENTA);
    snprintf(buf, sizeof buf, "%s [DEMO] Parrot Demo Riff", sel == 0 ? ">" : " ");
    if (sel == 0) fb_rect(12, 60, 144, 10, FC_DBLUE);
    fb_text(16, 61, buf, sel == 0 ? FC_LYELLOW : FC_WHITE);
    for (int i = 0; i < nentries && i < 8; i++) {
      int y = 72 + i * 10;
      if (sel == i + 1) fb_rect(12, y - 1, 144, 10, FC_DBLUE);
      snprintf(buf, sizeof buf, "%s %.22s", sel == i + 1 ? ">" : " ",
               entries[i].label);
      fb_text(16, y, buf, sel == i + 1 ? FC_LYELLOW : FC_WHITE);
    }
    if (!nentries) fb_text(16, 84, "Put songs in /YARG", FC_GRAY);
    // extras panel: the highlighted song's album art + metadata
    fb_rect(164, 56, 88, 104, FC_BLACK);
    fb_rect(164, 56, 88, 2, FC_MAGENTA);
    fb_rect(164, 158, 88, 2, FC_MAGENTA);
    if (art_ready) {
      for (int y = 0; y < 80; y++)
        for (int x = 0; x < 80; x++)
          fb[(60 + y) * 256 + 168 + x] =
              art_fb[(y * ART_W / 80) * ART_W + x * ART_W / 80];
    } else fb_text(176, 92, "NO ART", FC_GRAY);
    if (sel > 0 && sel <= nentries) {
      entry_t *e = &entries[sel - 1];
      if (e->stfs_album[0]) {
        snprintf(buf, sizeof buf, "%.14s", e->stfs_album);
        fb_text(168, 140, buf, FC_WHITE);
      }
      snprintf(buf, sizeof buf, "%s %d%s", e->stfs_genre,
               e->stfs_year, e->stfs_has_milo ? " *milo" : "");
      fb_text(168, 149, buf, FC_GRAY);
    }
    if (pad_disp_present) {
      snprintf(buf, sizeof buf, "0:flip PAD %05X %d,%d",
               (unsigned)pad_disp_buttons, pad_disp_lx, pad_disp_ly);
      fb_text_shadow(8, 166, buf, FC_WHITE);
    } else fb_text_shadow(8, 166, "Frets+strum  0:flip guitar", FC_WHITE);
    for (int l = 0; l < 5; l++) {  // fret lamps: check the order
      int x = 196 + l * 11;
      fb_ellipse(x, 170, 10, 8, FC_BLACK);
      fb_ring(x, 170, 10, 8, lane_col[l]);
      if (fret_mask & (1 << l)) fb_ellipse(x, 170, 7, 5, lane_col[l]);
    }
    snprintf(buf, sizeof buf, "# autoplay %s  %.24s",
             autoplay ? "ON" : "off", status);
    fb_text_shadow(8, 178, buf, autoplay ? FC_LGREEN : FC_GRAY);
    if (sgm) fb_text_shadow(8, 46, sgm_band ? "9:SGM drums+bass ON" : "9:SGM drums+bass off",
                            sgm_band ? FC_LGREEN : FC_WHITE);
  } else if (state == ST_DIFF) {
    draw_highway(frame_no * 16);
    fb_text_big(74, 2, "YARG", FC_LYELLOW, 3);
    fb_rect(28, 44, 200, 124, FC_BLACK);
    fb_rect(28, 44, 200, 2, FC_MAGENTA);
    fb_rect(28, 166, 200, 2, FC_MAGENTA);
    snprintf(buf, sizeof buf, "%.30s", chart.title);
    fb_text(36, 52, buf, FC_WHITE);
    fb_text(36, 62, "DIFFICULTY", FC_LYELLOW);
    for (int row = 0; row < 4; row++) { // Easy at the top
      int d = 3 - row, y = 76 + row * 16;
      bool have = (chart.diff_avail & (1 << d)) != 0;
      if (d == diff_sel) fb_rect(32, y - 2, 192, 14, FC_DBLUE);
      if (have)
        snprintf(buf, sizeof buf, "%s %d %-6s %d notes",
                 d == diff_sel ? ">" : " ", row + 1,
                 chart_diff_name(d), chart.diff_notes[d]);
      else
        snprintf(buf, sizeof buf, "  %d %-6s --", row + 1,
                 chart_diff_name(d));
      fb_text(40, y, buf, !have ? FC_GRAY :
              d == diff_sel ? FC_LYELLOW : FC_WHITE);
    }
    fb_text(36, 144, "Strum/fire picks, * back", FC_GRAY);
    fb_text(36, 154, "Frets/keypad 1-4 select", FC_GRAY);
    for (int l = 0; l < 5; l++) {
      int x = 196 + l * 11;
      fb_ellipse(x, 178, 10, 8, FC_BLACK);
      fb_ring(x, 178, 10, 8, lane_col[l]);
      if (fret_mask & (1 << l)) fb_ellipse(x, 178, 7, 5, lane_col[l]);
    }
  } else if (state == ST_CONVERT) {
    draw_highway(frame_no * 16);
    fb_text_big(74, 2, "YARG", FC_LYELLOW, 3);
    fb_rect(28, 56, 200, 104, FC_BLACK);
    fb_rect(28, 56, 200, 2, FC_MAGENTA);
    fb_rect(28, 158, 200, 2, FC_MAGENTA);
    snprintf(buf, sizeof buf, "%.30s", chart.title);
    fb_text(36, 66, buf, FC_WHITE);
    fb_text(36, 84, status, FC_LYELLOW);
    fb_rect(36, 104, 184, 10, FC_GRAY);
    int w = conv.percent * 184 / 100;
    if (w > 0) fb_rect(36, 104, w, 10, FC_LGREEN);
    snprintf(buf, sizeof buf, "%d%%  * cancels", conv.percent);
    fb_text(36, 122, buf, FC_WHITE);
    if (conv.phase == CV_UNPACK) {
      fb_text(36, 140, "Unpacking the 7z once,", FC_GRAY);
      fb_text(36, 150, "then it is cached in /YARG", FC_GRAY);
    } else {
      fb_text(36, 140, "Real audio, converted", FC_GRAY);
      fb_text(36, 150, "in the plugin, then cached", FC_GRAY);
    }
  } else if (state == ST_DONE) {
    draw_highway(frame_no * 16);
    int total = hits + misses;
    int acc = total ? hits * 100 / total : 0;
    fb_rect(48, 40, 160, 112, FC_BLACK);
    fb_rect(48, 40, 160, 2, FC_MAGENTA);
    fb_rect(48, 150, 160, 2, FC_MAGENTA);
    fb_text_big(76, 48, "DONE!", FC_LYELLOW, 2);
    int stars = acc >= 95 ? 5 : acc >= 85 ? 4 : acc >= 70 ? 3 : acc >= 50 ? 2 : 1;
    for (int i = 0; i < 5; i++)
      fb_ellipse(88 + i * 20, 82, 14, 14, i < stars ? FC_LYELLOW : FC_GRAY);
    snprintf(buf, sizeof buf, "%.24s", chart.title);
    fb_text(56, 94, buf, FC_WHITE);
    snprintf(buf, sizeof buf, "Score %d", score);
    fb_text(56, 106, buf, FC_WHITE);
    snprintf(buf, sizeof buf, "Hit %d/%d  Combo %d", hits, total, max_combo);
    fb_text(56, 118, buf, FC_WHITE);
    snprintf(buf, sizeof buf, "Accuracy %d%%  %s", acc, chart.diff);
    fb_text(56, 130, buf, FC_LGREEN);
    fb_text_shadow(88, 166, "Fire for menu", FC_WHITE);
  } else {
    if (fast) {
      fb_rect(0, 0, 256, 45, FC_BLACK);    // title/score/banner strip
      fb_rect(0, 58, 56, 74, FC_BLACK);    // combo/multiplier/star
      fb_rect(84, 76, 88, 32, FC_BLACK);   // pause/countdown box
    }
    pcm_pump();
    draw_highway(song_ms);
    pcm_pump();
    draw_notes();
    pcm_pump();
    play_bg_done = true;
    // HUD: title + score top, combo/multiplier left, progress right
    snprintf(buf, sizeof buf, "%.22s", chart.title);
    fb_text_shadow(6, 4, buf, FC_WHITE);
    fb_text_shadow(6, 13, chart.diff, FC_CYAN);
    snprintf(buf, sizeof buf, "%d", score);
    fb_text_shadow(250 - (int)strlen(buf) * 6, 4, buf, FC_LYELLOW);
    if (autoplay) fb_text_shadow(4, 112, "AUTO", FC_LGREEN);
    // black panel wide enough for 4 digits at scale 2 (48 px):
    // the old 34 px clear let the highway/art eat the third digit
    // through the 2-colour segment encoding (combo 59x in video)
    fb_rect(0, 58, 56, 34, FC_BLACK);
    fb_text_shadow(4, 62, "COMBO", FC_GRAY);
    snprintf(buf, sizeof buf, "%d", combo);
    fb_text_big(4, 72, buf, combo >= 20 ? FC_LYELLOW : FC_WHITE, 2);
    int mult = (combo >= 30 ? 4 : combo >= 20 ? 3 : combo >= 10 ? 2 : 1) * (star_active ? 2 : 1);
    fb_rect(4, 92, 26, 15, mult > 1 ? FC_MAGENTA : FC_DBLUE);
    snprintf(buf, sizeof buf, "x%d", mult);
    fb_text_big(8, 94, buf, FC_WHITE, 1);
    // star power meter, left under the multiplier
    fb_rect(4, 112, 26, 6, FC_GRAY);
    if (star_meter > 0)
      fb_rect(4, 112, 26 * star_meter / 1000, 6,
              star_active ? FC_LYELLOW : star_meter >= 500 ? FC_CYAN : FC_DBLUE);
    if (star_active) fb_text_shadow(4, 120, "STAR!", FC_LYELLOW);
    if (paused) {
      fb_rect(88, 80, 80, 24, FC_BLACK);
      fb_text_big(96, 86, "PAUSED", FC_LYELLOW, 2);
    }
    fb_rect(246, 50, 6, 110, FC_GRAY);
    if (chart.length_ms > 0 && song_ms > 0) {
      int ph = (int)((int64_t)song_ms * 108 / chart.length_ms);
      if (ph > 108) ph = 108;
      fb_rect(247, 51 + 108 - ph, 4, ph, FC_LGREEN);
    }
    if (judge_timer > 0) {
      const char *j = judgement == 1 ? "PERFECT" : judgement == 2 ? "GOOD" : "MISS";
      uint8_t jc = judgement == 1 ? FC_LGREEN : judgement == 2 ? FC_LYELLOW : FC_MRED;
      int jx = 128 - (int)strlen(j) * 6;
      // banner high, above the horizon, so it covers no notes
      fb_rect(jx - 6, 16, (int)strlen(j) * 12 + 12, 22, FC_BLACK);
      fb_rect(jx - 6, 16, (int)strlen(j) * 12 + 12, 1, jc);
      fb_rect(jx - 6, 37, (int)strlen(j) * 12 + 12, 1, jc);
      fb_text_big(jx, 20, j, jc, 2);
    }
    if (song_ms < 0) {
      snprintf(buf, sizeof buf, "%d", (int)(-song_ms / 1000) + 1);
      fb_text_big(122, 84, buf, FC_LYELLOW, 4);
    }
    // fret lamps under the receptors
    for (int l = 0; l < 5; l++)
      if (fret_mask & (1 << l))
        fb_rect(lane_x_p(l, 256) - 12, 178, 24, 4, lane_col[l]);
  }
  int y_end = state == ST_PLAY ? 185 : 192;
  for (int y = 0; y < y_end; y++) {
    if (!(y & 7)) pcm_pump();
    frame_encode_row(y, fb + y * 256);
  }
}

// ---- audio engine ----
// Charts carry fret lanes, not pitches, and there is no PCM path
// for the song stems. Rock Band .mid files do carry the rest of
// the band, though: PART VOCALS has real pitches, PART DRUMS and
// PART BASS the real rhythm. So when those tracks exist we play
// them -- vocal melody, drum pattern, bass rhythm -- with the
// guitar lanes mapped into the song's inferred key (Carmilla is
// G minor; the old fixed A-minor Am-F-C-G arpeggio over it was
// why it sounded wrong). Plain .chart/demo songs fall back to a
// quiet backing band in A minor. PSG always; the same voices go
// to the AY when an SGM is present, with a true low bass the PSG
// cannot reach (its lowest note is about A2/110 Hz).
// Volumes are kept moderate: three square waves at full volume
// just clip and buzz. PSG steps are ~2 dB, so a linear volume
// ramp down is already an exponential decay.
typedef struct { int midi; int vol; } voice_t;
static voice_t v_vox, v_gtr, v_bass, v_pad;
static int noise_vol, noise_psg_rate, noise_ay_period, noise_decay;
static int32_t tempo_ms[CHART_MAX_TEMPOS];
static int audio_note_idx, audio_vox_idx, audio_drum_idx, audio_bass_idx;
static int32_t sustain_until, vox_until;
static int32_t grid_next_ms; static int grid_step;
static int root_pc(void) { return chart.key_pc >= 0 ? chart.key_pc : 9; } // A
static bool key_minor(void) { return chart.key_pc < 0 || chart.key_minor; }
static int lane_midi(int lane) {
  static const int pent_min[5] = {0, 3, 5, 7, 10};
  static const int pent_maj[5] = {0, 2, 4, 7, 9};
  int base = 60 + root_pc(); if (base > 65) base -= 12; // tonic ~C4
  if (lane >= 5) return base;                            // open note
  return base + 12 + (key_minor() ? pent_min[lane] : pent_maj[lane]);
}
static int bass_midi(int lane) {
  int root = 36 + root_pc(); // G2 for Carmilla, A2 default
  if (lane == 4) return root + 7;  // fifth
  if (lane == 3) return root + 12; // octave
  return root;
}
static int32_t beat_ms_now(void) {
  int32_t bpm = 120000;
  for (int i = 0; i < chart.ntempos; i++)
    if (tempo_ms[i] <= song_ms) bpm = chart.tempos[i].milli_bpm;
  return bpm > 0 ? 60000000 / bpm : 500;
}
static void audio_reset(void) {
  memset(&v_vox, 0, sizeof v_vox); memset(&v_gtr, 0, sizeof v_gtr);
  memset(&v_bass, 0, sizeof v_bass); memset(&v_pad, 0, sizeof v_pad);
  noise_vol = 0; noise_decay = 2;
  audio_note_idx = audio_vox_idx = audio_drum_idx = audio_bass_idx = 0;
  sustain_until = vox_until = 0;
  grid_next_ms = 0; grid_step = 0;
  for (int i = 0; i < chart.ntempos; i++)
    tempo_ms[i] = chart_tick_ms(&chart, chart.tempos[i].tick);
}
// kind: 0 kick, 1 snare, 2 hat, 3 tom, 4 crash (drum track kinds;
// the fallback grid uses 0/1/2). One noise channel, so a hit
// replaces whatever was sounding, as on the real chip.
static void drum(int kind) {
  switch (kind) {
    case 0: noise_vol = 10; noise_psg_rate = 2; noise_ay_period = 24; noise_decay = 3; break;
    case 1: noise_vol = 11; noise_psg_rate = 1; noise_ay_period = 10; noise_decay = 3; break;
    case 3: noise_vol = 7;  noise_psg_rate = 2; noise_ay_period = 18; noise_decay = 2; break;
    case 4: noise_vol = 9;  noise_psg_rate = 0; noise_ay_period = 4;  noise_decay = 1; break;
    default: noise_vol = 4; noise_psg_rate = 0; noise_ay_period = 3;  noise_decay = 4; break; // hat
  }
}
static void audio_frame(int32_t prev_ms) {
  // envelopes: held notes stay up, released notes decay
  if (v_vox.vol > 0 && song_ms >= vox_until && (frame_no & 1)) v_vox.vol--;
  if (v_gtr.vol > 0 && song_ms >= sustain_until && (frame_no & 1)) v_gtr.vol--;
  if (v_bass.vol > 0 && frame_no % 3 == 0) v_bass.vol--;
  if (v_pad.vol > 0 && (frame_no & 1)) v_pad.vol--;
  if (noise_vol > 0) { noise_vol -= noise_decay; if (noise_vol < 0) noise_vol = 0; }
  // Recording playing: PSG is the DAC, but a real SGM's AY is a
  // second chip, so keep the chart's bass/drums running for it
  // (kernel probe gates the AY writes; stock console skips them).
  bool pcm = pcm_ready && song_ms >= 0;
  if (pcm) {  // keep synth indices current for when the PCM ends
    while (audio_vox_idx < chart.nvox &&
           chart.vox[audio_vox_idx].ms <= song_ms) audio_vox_idx++;
    while (audio_note_idx < chart.nnotes &&
           chart.notes[audio_note_idx].ms <= song_ms) audio_note_idx++;
  }
  if (song_ms < 0) { // count-in clicks on the beat
    int32_t beat = beat_ms_now();
    if (beat > 0 && prev_ms / beat != song_ms / beat) {
      v_pad.midi = song_ms > -beat ? 84 : 79; v_pad.vol = 6;
    }
    return;
  }
  // vocal melody: real pitches from the chart (synth band only)
  while (!pcm && audio_vox_idx < chart.nvox && chart.vox[audio_vox_idx].ms <= song_ms) {
    aux_t *v = &chart.vox[audio_vox_idx++];
    v_vox.midi = v->pitch; v_vox.vol = 12;
    vox_until = v->ms + (v->dur > 80 ? v->dur : 80);
  }
  // guitar: chart lanes in the song's key, top note of a chord
  while (!pcm && audio_note_idx < chart.nnotes &&
         chart.notes[audio_note_idx].ms <= song_ms) {
    int32_t t = chart.notes[audio_note_idx].ms;
    int top = -1;
    while (audio_note_idx < chart.nnotes &&
           chart.notes[audio_note_idx].ms == t) {
      note_t *n = &chart.notes[audio_note_idx++];
      if (n->end_ms > sustain_until) sustain_until = n->end_ms;
      if (n->lane > top) top = n->lane;
    }
    if (top >= 0) { v_gtr.midi = lane_midi(top); v_gtr.vol = 9; }
  }
  // drums and bass: the chart's own tracks when it has them
  if (chart.ndrums) {
    while (audio_drum_idx < chart.ndrums &&
           chart.drums[audio_drum_idx].ms <= song_ms)
      drum(chart.drums[audio_drum_idx++].pitch);
  }
  if (chart.nbass) {
    while (audio_bass_idx < chart.nbass &&
           chart.bass[audio_bass_idx].ms <= song_ms) {
      aux_t *b = &chart.bass[audio_bass_idx++];
      v_bass.midi = bass_midi(b->pitch); v_bass.vol = 11;
    }
  }
  // fallback grid for plain charts: quiet drums, root bass, and a
  // soft arpeggio only when there is no vocal track to carry it.
  // The grid accumulates eighth durations so tempo changes do
  // not drift it off the beat.
  if (!chart.ndrums || !chart.nbass || !chart.nvox) {
    int32_t eighth = beat_ms_now() / 2;
    if (eighth <= 0) return;
    if (grid_next_ms < song_ms - 4 * eighth) { // resync after a jump
      grid_step = (int)(song_ms / eighth);
      grid_next_ms = (int32_t)grid_step * eighth;
    }
    while (grid_next_ms <= song_ms) {
      int within = grid_step & 7, bar = grid_step >> 3;
      if (!chart.ndrums) {
        drum(2); // hat
        if (within == 2 || within == 6) drum(1); // snare 2 + 4
        if (within == 0 || within == 4) drum(0); // kick 1 + 3
      }
      if (!chart.nbass && (within == 0 || within == 4 || within == 6)) {
        v_bass.midi = bass_midi(within == 6 ? 4 : 0); v_bass.vol = 9;
      }
      if (!pcm && !chart.nvox) {
        // i-VI-III-VII in minor, I-V-vi-IV in major, transposed
        static const int prog_min[4] = {0, 8, 3, 10};
        static const int prog_maj[4] = {0, 7, 9, 5};
        static const int arp_pat[8] = {0, 1, 2, 3, 2, 1, 2, 3};
        int chord = (key_minor() ? prog_min : prog_maj)[bar & 3];
        int third = (key_minor() && (bar & 3) == 0) ||
                    (!key_minor() && (bar & 3) == 2) ? 3 : 4;
        static const int shape[4] = {0, 0, 7, 12}; // +third below
        int base = 60 + root_pc(); if (base > 65) base -= 12;
        int step_note = shape[arp_pat[within]];
        if (arp_pat[within] == 1) step_note = third;
        v_pad.midi = base + chord + step_note;
        if (v_pad.midi > base + 16) v_pad.midi -= 12;
        v_pad.vol = within & 1 ? 3 : 4;
      }
      grid_step++;
      grid_next_ms += eighth;
    }
  }
}
// Exact equal-temperament frequencies: pitch-class table at
// octave 4 (Hz x100), shifted by octaves. Dividers are rounded,
// not truncated -- the old integer-Hz table was audibly sharp
// on low notes.
static int midi_hz_x100(int midi) {
  static const int pc[12] = {26163, 27718, 29366, 31113, 32963, 34923,
                             36999, 39200, 41530, 44000, 46616, 49388};
  int oct = midi / 12 - 1; // MIDI 60 = C4
  int hz = pc[((midi % 12) + 12) % 12];
  if (oct > 4) hz <<= (oct - 4);
  else if (oct < 4) hz >>= (4 - oct);
  return hz;
}
static void psg_tone(uint8_t snd[10], int ch, int midi, int vol) {
  while (midi < 45) midi += 12; // PSG floor ~110 Hz; AY plays it true
  unsigned hz = (unsigned)midi_hz_x100(midi);
  unsigned n = (357954500u + 16u * hz) / (32u * hz); // rounded divider
  if (!n) n = 1;
  if (n > 1023) n = 1023;
  snd[ch * 2] = (uint8_t)(0x80 | (ch << 5) | (n & 15));
  snd[ch * 2 + 1] = (uint8_t)((n >> 4) & 63);
  snd[2 + ch * 2] = (uint8_t)(0x90 | (ch << 5) | (15 - vol));
}
static void ay_tone(uint8_t ay[14], int ch, int midi, int vol) {
  unsigned hz = (unsigned)midi_hz_x100(midi);
  unsigned period = (178977300u + 8u * hz) / (16u * hz);
  if (!period) period = 1;
  if (period > 4095) period = 4095;
  ay[ch * 2] = (uint8_t)(period & 255);
  ay[ch * 2 + 1] = (uint8_t)((period >> 8) & 15);
  ay[8 + ch] = (uint8_t)vol;
}

// ---- playing the recording ----
// The kernel's sample stream (kernel.asm, a_pcm): a list is PCM_SAMPLES
// samples, each a slot of 333 T with its three volume writes and four bytes
// of picture, and the next list goes on in step. So the samples are evenly
// spaced, 10,749 a second, with no gap between lists.
//
// The lists come from pcm_pump(), which render() calls as it goes: the
// console plays a list again when the next isn't ready, and that's heard, so
// the sound can't wait for a slow picture. stream_pos counts the samples
// handed over. It is the song's clock (song_ms) while the stream plays, and
// the next list starts at exactly the sample after the last one's.
static bool stream_on;
static uint32_t stream_pos;          // the next list's first sample
static uint32_t stream_ramp;         // 0..512: fades the resting level in
static int stream_duck;              // 256 full, 128 after a miss
static uint8_t ay_sent[14]; static bool ay_known;
static void drums_bass_ay(uint8_t ay[14]) {
  memset(ay, 0, 14); ay[7] = 0x3F;
  if (!sgm_band) return;
  if (v_bass.vol > 0) {
    ay_tone(ay, 2, v_bass.midi, v_bass.vol > 7 ? 7 : v_bass.vol);
    ay[7] &= (uint8_t)~4;
  }
  if (noise_vol > 0) {
    ay[6] = (uint8_t)noise_ay_period;
    ay[8] = (uint8_t)(noise_vol / 2);
    ay[7] &= (uint8_t)~8;
  }
}
// picture bands: pattern/colour x bottom/middle/top thirds, in an order that
// goes round, so the highway comes first and nothing starves
static const uint16_t pcm_band_lo[6] = {4096, 10240, 2048, 8192, 0, 6144};
static uint16_t pcm_band_at[6];      // where the search in each got to
static uint8_t pcm_band_done;        // bits: no differences left, this list
static uint32_t pcm_refresh;
static uint32_t pcm_picture(void) {  // where the next four bytes go
  static const uint8_t order[4][6] = {
      {0, 1, 2, 3, 4, 5}, {2, 3, 0, 1, 4, 5},
      {1, 0, 3, 2, 5, 4}, {4, 5, 2, 3, 0, 1}};
  const uint8_t *ord = order[(stream_pos / PCM_SAMPLES) & 3];
  for (int b = 0; b < 6; b++) {
    int band = ord[b];
    if (pcm_band_done >> band & 1) continue;
    const uint32_t lo = pcm_band_lo[band];
    uint32_t at = pcm_band_at[band];
    for (uint32_t n = 0; n < 2048; n++, at = (at + 1) & 2047)
      if (frame_want[lo + at] != frame_shown[lo + at]) {
        if (at > 2044) at = 2044;
        pcm_band_at[band] = (uint16_t)((at + 4) & 2047);
        return lo + at;
      }
    pcm_band_done |= (uint8_t)(1 << band);
  }
  uint32_t i = pcm_refresh;          // nothing new: the same bytes again
  pcm_refresh = (i + 4) % (2 * FRAME_TABLE);
  return i;
}
static uint8_t *pcm_sample(uint8_t *p, uint32_t at) {
  int lv = at < pcm_samples ? pcm_levels[at] : PCM_REST;
  int duck = miss_flash > 0 ? 128 : 256;   // eased, so it doesn't click
  if (stream_duck != duck) stream_duck += stream_duck < duck ? 1 : -1;
  if (stream_duck != 256) lv = PCM_REST + (lv - PCM_REST) * stream_duck / 256;
  if (stream_ramp < 512) lv = lv * (int)stream_ramp++ / 512;
  const uint16_t a = pcm_table[lv];
  *p++ = (uint8_t)(0xD0 | (a & 15));
  *p++ = (uint8_t)(0xB0 | (a >> 4 & 15));
  *p++ = (uint8_t)(0x90 | a >> 8);
  return p;
}
static size_t build_pcm_list(uint8_t *out) {
  uint8_t *p = out;
  uint32_t at = stream_pos;
  *p++ = 0;                                    // the blank part: empty
  *p++ = 4; *p++ = PCM_SLOTS;
  pcm_band_done = 0;
  for (int k = 0; k < PCM_SLOTS; k++) {
    p = pcm_sample(p, at++);
    const uint32_t i = pcm_picture();
    const uint16_t address = (uint16_t)(i < FRAME_TABLE ? FRAME_PATTERN + i
                                                        : FRAME_COLOUR + i - FRAME_TABLE);
    *p++ = (uint8_t)address;
    *p++ = (uint8_t)(address >> 8 | 0x40);
    memcpy(p, frame_want + i, 4);
    memcpy(frame_shown + i, frame_want + i, 4);
    p += 4;
  }
  p = pcm_sample(p, at++);
  p = pcm_sample(p, at++);
  // a tone parked at a period of 1 again, or the noise off, in turn: a byte
  // the console misreads then doesn't last
  static const uint8_t park[4][2] = {{0x81, 0x00}, {0xA1, 0x00}, {0xC1, 0x00}, {0xFF, 0xFF}};
  memcpy(p, park[(stream_pos / PCM_SAMPLES) & 3], 2); p += 2;
  p = pcm_sample(p, at++);
  {  // three AY registers: those that changed, then the rest in turn
    static const uint8_t regs[7] = {7, 8, 10, 4, 5, 6, 9};
    static uint8_t turn;
    uint8_t ay[14]; int n = 0;
    drums_bass_ay(ay);
    for (int k = 0; k < 7 && n < 3; k++)
      if (!ay_known || ay[regs[k]] != ay_sent[regs[k]]) {
        ay_sent[regs[k]] = ay[regs[k]];
        *p++ = regs[k]; *p++ = ay[regs[k]]; n++;
      }
    ay_known = true;
    for (; n < 3; n++) {
      const uint8_t reg = regs[turn++ % 7];
      ay_sent[reg] = ay[reg];
      *p++ = reg; *p++ = ay[reg];
    }
  }
  p = pcm_sample(p, at++);
  return (size_t)(p - out);
}
static void pcm_pump(void) {
  if (!stream_on || cvf_waiting()) return;
  const size_t n = build_pcm_list(list);
  if (cvf_publish(list, n)) stream_pos += PCM_SAMPLES;
}
// the song's time at the start of the list the console is playing
static int32_t stream_ms(void) {
  const int64_t at = (int64_t)stream_pos - PCM_SAMPLES * (cvf_waiting() ? 2 : 1);
  return (int32_t)(at * 1000 / PCM_RATE);
}
static bool pcm_playing(void) {
  return state == ST_PLAY && !paused && pcm_ready && song_ms >= 0 &&
         (int64_t)song_ms * PCM_RATE / 1000 <
             (int64_t)pcm_samples + PCM_RATE;
}

// One list: PSG + AY (SGM) commands, then the frame diff.
// Channels: 0 vocal (or guitar/pad), 1 guitar (or pad), 2 bass.
static int blank_guard;
static size_t build_list(uint8_t *out) {
  // Lists after back-to-back PCM lists do not start in the
  // vertical blank (the PCM list overruns the frame, and the
  // first normal list's blank wait pushes its end into the next
  // frame too), so keep the blank part empty of video for a few
  // lists until the timing resyncs. Found by a full-length song
  // run in the simulator, strict: song end failed on the second
  // normal list.
  bool after_pcm = blank_guard > 0;
  if (blank_guard > 0) blank_guard--;
  // (with a recording to come, the silent tones wait parked for it)
  static const uint8_t parked[10] = {0x81, 0x00, 0x9F, 0xA1, 0x00, 0xBF,
                                     0xC1, 0x00, 0xDF, 0xFF};
  uint8_t snd[10]; memcpy(snd, pcm_ready ? parked : frame_psg_silence, 10);
  static uint8_t ay[14];
  for (int i = 0; i < 14; i++) ay[i] = 0;
  ay[7] = 0x3F; // all off; enabled per voice below
  if (state == ST_PLAY && !paused && !(pcm_ready && song_ms > -60)) {
    voice_t *ch0 = v_vox.vol > 0 ? &v_vox :
                   v_gtr.vol > 0 ? &v_gtr : &v_pad;
    voice_t *ch1 = ch0 == &v_vox && v_gtr.vol > 0 ? &v_gtr :
                   ch0 != &v_pad && v_pad.vol > 0 ? &v_pad : NULL;
    if (ch0->vol > 0) { psg_tone(snd, 0, ch0->midi, ch0->vol);
                        ay_tone(ay, 0, ch0->midi, ch0->vol); ay[7] &= ~1; }
    if (ch1 && ch1->vol > 0) { psg_tone(snd, 1, ch1->midi, ch1->vol);
                        ay_tone(ay, 1, ch1->midi, ch1->vol); ay[7] &= ~2; }
    if (v_bass.vol > 0) {
      psg_tone(snd, 2, v_bass.midi, v_bass.vol);
      ay_tone(ay, 2, v_bass.midi - 12, v_bass.vol); // true low bass
      ay[7] &= ~4;
    }
    if (noise_vol > 0) {
      snd[8] = (uint8_t)(0xE0 | noise_psg_rate);
      snd[9] = (uint8_t)(0xF0 | (15 - noise_vol));
      ay[6] = (uint8_t)noise_ay_period;
      ay[8] = (uint8_t)(noise_vol > ay[8] ? noise_vol : ay[8]);
      ay[7] &= ~8;
    }
  }
  size_t len = 0;
  out[len++] = 2; out[len++] = 10; memcpy(out + len, snd, 10); len += 10;
  out[len++] = 4; out[len++] = 14;
  for (int r = 0; r < 14; r++) { out[len++] = (uint8_t)r; out[len++] = ay[r]; }
  frame_out_t o = {out, len, 480 + FRAME_PSG_T(10) + 90 + 45 * 14};
  // rotate the diff start so no screen third starves when dense
  frame_cursor = (frame_no % 3) * (2 * FRAME_TABLE / 3);
  if (!after_pcm) frame_diff(&o, FRAME_BLANK_LIMIT, 23);
  o.list[o.len++] = 0; o.cost += FRAME_END_T;
  // after PCM, also cap the second part well under a frame: the
  // list started late, and a full-length one overruns again, so
  // the timing would never resync (strict full-song run)
  frame_diff(&o, after_pcm ? FRAME_BLANK_LIMIT : FRAME_LIST_LIMIT, 31);
  o.list[o.len++] = 0;
  return o.len;
}


// ---- input / gameplay ----
// USB guitars present as game pads (the SDK has no guitar type and
// does not expose the XInput subtype), and the mappings converge:
//   Xbox 360/One guitar (XInput): frets A B Y X LB, strum = d-pad
//     up/down, Back = star power, Start, whammy = right stick X,
//     tilt = right stick Y (orientation sensor)
//   PS3/Wii Rock Band guitar (HID dongle): frets Cross Circle
//     Triangle Square L1, strum = hat up/down, tilt = R1 button,
//     solo flag = L2, whammy = Z axis, Select/Start
//   PS3/PC Guitar Hero guitar (HID dongle): same fret buttons in
//     the generic HID order, strum = hat, Select/Start, whammy and
//     tilt on the right axes
// Through gamepad_t all of those are: frets SOUTH EAST NORTH WEST
// L, strum UP/DOWN, star MINUS (Back/Select) or R (PS3 tilt
// button) or tilt axis, Start PLUS, whammy rx, tilt ry, solo flag
// ZL or LSTICK. A plain pad gets the same mapping (face buttons in
// colour order + L), which replaces the old arbitrary pad layout.
// Wii guitars on a USB adapter present as whichever of the above
// the adapter emulates. Both pad slots are read, so a guitar
// plugged in second still plays.
//
// Craig's real guitar (2026-12-31, a wired Xbox 360 X-Plorer):
// Pad Test shows the frets as B A X Y L, and v0.19 (lanes EAST
// SOUTH WEST NORTH L) played with Green/Red and Yellow/Blue
// swapped, so the lanes are SOUTH EAST NORTH WEST L (A B Y X L,
// the documented order). Orange is L, as v0.12 had it; it and
// strum (d-pad up/down) looked dead because cvin_update() read
// pad 0 before poll_guitar() each frame and consumed the latched
// tap (cvpad_get clears the latch), so a quick strum/orange tap
// released before the poll never registered. poll_guitar() now
// runs first. Keypad 0 flips to the B A X Y L order; the menu
// shows fret lamps plus the raw pad word/axes.
static int kb_mask, kb_strum;
static bool gtr_flip;          // reversed fret order (see above)
static bool gtr_flip_set;      // Craig flipped it himself: keep it
static uint8_t frame_console_pressed;  // Coleco controller only:
static int frame_console_key;  // a guitar's face buttons must not
                               // leak in as fire buttons / * / #
static struct {
  bool present;
  const char *kind;
  int mask;              // fret lanes held
  int pressed_mask;      // fret lanes that went down this frame
  uint32_t buttons, pressed;
  int lx, ly;
  bool strum_edge;
  int whammy;            // 0..~4000 from calibrated rest
  bool tilt_edge;
} gtr;
static void poll_guitar(void) {
  static uint32_t prev_buttons;
  static int whammy_rest = 2048, tilt_armed = 1;
  static bool announced;
  gamepad_t gp; bool have = false; const char *kind = NULL;
  for (int n = 0; n < 2 && !have; n++)
    if (cvusb_pad(n, &gp)) { have = true; kind = cvusb_pad_kind(n); }
  gtr.present = have; gtr.kind = kind;
  if (!have) { gtr.mask = gtr.pressed_mask = 0; gtr.buttons = gtr.pressed = 0; gtr.lx = gtr.ly = 0; gtr.strum_edge = false; pad_disp_present = false; prev_buttons = 0; gtr_guard = false; return; }
  if (!gtr_flip_set)
    gtr_flip = kind && (strstr(kind, "HID") != NULL ||
                        strstr(kind, "XBOX 360") != NULL);
  if (!announced) {
    announced = true;
    static char note[48];
    snprintf(note, sizeof note, "YARG: guitar/pad %s", kind ? kind : "?");
    cvf_note(note);
  }
  static const uint32_t fret_btn[5] =        // B A X Y L (alternate)
      {GP_EAST, GP_SOUTH, GP_WEST, GP_NORTH, GP_L};
  static const uint32_t fret_btn_flip[5] =   // A B Y X L (X-Plorer)
      {GP_SOUTH, GP_EAST, GP_NORTH, GP_WEST, GP_L};
  const uint32_t *fb5 = gtr_flip ? fret_btn_flip : fret_btn;
  int prev_mask = gtr.mask;
  gtr.mask = 0;
  for (int i = 0; i < 5; i++) if (gp.buttons & fb5[i]) gtr.mask |= 1 << i;
  gtr.pressed_mask = gtr.mask & ~prev_mask;
  gtr.buttons = gp.buttons;
  gtr.pressed = gp.buttons & ~prev_buttons;
  if (gtr_guard && !(gp.buttons & GTR_GUARD_MASK)) gtr_guard = false;
  if (gtr_guard) gtr.pressed &= ~GTR_GUARD_MASK;
  prev_buttons = gp.buttons;
  gtr.lx = gp.lx; gtr.ly = gp.ly;
  pad_disp_present = true; pad_disp_buttons = gp.buttons;
  pad_disp_lx = gp.lx; pad_disp_ly = gp.ly;
  { // strum may land on the left stick in the pad table: edge on
    // deflection either way, re-arm near centre
    static bool stick_armed = true;
    int d = gp.lx > 1200 || gp.lx < -1200 ||
            gp.ly > 1200 || gp.ly < -1200;
    gtr.strum_edge = d && stick_armed;
    if (d) stick_armed = false;
    else if (gp.lx > -500 && gp.lx < 500 &&
             gp.ly > -500 && gp.ly < 500) stick_armed = true;
  }
  // whammy rests at one end of rx (Xbox: -2048); calibrate the rest
  // as the lowest seen, so any rest position works
  if (gp.rx < whammy_rest) whammy_rest = gp.rx;
  gtr.whammy = gp.rx - whammy_rest;
  if (gtr.whammy < 0) gtr.whammy = 0;
  // tilt axis: fire once when ry rises high, re-arm when it falls
  gtr.tilt_edge = false;
  if (tilt_armed && gp.ry > 1400) { gtr.tilt_edge = true; tilt_armed = 0; }
  else if (gp.ry < 800) tilt_armed = 1;
}
static bool guitar_strum(void) {
  // Craig's X-Plorer strum did not arrive as up/down: take any
  // d-pad direction, stick click, or left-stick deflection
  return (gtr.pressed & (GP_UP | GP_DOWN | GP_LEFT | GP_RIGHT |
                          GP_LSTICK | GP_RSTICK)) != 0 ||
         gtr.strum_edge;
}
static bool guitar_star(void) {
  return (gtr.pressed & (GP_MINUS | GP_R)) != 0
         || gtr.tilt_edge;
}
static void apply_usb(void) {
  cvkey_t k;
  for (int budget = 32; budget-- > 0 && cvusb_key(&k);) {
    int lane = -1;
    if (k.ascii >= '1' && k.ascii <= '5') lane = k.ascii - '1';
    else {
      const char *keys = "asdfg";
      for (int i = 0; i < 5; i++)
        if (tolower((unsigned char)k.ascii) == keys[i]) lane = i;
    }
    if (lane >= 0) {
      if (k.down) kb_mask |= 1 << lane; else kb_mask &= ~(1 << lane);
    }
    if ((k.ascii == ' ' || k.ascii == '\r' || k.ascii == '\n') && k.down) kb_strum = 1;
  }
}
static void try_hit(int mask, bool tap_lane_valid, int tap_lane) {
  // nearest unhit note group within 140ms
  int best = -1; int32_t best_dt = 100000;
  for (int i = next_note; i < chart.nnotes; i++) {
    note_t *n = &chart.notes[i];
    int32_t dt = n->ms - song_ms; if (dt < 0) dt = -dt;
    if (n->ms - song_ms > 200) break;
    if (!n->hit && dt < best_dt) { best_dt = dt; best = i; }
  }
  if (best < 0 || best_dt > 140) return;
  int32_t t = chart.notes[best].ms;
  bool ok = true; int group_mask = 0;
  for (int i = best; i < chart.nnotes && chart.notes[i].ms == t; i++) {
    if (chart.notes[i].lane == 5) { if (mask) ok = false; }
    else {
      group_mask |= 1 << chart.notes[i].lane;
      if (tap_lane_valid) { if (chart.notes[i].lane != tap_lane) ok = false; }
      else if (!(mask & (1 << chart.notes[i].lane))) ok = false;
    }
  }
  if (!tap_lane_valid && mask != group_mask && group_mask) {
    // strum: extra frets held = miss (open note needs no frets)
    if (mask & ~group_mask) ok = false;
  }
  if (!ok) return;
  int group_notes = 0;
  for (int i = best; i < chart.nnotes && chart.notes[i].ms == t; i++) {
    chart.notes[i].hit = 1; hits++; group_notes++;
    if (chart.notes[i].lane < 5) spawn_burst(chart.notes[i].lane);
  }
  if (v_gtr.vol > 0) v_gtr.vol = 11; // accent the guitar on a hit
  // combo counts notes, not strums: a 3-note chord is +3 (Craig:
  // combo number didn't look right in the Visions video, where
  // chords are constant and combo lagged hits)
  combo += group_notes; if (combo > max_combo) max_combo = combo;
  int mult = (combo >= 30 ? 4 : combo >= 20 ? 3 : combo >= 10 ? 2 : 1) *
             (star_active ? 2 : 1);
  score += (best_dt <= 60 ? 100 : 50) * mult * group_notes;
  if (!star_active && star_meter < 1000) {
    star_meter += 25; if (star_meter > 1000) star_meter = 1000;
  }
  judgement = best_dt <= 60 ? 1 : 2; judge_timer = 30;
}
static void game_frame(void) {
  int32_t prev_ms = song_ms;
  // fret mask: keyboard + pad buttons + keypad tap
  int mask = kb_mask | gtr.mask;
  int key = frame_console_key;
  int tap = (key >= 1 && key <= 5) ? key - 1 : -1;
  if (tap >= 0) mask |= 1 << tap;
  if (autoplay) { // frets follow the chart; groups strum themselves
    mask = 0;
    for (int i = next_note; i < chart.nnotes; i++) {
      note_t *n = &chart.notes[i];
      if (n->ms - song_ms > 130) break;
      if (n->lane < 5 && n->end_ms >= song_ms - 40) mask |= 1 << n->lane;
    }
    tap = -1;
  }
  fret_mask = mask;
  bool strum = kb_strum || guitar_strum() ||
               (frame_console_pressed & (CVIN_FIRE_L | CVIN_FIRE_R));
  // star power: Back/Select, PS3 tilt button, or tilt the neck up
  if (!autoplay && !star_active && star_meter >= 500 && guitar_star())
    star_active = true;
  if (star_active) {
    star_meter -= 2;
    if (star_meter <= 0) { star_meter = 0; star_active = false; }
  }
  // Rock Band solo frets: solo flag held + fret tap = auto-strum
  bool solo_tap = !gtr_guard &&
                  (gtr.buttons & (GP_ZL | GP_LSTICK)) &&
                  gtr.pressed_mask;
  kb_strum = 0;
  if (state == ST_PLAY && song_ms >= -500) {
    if (autoplay) {
      for (int i = next_note; i < chart.nnotes; i++) {
        if (chart.notes[i].ms > song_ms + 8) break;
        if (!chart.notes[i].hit) {
          int gm = 0; int32_t t = chart.notes[i].ms;
          for (int j = i; j < chart.nnotes && chart.notes[j].ms == t; j++)
            if (chart.notes[j].lane < 5) gm |= 1 << chart.notes[j].lane;
          try_hit(gm, false, -1);
        }
      }
    }
    else if (solo_tap) try_hit(mask, false, -1);
    else if (tap >= 0) try_hit(mask, true, tap);
    else if (strum) try_hit(mask, false, -1);
    // sustain scoring
    for (int i = next_note; i < chart.nnotes; i++) {
      note_t *n = &chart.notes[i];
      if (n->ms - song_ms > 0) break;
      if (n->hit == 1 && n->end_ms > song_ms && n->lane < 5 &&
          (mask & (1 << n->lane))) {
        score += 1;
        if (gtr.whammy > 400) {      // whammy a sustain: points + star
          score += gtr.whammy / 1024;
          if (!star_active && star_meter < 1000) star_meter += 2;
        }
      }
    }
  }
  if (stream_on) {
    const int32_t t = stream_ms();     // the recording is the clock
    if (t > song_ms) song_ms = t;
  } else {                             // a TV frame, 16.683 ms
    song_ms_acc += 100000;
    song_ms += song_ms_acc / 6000;
    song_ms_acc %= 6000;
  }
  // misses
  while (next_note < chart.nnotes &&
         chart.notes[next_note].ms < song_ms - 140) {
    if (!chart.notes[next_note].hit) {
      chart.notes[next_note].hit = 2; misses++;
      combo = 0; judgement = 3; judge_timer = 30; miss_flash = 10;
      v_gtr.vol = 0; sustain_until = 0; drum(1); // guitar drops out
    }
    next_note++;
  }
  if (judge_timer > 0) judge_timer--;
  for (int l = 0; l < 5; l++) if (hit_flash[l] > 0) hit_flash[l]--;
  if (miss_flash > 0) miss_flash--;
  for (int i = 0; i < 64; i++) if (particles[i].life > 0) {
    particles[i].life--;
    particles[i].x += particles[i].vx;
    particles[i].y += particles[i].vy;
    particles[i].vy++;
  }
  audio_frame(prev_ms);
  if (song_ms > chart.length_ms && chart.nnotes) state = ST_DONE;
}

int main(void) {
  static const cvf_config_t cfg = {yargkernel_bin, YARGKERNEL_BIN_LEN,
                                   handoff_bin, HANDOFF_BIN_LEN};
  cvf_start(&cfg);
  cvd_start();
  cvf_note("YARG rhythm - demo ready");
  cvin_init(&pad);
  const cvl_t *block = cvf_launch();
  const bool have_file = block && block->path[0];
  // PSRAM layout: fb, chart, file buffer, vorbis alloc + input, PCM
  if (cvpsram_init()) {
    psram_base = CVPSRAM_CACHED;
    chart_p = (chart_t *)(psram_base + 0x10000);
    entries = (entry_t *)(psram_base + 0x29000); // 26K, before file_buf
    file_buf = psram_base + 0x30000; file_cap = 1024 * 1024;
    pcm_levels = psram_base + PCM_OFF;
    art_fb = psram_base + ART_OFF;
    caches = (cache_t *)(psram_base + 0x142000);  // 16K, art..zip window
    zip_window = psram_base + ZIP_WINDOW_OFF;
  }
  chart_demo(&chart);
  size_t len = frame_names_list(list);
  bool pending = true; uint32_t seen = 0;
  for (;;) {
    cvf_task(time_us_32());
    if (tried) cvusb_task();
    if (pending && cvf_publish(list, len)) pending = false;
    pcm_pump();
    if (pending || cvf_frames() == seen) continue;
    uint32_t frames_now = cvf_frames();
    uint32_t frames_delta = frames_now - seen;
    seen = frames_now;
    // If render missed TV frames, the song clock must still advance
    // by real elapsed time, else the song plays in slow motion.
    if (frames_delta > 1 && state == ST_PLAY && !paused && !stream_on)
      song_ms += (int32_t)((frames_delta - 1) * 16683 / 1000);
    uint8_t joy, fire, key;
    cvf_input(&joy, &fire, &key);
    if (fire & 4) f18a = true; // spare bits: kernel found an F18A,
    if (fire & 8) sgm = true;  // a Super Game Module
    cvin_frame(&pad, joy, fire, key);
    // cvin_update() after poll_guitar() below: it reads pad 0 and
    // would consume the latched tap a quick strum relies on
    { static uint8_t prev_console_held; static int prev_console_key = -1;
      frame_console_pressed = pad.console_held & ~prev_console_held;
      prev_console_held = pad.console_held;
      frame_console_key = pad.console_key != prev_console_key
                              ? pad.console_key : -1;
      prev_console_key = pad.console_key; }
    if (!tried && seen >= 2) {
      tried = true;
      cvusb_start();
      if (cvsd_init() && fs_mount(&fs, cvsd_read) == FS_OK) {
        mounted = true;
        fs_set_writer(&fs, cvsd_write);   // for the audio cache file
        scan_dir("/YARG", 0);
        if (have_file) {
          // launched RB3/STFS file from anywhere
          const char *base = strrchr(block->path, '/');
          base = base ? base + 1 : block->path;
          entry_t *found = NULL;
          for (int i = 0; i < nentries; i++)
            if (!strcasecmp(entries[i].path, block->path)) found = &entries[i];
          if (!found) {
            fs_file_t f;
            if (cvsd_open_launched(&fs, block, false, &f) == FS_OK) {
              int before = nentries;
              if (has_ext(base, ".zip") || has_ext(base, ".7z"))
                add_zip(&f, block->path, base);
              else if (stfs_magic(&f)) add_stfs(&f, block->path, base);
              if (nentries > before) found = &entries[nentries - 1];
            }
            // a launched loose .chart etc is not played
          }
          if (found && found->is_7z) begin_unpack(found);
          else if (found && load_entry(found)) after_load(found);
        }
        if (state == ST_MENU)
          snprintf(status, sizeof status, "%d SONGS IN /YARG + DEMO", nentries);
      } else snprintf(status, sizeof status, "NO SD - DEMO ONLY");
    }
    apply_usb();
    poll_guitar();
    cvin_update(&pad);
    frame_no++;
    if (state == ST_MENU) {
      art_for_sel();
      int total = nentries + 1;
      uint8_t pressed = frame_console_pressed;
      static int idle_frames;
      if (pressed || kb_mask || gtr.buttons) idle_frames = 0; else idle_frames++;
      if (frame_console_key == CVIN_HASH) autoplay = !autoplay;
      if (frame_console_key == 0) {  // flip the guitar fret order
        gtr_flip = !gtr_flip; gtr_flip_set = true;
        snprintf(status, sizeof status, "GUITAR FRETS %s",
                 gtr_flip ? "ABYXL" : "BAXYL");
      }
      if (frame_console_key == 9 && sgm) sgm_band = !sgm_band;
      if (idle_frames > 600 && !autoplay) { // attract mode
        autoplay = true; idle_frames = 0;
        if (!demo_loaded) { chart_demo(&chart); demo_loaded = true; }
        pcm_ready = false; start_song();
      }
      // guitar: strum up/down (or d-pad left/right) moves, green
      // fret or Start picks -- as on the real menus
      if ((pressed & CVIN_DOWN) || (gtr.pressed & (GP_DOWN | GP_RIGHT | GP_LSTICK | GP_RSTICK)) || gtr.strum_edge)
        sel = (sel + 1) % total;
      if ((pressed & CVIN_UP) || (gtr.pressed & (GP_UP | GP_LEFT)))
        sel = (sel + total - 1) % total;
      if ((pressed & (CVIN_FIRE_L | CVIN_FIRE_R)) || kb_strum ||
          ((gtr.pressed_mask & 1) || (gtr.pressed & GP_PLUS))) {
        kb_strum = 0;
        if (sel == 0) { if (!demo_loaded) { chart_demo(&chart); demo_loaded = true; } pcm_ready = false; start_song(); }
        else if (entries[sel - 1].is_7z) begin_unpack(&entries[sel - 1]);
        else if (load_entry(&entries[sel - 1])) after_load(&entries[sel - 1]);
      }
      fret_mask = kb_mask | gtr.mask;
    } else if (state == ST_DIFF) {
      uint8_t pressed = frame_console_pressed;
      // move among charted levels only (display Easy..Expert)
      int move = 0;
      if ((pressed & CVIN_DOWN) || (gtr.pressed & (GP_DOWN | GP_RIGHT)))
        move = 1;
      if ((pressed & CVIN_UP) || (gtr.pressed & (GP_UP | GP_LEFT)))
        move = -1;
      if (move) {
        int row = 3 - diff_sel;
        for (int i = 0; i < 4; i++) {
          row = (row + move + 4) % 4;
          if (chart.diff_avail & (1 << (3 - row))) break;
        }
        diff_sel = 3 - row;
      }
      // frets / keypad 1-4 select Easy..Expert directly
      static int prev_kb_mask;
      int kb_new = kb_mask & ~prev_kb_mask; prev_kb_mask = kb_mask;
      int direct = gtr.pressed_mask | kb_new;
      for (int row = 0; row < 4; row++)
        if ((direct & (1 << row)) && (chart.diff_avail & (1 << (3 - row))))
          diff_sel = 3 - row;
      if (frame_console_key >= 1 && frame_console_key <= 4 &&
          (chart.diff_avail & (1 << (4 - frame_console_key))))
        diff_sel = 4 - frame_console_key;
      fret_mask = kb_mask | gtr.mask;
      if (frame_console_key == CVIN_STAR) {
        state = ST_MENU;
        snprintf(status, sizeof status, "%d SONGS IN /YARG + DEMO", nentries);
      } else if ((pressed & (CVIN_FIRE_L | CVIN_FIRE_R)) || kb_strum ||
                 guitar_strum() || (gtr.pressed & GP_PLUS)) {
        kb_strum = 0;
        diff_pref = diff_sel;
        entry_t *e = diff_entry;
        if (diff_sel == chart.diff_idx || load_entry_diff(e, diff_sel))
          begin_audio(e);
        else state = ST_MENU;
      }
    } else if (state == ST_CONVERT) {
      if (frame_console_key == CVIN_STAR) conv_cancel();
      else conv_frame();
    } else if (state == ST_PLAY) {
      if (gtr.pressed & GP_PLUS) paused = !paused;   // guitar Start
      if (!paused) game_frame();
      else fret_mask = kb_mask | gtr.mask;
      int k2 = frame_console_key;
      if (k2 == CVIN_STAR || (autoplay && (k2 >= 0 ||
          (frame_console_pressed & (CVIN_FIRE_L | CVIN_FIRE_R)) ||
          gtr.pressed))) {
        state = ST_MENU; autoplay = false; paused = false;
      }
    } else { // done
      if ((frame_console_pressed & (CVIN_FIRE_L | CVIN_FIRE_R)) ||
          ((gtr.pressed_mask & 1) || (gtr.pressed & GP_PLUS)))
        state = ST_MENU;

    }
    (void)mounted; (void)prev_fret_mask;
    render();
    if (pcm_playing()) {
      if (!stream_on) {
        stream_on = true;
        stream_pos = (uint32_t)((int64_t)(song_ms + 17) * PCM_RATE / 1000);
        stream_ramp = 0; stream_duck = 256; ay_known = false;
      }
      pcm_pump();
      continue;
    }
    if (stream_on) { stream_on = false; blank_guard = 4; }
    len = build_list(list);
    pending = true;
  }
}
