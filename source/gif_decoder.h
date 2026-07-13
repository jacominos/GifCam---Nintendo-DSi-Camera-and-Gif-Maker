// gif_decoder.h
// Minimal GIF89a reader: opens a file written by gif_encoder.c (or any
// standard non-interlaced GIF with a global color table) and decodes it
// frame by frame into ABGR1555 pixel buffers ready to drop straight into
// an NDS bitmap background.
//
// Usage:
//   GifReader gr;
//   if (gif_reader_open(&gr, "sd:/gifcam/capture_0001.gif")) {
//       uint16_t *buf = malloc(gr.width * gr.height * sizeof(uint16_t));
//       int delay_cs;
//       while (gif_reader_next_frame(&gr, buf, &delay_cs)) {
//           // display buf for delay_cs/100 seconds...
//       }
//       // loops back to the first frame automatically at end of stream;
//       // call gif_reader_rewind(&gr) to restart explicitly if needed.
//       gif_reader_close(&gr);
//   }

#ifndef GIF_DECODER_H
#define GIF_DECODER_H

#include <stdint.h>
#include <stdio.h>

typedef struct {
    FILE *fp;
    int width;
    int height;
    uint8_t palette[256][3];
    long first_frame_pos; // file offset of the first Image Descriptor,
                           // used to loop playback back to the start
} GifReader;

// Opens the file and parses the header, logical screen descriptor and
// global color table. Leaves the file positioned right at the first frame.
// Returns 1 on success, 0 on failure (missing file, not a GIF we can read,
// e.g. one with a local-only color table or an unsupported feature).
int gif_reader_open(GifReader *gr, const char *path);

// Decodes the next frame into out_abgr1555 (must hold width*height
// uint16_t values) and reports its delay in out_delay_cs (1/100s units).
// Automatically loops back to the first frame when the stream ends, so
// this can be called forever for continuous playback.
// Returns 1 normally, 0 only on an actual read/decode error.
int gif_reader_next_frame(GifReader *gr, uint16_t *out_abgr1555, int *out_delay_cs);

// Seeks back to the first frame (e.g. if you want to restart explicitly
// rather than rely on the automatic loop in gif_reader_next_frame).
void gif_reader_rewind(GifReader *gr);

void gif_reader_close(GifReader *gr);

#endif // GIF_DECODER_H
