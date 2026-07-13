// png_reader.h
// Minimal PNG reader, scoped to read back exactly what png_writer.c
// produces: 8-bit RGB (color type 2), no interlacing, every scanline using
// filter type 0 (None), and a zlib stream made only of uncompressed
// ("stored") DEFLATE blocks. This is NOT a general-purpose PNG decoder --
// it's built to read this app's own saved photos back for the Album, not
// arbitrary PNG files (a real PNG from a camera/computer, using actual
// Huffman-compressed DEFLATE blocks or a different filter type per
// scanline, will be rejected rather than misread).

#ifndef PNG_READER_H
#define PNG_READER_H

#include <stdint.h>

// Reads the PNG at `path` and decodes it into out_abgr1555 (native NDS
// 16-bit pixel format), which must be able to hold width*height pixels
// matching the file's own IHDR dimensions. On success, *out_width and
// *out_height report the actual image size read. Returns 1 on success, 0
// on failure (missing file, or anything outside what this reader
// supports -- see the note above).
int png_read(const char *path, uint16_t *out_abgr1555, int max_pixels,
             int *out_width, int *out_height);

#endif // PNG_READER_H
