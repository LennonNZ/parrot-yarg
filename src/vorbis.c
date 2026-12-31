// vorbis.c -- stb_vorbis, trimmed to pushdata decoding with a
// caller-supplied allocation buffer (in PSRAM): no stdio, no
// comments, no pulldata/seeking, no integer conversion.
#define STB_VORBIS_NO_STDIO
#define STB_VORBIS_NO_COMMENTS
#define STB_VORBIS_NO_PULLDATA_API
#define STB_VORBIS_MAX_CHANNELS 16
#include "stb_vorbis.inc"
