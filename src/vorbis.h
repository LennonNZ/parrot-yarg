// vorbis.h -- the bits of stb_vorbis (src/stb_vorbis.inc, public
// domain / MIT, Sean Barrett) the plugin uses: pushdata decoding of
// a Rock Band .mogg's Ogg Vorbis stream, fed from the SD card.
#pragma once
#include <stdint.h>

typedef struct stb_vorbis stb_vorbis;
typedef struct {
  char *alloc_buffer;
  int alloc_buffer_length_in_bytes;
} stb_vorbis_alloc;
typedef struct {
  unsigned int sample_rate;
  int channels;
  unsigned int setup_memory_required;
  unsigned int setup_temp_memory_required;
  unsigned int temp_memory_required;
  int max_frame_size;
} stb_vorbis_info;

stb_vorbis *stb_vorbis_open_pushdata(const unsigned char *datablock,
                                     int datablock_length_in_bytes,
                                     int *datablock_memory_consumed_in_bytes,
                                     int *error,
                                     const stb_vorbis_alloc *alloc_buffer);
int stb_vorbis_decode_frame_pushdata(stb_vorbis *f,
                                     const unsigned char *datablock,
                                     int datablock_length_in_bytes,
                                     int *channels, float ***output,
                                     int *samples);
stb_vorbis_info stb_vorbis_get_info(stb_vorbis *f);
int stb_vorbis_get_error(stb_vorbis *f);
void stb_vorbis_close(stb_vorbis *f);
#define VORBIS_need_more_data 1
