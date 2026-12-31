#include "zip.h"
#include <stdio.h>
// ZIP + inflate (RFC 1950/1951), streaming, and 7z listing. See zip.h.
static uint16_t rd16(const uint8_t *p) { return p[0] | (p[1] << 8); }
static uint32_t rd32(const uint8_t *p) {
  return p[0] | (p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
// ---- 7z archive header (Copy/LZMA/LZMA2 folders) ----
// Craig's TBRB song arrived as a solid LZMA2 .7z (16 MB dictionary,
// bigger than the cart's 8 MB PSRAM), so entries here are only
// listed: main.c unpacks each folder sequentially once to files in
// /YARG, serving far-back LZMA matches from the extracted history.
// Format per the LZMA SDK's DOC/7zFormat.txt.
#include "lzma2_dec.h"
typedef struct { const uint8_t *p, *end; bool err; } z7r_t;
static uint64_t z7_num(z7r_t *r) {
  if (r->p >= r->end) { r->err = true; return 0; }
  uint8_t first = *r->p++;
  uint64_t value = 0;
  for (int i = 0; i < 8; i++) {
    if (!(first & (0x80 >> i))) {
      value |= (uint64_t)(first & (0xFF >> (i + 1))) << (8 * i);
      return value;
    }
    if (r->p >= r->end) { r->err = true; return 0; }
    value |= (uint64_t)(*r->p++) << (8 * i);
  }
  return value;
}
static uint8_t z7_byte(z7r_t *r) {
  if (r->p >= r->end) { r->err = true; return 0; }
  return *r->p++;
}
static void z7_skip(z7r_t *r, uint64_t n) {
  if ((uint64_t)(r->end - r->p) < n) { r->err = true; r->p = r->end; }
  else r->p += n;
}
// digests: AllAreDefined byte, optional defined bitset, CRC32s
static void z7_digests(z7r_t *r, int count) {
  uint8_t all = z7_byte(r);
  int defined = count;
  if (!all) {
    defined = 0;
    for (int i = 0; i < count; i++) {
      if (i % 8 == 0 && r->p >= r->end) { r->err = true; return; }
      if (r->p[i / 8] & (0x80 >> (i % 8))) defined++;
    }
    z7_skip(r, (count + 7) / 8);
  }
  z7_skip(r, (uint64_t)defined * 4);
}
typedef struct {
  uint32_t pack_pos, pack_sizes[ZIP_MAX_FOLDERS];
  int npack;
  zip_folder_t folders[ZIP_MAX_FOLDERS]; int nfolders;
  int folder_subs[ZIP_MAX_FOLDERS];       // unpack streams per folder
  uint32_t sub_sizes[ZIP_MAX_ENTRIES]; int nsubs; // per sub-stream
  bool have_sub_sizes;
} z7_streams_t;
static bool z7_streams_info(z7r_t *r, z7_streams_t *s) {
  memset(s, 0, sizeof *s);
  for (int i = 0; i < ZIP_MAX_FOLDERS; i++) s->folder_subs[i] = 1;
  for (;;) {
    uint8_t id = z7_byte(r);
    if (r->err || id == 0) return !r->err;
    if (id == 0x06) { // PackInfo
      s->pack_pos = (uint32_t)z7_num(r);
      uint64_t n = z7_num(r);
      if (n > ZIP_MAX_FOLDERS) return false;
      s->npack = (int)n;
      for (;;) {
        uint8_t t = z7_byte(r);
        if (r->err || t == 0) break;
        if (t == 0x09) {
          for (int i = 0; i < s->npack; i++)
            s->pack_sizes[i] = (uint32_t)z7_num(r);
        } else if (t == 0x0A) z7_digests(r, s->npack);
        else return false;
      }
    } else if (id == 0x07) { // UnpackInfo
      if (z7_byte(r) != 0x0B) return false; // kFolder
      uint64_t nf = z7_num(r);
      if (nf > ZIP_MAX_FOLDERS) return false;
      s->nfolders = (int)nf;
      if (z7_byte(r) != 0) return false; // external folders unsupported
      for (int f = 0; f < s->nfolders; f++) {
        uint64_t ncoders = z7_num(r);
        if (ncoders != 1) return false; // single-coder folders only
        uint8_t cb = z7_byte(r);
        int idlen = cb & 0x0F;
        if (idlen < 1 || idlen > 8 || r->end - r->p < idlen) return false;
        const uint8_t *cid = r->p; r->p += idlen;
        zip_folder_t *fo = &s->folders[f];
        if (idlen == 1 && cid[0] == 0x00) fo->coder = ZIP_CODER_COPY;
        else if (idlen == 1 && cid[0] == 0x21) fo->coder = ZIP_CODER_LZMA2;
        else if (idlen == 3 && cid[0] == 0x03 && cid[1] == 0x01 &&
                 cid[2] == 0x01) fo->coder = ZIP_CODER_LZMA;
        else return false; // BCJ/Delta/PPMd/etc not supported
        uint64_t nin = 1, nout = 1;
        if (cb & 0x10) { nin = z7_num(r); nout = z7_num(r); }
        if (nin != 1 || nout != 1) return false;
        if (cb & 0x20) {
          uint64_t ps = z7_num(r);
          if (ps > 5 || (uint64_t)(r->end - r->p) < ps) return false;
          memcpy(fo->props, r->p, (size_t)ps);
          fo->props_size = (uint8_t)ps;
          r->p += ps;
        }
        // no bind pairs (one coder, one out stream), one packed stream
      }
      if (z7_byte(r) != 0x0C) return false; // CodersUnpackSize
      for (int f = 0; f < s->nfolders; f++)
        s->folders[f].unpack_size = (uint32_t)z7_num(r);
      for (;;) {
        uint8_t t = z7_byte(r);
        if (r->err || t == 0) break;
        if (t == 0x0A) z7_digests(r, s->nfolders);
        else return false;
      }
    } else if (id == 0x08) { // SubStreamsInfo
      for (;;) {
        uint8_t t = z7_byte(r);
        if (r->err || t == 0) break;
        if (t == 0x0D) {
          int total = 0;
          for (int f = 0; f < s->nfolders; f++) {
            uint64_t n = z7_num(r);
            if (n > ZIP_MAX_ENTRIES) return false;
            s->folder_subs[f] = (int)n; total += (int)n;
          }
          s->nsubs = total;
        } else if (t == 0x09) {
          // sizes for all but the last sub-stream of each folder
          s->have_sub_sizes = true;
          int idx = 0;
          for (int f = 0; f < s->nfolders; f++)
            for (int k = 0; k + 1 < s->folder_subs[f]; k++) {
              if (idx >= ZIP_MAX_ENTRIES) return false;
              s->sub_sizes[idx++] = (uint32_t)z7_num(r);
            }
          s->nsubs = idx; // filled in fully by the caller walk below
        } else if (t == 0x0A) {
          int total = 0;
          for (int f = 0; f < s->nfolders; f++) total += s->folder_subs[f];
          z7_digests(r, total);
        } else return false;
      }
    } else return false;
    if (r->err) return false;
  }
}
// header-decode scratch lives in the PSRAM window area (RAM is
// full): window+0 dic 32K, +32K header, +64K probs 24K, +88K in 8K
static uint8_t *z7_probs_mem;
static size_t z7_probs_used;
void *z7_bump_alloc(ISzAllocPtr p, size_t size) {
  (void)p;
  size = (size + 15) & ~(size_t)15;
  if (!z7_probs_mem || z7_probs_used + size > 24u * 1024) return NULL;
  void *r = z7_probs_mem + z7_probs_used;
  z7_probs_used += size;
  return r;
}
void z7_bump_free(ISzAllocPtr p, void *a) { (void)p; (void)a; }
// Decode one folder stream into buf (encoded header; small).
static bool z7_decode_folder(zip_t *z, const zip_folder_t *fo,
                             uint8_t *buf, uint32_t len) {
  uint8_t *in = z->window + 88u * 1024;
  uint32_t in_off = 0, in_len = 0, in_pos = 0, done = 0;
  if (fo->coder == ZIP_CODER_COPY)
    return len <= fo->pack_size &&
           z->read(z->ctx, fo->pack_off, buf, len);
  z7_probs_mem = z->window + 64u * 1024;
  z7_probs_used = 0; // probs bump buffer (header decode only)
  ISzAlloc alloc = {z7_bump_alloc, z7_bump_free};
  CLzma2Dec d2; CLzmaDec d1;
  bool is2 = fo->coder == ZIP_CODER_LZMA2;
  if (is2) {
    Lzma2Dec_CONSTRUCT(&d2);
    if (Lzma2Dec_AllocateProbs(&d2, fo->props[0], &alloc)) return false;
    d2.decoder.dic = z->window; d2.decoder.dicBufSize = 32768;
    d2.decoder.histFetch = NULL;
    Lzma2Dec_Init(&d2);
  } else {
    LzmaDec_CONSTRUCT(&d1);
    if (LzmaDec_AllocateProbs(&d1, fo->props, fo->props_size, &alloc))
      return false;
    d1.dic = z->window; d1.dicBufSize = 32768; d1.histFetch = NULL;
    LzmaDec_Init(&d1);
  }
  while (done < len) {
    if (in_pos >= in_len) {
      uint32_t n = fo->pack_size - in_off;
      if (n > 8192) n = 8192;
      if (!n || !z->read(z->ctx, fo->pack_off + in_off, in, n))
        return false;
      in_off += n; in_len = n; in_pos = 0;
    }
    size_t dl = len - done, sl = in_len - in_pos;
    ELzmaStatus st;
    SRes res = is2
        ? Lzma2Dec_DecodeToBuf(&d2, buf + done, &dl, in + in_pos, &sl,
                               LZMA_FINISH_ANY, &st)
        : LzmaDec_DecodeToBuf(&d1, buf + done, &dl, in + in_pos, &sl,
                              LZMA_FINISH_ANY, &st);
    if (res) return false;
    in_pos += (uint32_t)sl; done += (uint32_t)dl;
    if (!dl && !sl) return false;
  }
  return true;
}
static int z7_open(zip_t *z) {
  uint8_t sig[32];
  if (z->file_size < 32 || !z->read(z->ctx, 0, sig, 32)) return -1;
  if (memcmp(sig, "7z\xBC\xAF\x27\x1C", 6)) return -1;
  uint64_t next_off = 0, next_size = 0;
  for (int i = 0; i < 8; i++) {
    next_off |= (uint64_t)sig[12 + i] << (8 * i);
    next_size |= (uint64_t)sig[20 + i] << (8 * i);
  }
  uint8_t *hdr = z->window + 32768;
  if (next_size > 32768 || 32 + next_off + next_size > z->file_size)
    return -1;
  if (!z->read(z->ctx, 32 + (uint32_t)next_off, hdr, (uint32_t)next_size))
    return -1;
  z7r_t r = {hdr, hdr + next_size, false};
  z7_streams_t main_s;
  bool have_main = false;
  if (z7_byte(&r) == 0x17) { // encoded header: decode it, then reparse
    z7_streams_t enc;
    if (!z7_streams_info(&r, &enc) || enc.nfolders != 1) return -1;
    zip_folder_t *fo = &enc.folders[0];
    fo->pack_off = 32 + enc.pack_pos;
    fo->pack_size = enc.pack_sizes[0];
    if (fo->unpack_size > 32768) return -1;
    if (!z7_decode_folder(z, fo, hdr, fo->unpack_size)) return -1;
    r.p = hdr; r.end = hdr + fo->unpack_size; r.err = false;
  }
  if (z7_byte(&r) != 0x01) return -1; // kHeader
  // files info collected as we go
  static char names[ZIP_MAX_ENTRIES][64];
  static uint8_t empty_stream[ZIP_MAX_ENTRIES];
  int nfiles = 0;
  for (;;) {
    uint8_t id = z7_byte(&r);
    if (r.err) return -1;
    if (id == 0) break;
    if (id == 0x02) { // ArchiveProperties: skip
      for (;;) {
        uint8_t t = z7_byte(&r);
        if (r.err || t == 0) break;
        z7_skip(&r, z7_num(&r));
      }
    } else if (id == 0x03) { // AdditionalStreamsInfo: skip (parse+drop)
      z7_streams_t drop;
      if (!z7_streams_info(&r, &drop)) return -1;
    } else if (id == 0x04) { // MainStreamsInfo
      if (!z7_streams_info(&r, &main_s)) return -1;
      have_main = true;
    } else if (id == 0x05) { // FilesInfo
      uint64_t nf = z7_num(&r);
      if (nf > ZIP_MAX_ENTRIES) return -1;
      nfiles = (int)nf;
      memset(empty_stream, 0, sizeof empty_stream);
      for (int i = 0; i < nfiles; i++) names[i][0] = 0;
      for (;;) {
        uint8_t t = z7_byte(&r);
        if (r.err || t == 0) break;
        uint64_t size = z7_num(&r);
        const uint8_t *prop_end = r.p + size;
        if (prop_end > r.end) return -1;
        if (t == 0x0E) { // EmptyStream bitset
          for (int i = 0; i < nfiles; i++)
            empty_stream[i] = (r.p[i / 8] >> (7 - i % 8)) & 1;
        } else if (t == 0x11) { // Name: external byte + UTF-16LE
          if (z7_byte(&r) != 0) return -1;
          for (int i = 0; i < nfiles; i++) {
            int o = 0;
            for (;;) {
              if (r.end - r.p < 2) return -1;
              uint16_t c = r.p[0] | (r.p[1] << 8); r.p += 2;
              if (!c) break;
              if (o < 63) names[i][o++] = c < 128 ? (char)c : '?';
            }
            names[i][o] = 0;
            // 7z names use backslash on Windows-created archives
            for (int k = 0; names[i][k]; k++)
              if (names[i][k] == '\\') names[i][k] = '/';
          }
        }
        r.p = prop_end;
      }
    } else return -1;
  }
  if (!have_main || !nfiles) return -1;
  // folders: packed streams in order after PackPos (relative to 32)
  uint32_t pack_at = 32 + main_s.pack_pos;
  z->nfolders = main_s.nfolders;
  for (int f = 0; f < z->nfolders; f++) {
    z->folders[f] = main_s.folders[f];
    z->folders[f].pack_off = pack_at;
    z->folders[f].pack_size = main_s.pack_sizes[f];
    pack_at += main_s.pack_sizes[f];
  }
  // entries: files with a stream, assigned to folders in order;
  // sub-stream sizes from SubStreamsInfo (last in folder = remainder)
  int file_i = 0, sub_idx = 0;
  z->is_7z = true;
  for (int f = 0; f < z->nfolders; f++) {
    uint32_t folder_off = 0;
    for (int k = 0; k < main_s.folder_subs[f]; k++) {
      while (file_i < nfiles && empty_stream[file_i]) file_i++;
      if (file_i >= nfiles || z->nentries >= ZIP_MAX_ENTRIES) return -1;
      uint32_t usize;
      if (k + 1 < main_s.folder_subs[f] && main_s.have_sub_sizes)
        usize = main_s.sub_sizes[sub_idx++];
      else if (main_s.folder_subs[f] == 1)
        usize = z->folders[f].unpack_size;
      else
        usize = z->folders[f].unpack_size - folder_off;
      zip_entry_t *en = &z->entries[z->nentries++];
      memset(en, 0, sizeof *en);
      snprintf(en->name, sizeof en->name, "%s", names[file_i]);
      en->method = z->folders[f].coder;
      en->uncomp_size = usize;
      en->comp_size = z->folders[f].pack_size;
      en->data_off = z->folders[f].pack_off;
      en->folder = (int16_t)f;
      en->folder_off = folder_off;
      folder_off += usize;
      file_i++;
    }
    if (folder_off != z->folders[f].unpack_size) return -1;
  }
  return z->nentries;
}

int zip_open(zip_t *z, zip_read_fn fn, void *ctx, uint32_t file_size,
             uint8_t *window) {
  memset(z, 0, sizeof *z);
  z->read = fn; z->ctx = ctx; z->file_size = file_size;
  z->window = window; z->cur = -1; z->ckpt_entry = -1;
  { // 7z?
    uint8_t magic[6];
    if (file_size >= 32 && fn(ctx, 0, magic, 6) &&
        !memcmp(magic, "7z\xBC\xAF\x27\x1C", 6))
      return z7_open(z);
  }
  // Find End Of Central Directory in the last 64K+22.
  uint32_t tail = file_size > 65557 ? 65557 : file_size;
  uint32_t base = file_size - tail;
  static uint8_t buf[4096];
  uint32_t cd_off = 0, cd_size = 0; int total = -1;
  for (uint32_t off = base; off < file_size;) {
    uint32_t n = file_size - off; if (n > sizeof buf) n = sizeof buf;
    if (!fn(ctx, off, buf, n)) return -1;
    for (uint32_t i = 0; i + 22 <= n; i++) {
      if (buf[i] == 'P' && buf[i+1] == 'K' && buf[i+2] == 5 && buf[i+3] == 6) {
        total = rd16(buf + i + 10);
        cd_size = rd32(buf + i + 12);
        cd_off = rd32(buf + i + 16);
      }
    }
    if (n <= 22) break;
    off += n - 22; // overlap so a signature split across chunks is seen
  }
  if (total < 0 || cd_off + cd_size > file_size) return -1;
  uint32_t p = cd_off;
  for (int e = 0; e < total && z->nentries < ZIP_MAX_ENTRIES; e++) {
    uint8_t h[46];
    if (!fn(ctx, p, h, 46) || memcmp(h, "PK\x01\x02", 4)) break;
    uint16_t method = rd16(h + 10);
    uint32_t comp = rd32(h + 20), uncomp = rd32(h + 24);
    uint16_t nlen = rd16(h + 28), elen = rd16(h + 30), clen = rd16(h + 32);
    uint32_t lho = rd32(h + 42);
    if (comp == 0xFFFFFFFFu || uncomp == 0xFFFFFFFFu || lho == 0xFFFFFFFFu)
      return -1; // ZIP64 not supported (packs here are <4GB, no ZIP64)
    zip_entry_t *en = &z->entries[z->nentries];
    uint32_t keep = nlen < 63 ? nlen : 63;
    if (!fn(ctx, p + 46, (uint8_t *)en->name, keep)) return -1;
    en->name[keep] = 0;
    // local header: data follows its own name/extra lengths
    uint8_t lh[30];
    if (!fn(ctx, lho, lh, 30) || memcmp(lh, "PK\x03\x04", 4)) return -1;
    en->method = method; en->comp_size = comp; en->uncomp_size = uncomp;
    en->data_off = lho + 30 + rd16(lh + 26) + rd16(lh + 28);
    if (nlen && en->name[keep - 1] != '/') z->nentries++; // skip dirs
    p += 46 + nlen + elen + clen;
  }
  return z->nentries;
}
// ---- inflate ----
static bool refill_in(zip_t *z) {
  if (z->in_pos < z->in_len) return true;
  zip_entry_t *en = &z->entries[z->cur];
  uint32_t end = en->data_off + en->comp_size;
  if (z->comp_pos >= end) return false;
  uint32_t n = end - z->comp_pos;
  if (n > sizeof z->inbuf) n = sizeof z->inbuf;
  if (!z->read(z->ctx, z->comp_pos, z->inbuf, n)) return false;
  z->comp_pos += n; z->in_len = n; z->in_pos = 0;
  return true;
}
// Top the bit buffer up (at least 25 bits when input remains).
static void fill_bits(zip_t *z) {
  while (z->bitcnt <= 24) {
    if (z->in_pos >= z->in_len && !refill_in(z)) return;
    z->bitbuf |= (uint32_t)z->inbuf[z->in_pos++] << z->bitcnt;
    z->bitcnt += 8;
  }
}
static int bits(zip_t *z, int need) {
  if (!need) return 0;
  if (z->bitcnt < need) fill_bits(z);
  if (z->bitcnt < need) { z->error = true; return 0; }
  int v = z->bitbuf & ((1u << need) - 1);
  z->bitbuf >>= need; z->bitcnt -= need;
  return v;
}
static void build(uint16_t *count, uint16_t *sym, const uint8_t *lens, int n) {
  memset(count, 0, 16 * sizeof(uint16_t));
  for (int i = 0; i < n; i++) count[lens[i]]++;
  count[0] = 0;
  uint16_t offs[16] = {0};
  for (int i = 1; i < 16; i++) offs[i] = offs[i - 1] + count[i - 1];
  for (int i = 0; i < n; i++) if (lens[i]) sym[offs[lens[i]]++] = i;
}
// Fast table indexed by the peeked bits as they sit in the bit buffer:
// a code's bits arrive MSB-first, so its low `len` peek bits are the
// code reversed; fill every entry with that prefix.
static void build_fast(uint16_t *fast, int fast_bits, const uint8_t *lens,
                       int n) {
  memset(fast, 0, (size_t)(1 << fast_bits) * sizeof(uint16_t));
  uint16_t count[16] = {0}, next[16] = {0};
  for (int i = 0; i < n; i++) count[lens[i]]++;
  count[0] = 0;
  uint32_t code = 0;
  for (int len = 1; len < 16; len++) {
    code = (code + count[len - 1]) << 1;
    next[len] = (uint16_t)code;
  }
  for (int i = 0; i < n; i++) {
    int len = lens[i];
    if (!len) continue;
    uint32_t c = next[len]++;
    if (len > fast_bits) continue;
    uint32_t rev = 0;
    for (int k = 0; k < len; k++) rev = (rev << 1) | ((c >> k) & 1);
    uint16_t packed = (uint16_t)(i | (len << 9));
    for (uint32_t idx = rev; idx < (1u << fast_bits); idx += 1u << len)
      fast[idx] = packed;
  }
}
static uint16_t lit_fast[1024];  // 10-bit primary
static uint16_t dist_fast[256];  // 8-bit primary
static zip_t *fast_owner;
static void build_tables(zip_t *z) {
  build(z->lit_count, z->lit_sym, z->lit_lens, 288);
  build(z->dist_count, z->dist_sym, z->dist_lens, 32);
  build_fast(lit_fast, 10, z->lit_lens, 288);
  build_fast(dist_fast, 8, z->dist_lens, 32);
  fast_owner = z;
}
static int decode_slow(zip_t *z, const uint16_t *count, const uint16_t *sym) {
  int code = 0, first = 0, index = 0;
  for (int len = 1; len < 16; len++) {
    code |= bits(z, 1);
    int cnt = count[len];
    if (code - first < cnt) return sym[index + (code - first)];
    index += cnt; first = (first + cnt) << 1; code <<= 1;
  }
  z->error = true; return -1;
}
static const uint16_t len_base[29] = {
  3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,
  131,163,195,227,258};
static const uint8_t len_extra[29] = {
  0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0};
static const uint16_t dist_base[30] = {
  1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,
  1537,2049,3073,4097,6145,8193,12289,16385,24577};
static const uint8_t dist_extra[30] = {
  0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13};
static void start_block(zip_t *z) {
  z->final_block = bits(z, 1);
  int type = bits(z, 2);
  if (type == 0) {
    int drop = z->bitcnt & 7; // padding to the byte boundary
    z->bitbuf >>= drop; z->bitcnt -= drop;
    int len = bits(z, 16), nlen = bits(z, 16);
    if (z->error || (len ^ nlen) != 0xFFFF) z->error = true;
    z->stored_left = len;
    z->state = 1;
  } else if (type == 1 || type == 2) {
    static uint8_t lens[320]; // static: core0 stack is 2K, one inflate stream
    if (type == 1) {
      for (int i = 0; i < 288; i++)
        lens[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
      for (int i = 0; i < 32; i++) lens[288 + i] = 5;
    } else {
      int hlit = bits(z, 5) + 257, hdist = bits(z, 5) + 1, hclen = bits(z, 4) + 4;
      static const uint8_t order[19] = {
        16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15};
      uint8_t clens[19] = {0};
      for (int i = 0; i < hclen; i++) clens[order[i]] = bits(z, 3);
      uint16_t cc[16], cs[19];
      build(cc, cs, clens, 19);
      int n = hlit + hdist, i = 0;
      while (i < n) {
        int s = decode_slow(z, cc, cs);
        if (s < 0) { z->error = true; return; }
        if (s < 16) lens[i++] = s;
        else if (s == 16) {
          if (!i) { z->error = true; return; }
          int rep = 3 + bits(z, 2);
          while (rep-- && i < n) { lens[i] = lens[i - 1]; i++; }
        } else if (s == 17) {
          int rep = 3 + bits(z, 3);
          while (rep-- && i < n) lens[i++] = 0;
        } else {
          int rep = 11 + bits(z, 7);
          while (rep-- && i < n) lens[i++] = 0;
        }
      }
      memmove(lens + 288, lens + hlit, hdist);
      for (int k = hlit; k < 288; k++) lens[k] = 0;
      for (int k = hdist; k < 32; k++) lens[288 + k] = 0;
    }
    memcpy(z->lit_lens, lens, 288);
    memcpy(z->dist_lens, lens + 288, 32);
    build_tables(z);
    z->state = 2;
  } else z->error = true;
}
// Emit n bytes from src into the window (and out, when not discarding),
// advancing out_pos. src must not be the window itself.
static void emit(zip_t *z, const uint8_t *src, uint32_t n, uint8_t *out) {
  while (n) {
    uint32_t at = z->out_pos & 32767;
    uint32_t chunk = 32768 - at;
    if (chunk > n) chunk = n;
    memcpy(z->window + at, src, chunk);
    if (out) memcpy(out, src, chunk);
    src += chunk; if (out) out += chunk;
    z->out_pos += chunk; n -= chunk;
  }
}
// Produce up to len uncompressed bytes (out NULL = discard, window
// still maintained for matches). Returns bytes produced. The hot
// loop keeps bit/input/output state in locals and only syncs back to
// the struct for refills, block headers and the slow decode path:
// per-symbol function calls cost more than the decode itself on the
// cart (armcount: 1.2 MB/s byte-at-a-time, 3.6 MB/s first bulk cut).
static uint32_t inflate_run(zip_t *z, uint8_t *out, uint32_t len) {
  zip_entry_t *en = &z->entries[z->cur];
  if (fast_owner != z && z->state == 2) build_tables(z);
  uint32_t done = 0;
  uint32_t bitbuf = z->bitbuf;
  int bitcnt = z->bitcnt;
  uint8_t *window = z->window;
  const uint8_t *in_ptr = z->inbuf + z->in_pos;
  const uint8_t *in_end = z->inbuf + z->in_len;
#define SYNC() do { z->bitbuf = bitbuf; z->bitcnt = bitcnt; \
    z->in_pos = in_ptr - z->inbuf; } while (0)
#define LOAD() do { bitbuf = z->bitbuf; bitcnt = z->bitcnt; \
    in_ptr = z->inbuf + z->in_pos; in_end = z->inbuf + z->in_len; } while (0)
#define LOAD_IN() do { in_ptr = z->inbuf + z->in_pos; \
    in_end = z->inbuf + z->in_len; } while (0)
#define FILL() do { \
    while (bitcnt <= 24) { \
      if (in_ptr >= in_end) { SYNC(); \
        if (!refill_in(z)) break; \
        in_ptr = z->inbuf; in_end = z->inbuf + z->in_len; } \
      bitbuf |= (uint32_t)*in_ptr++ << bitcnt; \
      bitcnt += 8; \
    } \
  } while (0)
  while (done < len && !z->error && z->out_pos < en->uncomp_size) {
    uint32_t want = len - done;
    if (z->out_pos + want > en->uncomp_size)
      want = en->uncomp_size - z->out_pos;
    uint8_t *dst = out ? out + done : NULL;
    if (en->method == 0) { // stored entry: raw bytes
      SYNC();
      if (z->in_pos >= z->in_len && !refill_in(z)) { z->error = true; break; }
      uint32_t n = z->in_len - z->in_pos;
      if (n > want) n = want;
      emit(z, z->inbuf + z->in_pos, n, dst);
      z->in_pos += n; done += n; LOAD_IN();
      continue;
    }
    if (z->copy_left) {
      uint32_t n = z->copy_left < want ? z->copy_left : want;
      uint32_t left = n;
      while (left) {
        uint32_t at = z->out_pos & 32767;
        uint32_t src = (z->out_pos - z->copy_dist) & 32767;
        uint32_t chunk = left;
        if (chunk > 32768 - at) chunk = 32768 - at;
        if (chunk > 32768 - src) chunk = 32768 - src;
        if (z->copy_dist >= chunk && chunk >= 8) {
          memmove(window + at, window + src, chunk);
          if (dst) memcpy(dst, window + at, chunk);
          z->out_pos += chunk;
        } else if (z->copy_dist == 1 && chunk >= 8) {
          memset(window + at, window[src], chunk);
          if (dst) memset(dst, window[src], chunk);
          z->out_pos += chunk;
        } else {
          for (uint32_t i = 0; i < chunk; i++) {
            uint8_t b = window[(z->out_pos - z->copy_dist) & 32767];
            window[z->out_pos & 32767] = b;
            if (dst) dst[i] = b;
            z->out_pos++;
          }
        }
        if (dst) dst += chunk;
        left -= chunk;
      }
      z->copy_left -= n; done += n;
      continue;
    }
    if (z->state == 0) { SYNC(); start_block(z); LOAD(); continue; }
    if (z->state == 3) break;
    if (z->state == 1) { // stored block
      SYNC();
      if (!z->stored_left) {
        if (z->final_block) { z->state = 3; break; }
        z->state = 0; continue;
      }
      uint32_t n = z->stored_left < want ? z->stored_left : want;
      uint32_t left = n;
      while (left && !z->error) {
        if (bitcnt >= 8) { // whole bytes already in the bit buffer
          uint8_t b = bitbuf & 0xFF;
          bitbuf >>= 8; bitcnt -= 8;
          window[z->out_pos & 32767] = b;
          if (dst) *dst++ = b;
          z->out_pos++; left--;
        } else if (z->in_pos < z->in_len) {
          uint32_t chunk = z->in_len - z->in_pos;
          if (chunk > left) chunk = left;
          emit(z, z->inbuf + z->in_pos, chunk, dst);
          z->in_pos += chunk;
          if (dst) dst += chunk;
          left -= chunk;
        } else if (!refill_in(z)) z->error = true;
      }
      z->stored_left -= n - left; done += n - left; LOAD_IN();
      continue;
    }
    // compressed block: one symbol, matches then bulk-copy above
    if (bitcnt < 10) FILL();
    uint16_t fe = lit_fast[bitbuf & 1023];
    int flen = fe >> 9;
    int s;
    if (fe && flen <= bitcnt) {
      bitbuf >>= flen; bitcnt -= flen;
      s = fe & 511;
    } else {
      SYNC(); s = decode_slow(z, z->lit_count, z->lit_sym); LOAD();
      if (s < 0) break;
    }
    if (s < 256) {
      window[z->out_pos & 32767] = (uint8_t)s;
      if (dst) *dst = (uint8_t)s;
      z->out_pos++; done++;
    } else if (s == 256) {
      if (z->final_block) { z->state = 3; break; }
      z->state = 0;
    } else {
      s -= 257;
      if (s >= 29) { z->error = true; break; }
      if (bitcnt < 16) FILL();
      uint32_t mlen = len_base[s];
      if (len_extra[s]) {
        mlen += bitbuf & ((1u << len_extra[s]) - 1);
        bitbuf >>= len_extra[s]; bitcnt -= len_extra[s];
      }
      if (bitcnt < 8) FILL();
      uint16_t de = dist_fast[bitbuf & 255];
      int dlen = de >> 9;
      int ds;
      if (de && dlen <= bitcnt) {
        bitbuf >>= dlen; bitcnt -= dlen;
        ds = de & 511;
      } else {
        SYNC(); ds = decode_slow(z, z->dist_count, z->dist_sym); LOAD();
      }
      if (ds < 0 || ds >= 30) { z->error = true; break; }
      if (bitcnt < 13) FILL();
      uint32_t dist = dist_base[ds];
      if (dist_extra[ds]) {
        dist += bitbuf & ((1u << dist_extra[ds]) - 1);
        bitbuf >>= dist_extra[ds]; bitcnt -= dist_extra[ds];
      }
      if (dist > z->out_pos || dist > 32768) { z->error = true; break; }
      z->copy_dist = dist; z->copy_left = mlen;
    }
  }
  SYNC();
#undef SYNC
#undef LOAD
#undef LOAD_IN
#undef FILL
  return done;
}
static void restart(zip_t *z, int entry) {
  z->cur = entry; z->out_pos = 0;
  z->comp_pos = z->entries[entry].data_off;
  z->in_len = z->in_pos = 0; z->bitbuf = 0; z->bitcnt = 0;
  z->state = 0; z->final_block = 0; z->stored_left = 0;
  z->copy_left = z->copy_dist = 0; z->error = false;
}
void zip_ckpt_save(zip_t *z, zip_ckpt_t *ck, uint8_t *window_copy) {
  memset(ck, 0, sizeof *ck);
  ck->out_pos = z->out_pos;
  // bytes fetched into inbuf but unconsumed are re-fetched on restore;
  // bytes in the bit buffer travel in bitbuf/bitcnt themselves
  ck->fetch_pos = z->comp_pos - (z->in_len - z->in_pos);
  ck->bitbuf = z->bitbuf; ck->bitcnt = z->bitcnt;
  ck->state = z->state; ck->final_block = z->final_block;
  ck->stored_left = z->stored_left;
  ck->copy_left = z->copy_left; ck->copy_dist = z->copy_dist;
  memcpy(ck->lit_lens, z->lit_lens, 288);
  memcpy(ck->dist_lens, z->dist_lens, 32);
  memcpy(window_copy, z->window, 32768);
}
bool zip_ckpt_restore(zip_t *z, int entry, const zip_ckpt_t *ck,
                      const uint8_t *window_copy) {
  if (entry < 0 || entry >= z->nentries) return false;
  z->cur = entry; z->out_pos = ck->out_pos;
  z->comp_pos = ck->fetch_pos;
  z->in_len = z->in_pos = 0;
  z->bitbuf = ck->bitbuf; z->bitcnt = ck->bitcnt;
  z->state = ck->state; z->final_block = ck->final_block;
  z->stored_left = ck->stored_left;
  z->copy_left = ck->copy_left; z->copy_dist = ck->copy_dist;
  memcpy(z->lit_lens, ck->lit_lens, 288);
  memcpy(z->dist_lens, ck->dist_lens, 32);
  build_tables(z);
  memcpy(z->window, window_copy, 32768);
  z->error = false;
  return true;
}
void zip_ckpts_attach(zip_t *z, int entry, const zip_ckpt_t *ckpts,
                      const uint8_t *windows, int count, uint32_t spacing) {
  z->ckpt_entry = count ? entry : -1;
  z->ckpts = ckpts; z->ckpt_windows = windows; z->ckpt_count = count;
  z->ckpt_spacing = spacing ? spacing : ZIP_CKPT_SPACING;
}
bool zip_skip_to(zip_t *z, int entry, uint32_t off) {
  if (z->cur != entry || off < z->out_pos) return false;
  while (z->out_pos < off) {
    uint32_t n = off - z->out_pos;
    if (!inflate_run(z, NULL, n)) return false;
  }
  return !z->error;
}
bool zip_read(zip_t *z, int entry, uint32_t off, uint8_t *buf, uint32_t len) {
  if (z->is_7z) return false; // solid streams: unpack sequentially
  if (entry < 0 || entry >= z->nentries) return false;
  zip_entry_t *en = &z->entries[entry];
  if (en->method != 0 && en->method != 8) return false;
  if (en->method == 0) { // stored: seek is free, no index needed
    if (z->cur != entry || off != z->out_pos) {
      restart(z, entry);
      z->out_pos = off;
      z->comp_pos = en->data_off + off;
    }
  } else if (z->cur != entry || off < z->out_pos ||
             off - z->out_pos > (z->ckpt_spacing ? z->ckpt_spacing : ZIP_CKPT_SPACING)) {
    // pick the closest start at or before off: current stream,
    // nearest checkpoint, or the entry start
    uint32_t best = 0;
    int use_ckpt = -1;
    if (z->cur == entry && z->out_pos <= off) best = z->out_pos;
    if (z->ckpt_entry == entry && z->ckpt_count > 0) {
      int i = (int)(off / z->ckpt_spacing);
      if (i >= z->ckpt_count) i = z->ckpt_count - 1;
      if (z->ckpts[i].out_pos <= off && z->ckpts[i].out_pos >= best) {
        best = z->ckpts[i].out_pos; use_ckpt = i;
      }
    }
    if (use_ckpt >= 0)
      zip_ckpt_restore(z, entry, &z->ckpts[use_ckpt],
                       z->ckpt_windows + (size_t)use_ckpt * 32768);
    else if (best != z->out_pos || z->cur != entry)
      restart(z, entry);
  }
  if (!zip_skip_to(z, entry, off)) return false;
  uint32_t done = 0;
  while (done < len) {
    if (off + done >= en->uncomp_size) { buf[done++] = 0; continue; }
    uint32_t n = inflate_run(z, buf + done, len - done);
    if (!n) return false;
    done += n;
  }
  return true;
}
bool zip_read512(zip_t *z, int entry, uint32_t off, uint8_t *buf512) {
  return zip_read(z, entry, off, buf512, 512);
}
