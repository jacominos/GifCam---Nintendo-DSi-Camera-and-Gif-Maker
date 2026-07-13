// png_writer.h
// Minimal PNG writer for a single RGB frame (used for the "tap A = photo"
// feature). Writes valid PNG/zlib/DEFLATE structure using uncompressed
// ("stored") DEFLATE blocks -- this is fully spec-valid, just not
// space-efficient (no actual compression). That's a fine trade here: files
// are small (a few hundred KB at most) and the DSi's SD card has plenty of
// room; implementing real DEFLATE (LZ77+Huffman) would be a lot of extra
// code for a feature that doesn't need small files.

#ifndef PNG_WRITER_H
#define PNG_WRITER_H

#include <stdint.h>

// Writes pixels_abgr1555 (width*height native NDS 16-bit pixels) as an
// 8-bit RGB PNG at the given path. Returns 1 on success, 0 on failure
// (e.g. couldn't open the file).
int png_write(const char *path, const uint16_t *pixels_abgr1555, int width, int height);

#endif // PNG_WRITER_H
