cmake_minimum_required(VERSION 3.13)
include(cmake/parrotcart.cmake)
project(yarg C CXX ASM)
parrotcart_init()
# custom kernel: gbkernel + SGM AY command 4 (src/kernel.asm,
# assembled to src/yargkernel.h; regenerate with sjasmplus + bin2c.py)
add_executable(yarg src/main.c src/vorbis.c src/zip.c src/mp3.c src/lzma_dec.c src/lzma2_dec.c lib/arcade/arcdac.c)
set_source_files_properties(src/main.c src/vorbis.c src/zip.c src/mp3.c src/lzma_dec.c src/lzma2_dec.c PROPERTIES COMPILE_OPTIONS -O2)
parrotcart_frames(yarg BACK_TO_BACK)  # sample lists back to back (PCM audio)
cvfont_use(yarg)
cvcart_features(yarg KEYBOARD PADS CARD PSRAM)
cvcart_plugin(yarg ID craigwhitmore.yarg NAME "YARG Rhythm" VERSION 0.23.0 CLOCK 200
              BY "Muse for Craig" ICON src/icon.txt FILE_ICON src/file_icon.txt README README.md
              FILE YARG.CVP HOME /YARG OPENS .rb3con .con .zip .7z
              USES standalone)
set_property(TARGET yarg APPEND PROPERTY LINK_DEPENDS
             ${CMAKE_CURRENT_SOURCE_DIR}/src/icon.txt ${CMAKE_CURRENT_SOURCE_DIR}/src/file_icon.txt ${CMAKE_CURRENT_SOURCE_DIR}/README.md)
