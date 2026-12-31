// mp3.c -- minimp3 (public domain / CC0, lieff), vendored as
// src/minimp3.inc with its ~11 KB decode scratch made static
// (the cart's core0 stack is 2 KB; the plugin is single-threaded).
// Decodes a chart zip's song.mp3 in-plugin before play.
#define MINIMP3_IMPLEMENTATION
#include "minimp3.inc"
