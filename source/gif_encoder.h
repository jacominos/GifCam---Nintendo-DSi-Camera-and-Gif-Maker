// gif_encoder.h
// Animated GIF89a encoder tuned for image quality over speed:
//   - Adaptive 256-color palette built from the actual captured frames
//     (median-cut quantization), instead of a fixed arbitrary palette.
//   - Floyd-Steinberg error-diffusion dithering when mapping pixels to that
//     palette, which is what actually makes a limited palette look close to
//     a real photo instead of flat/"posterized".
// This costs noticeably more CPU time than a fixed-palette/no-dither
// approach, which matters on the DSi's 67MHz ARM9 -- that's a deliberate
// trade of speed for image quality.
//
// Usage:
//   uint8_t palette[256][3];
//   gif_build_adaptive_palette(all_captured_frames, frame_count, width, height, palette);
//
//   GifWriter gw;
//   gif_start(&gw, "sd:/gifcam/capture_0001.gif", width, height, delay_cs, loop, palette);
//   for each captured frame (RGB555/ABGR1555 pixel buffer):
//       gif_add_frame(&gw, pixels_abgr1555);
//   gif_close(&gw);

#ifndef GIF_ENCODER_H
#define GIF_ENCODER_H

#include <stdint.h>
#include <stdio.h>

typedef struct {
    FILE *fp;
    int width;
    int height;
    int delay_cs;   // frame delay in 1/100 s
    int frame_count;
    uint8_t palette[256][3];
    // Coarse (4-bit-per-channel = 4096-entry) lookup table mapping a roughly
    // quantized RGB value straight to the nearest palette index, built once
    // in gif_start(). This turns per-pixel quantization into an O(1) lookup
    // instead of an exhaustive 256-way search against an arbitrary palette.
    uint8_t nearest_lut[4096];
} GifWriter;

// Scans the given frames (native NDS 16-bit ABGR1555 buffers, width*height
// pixels each) and computes a 256-color palette adapted to their actual
// color content via median-cut quantization. Call this BEFORE gif_start()
// and pass the result to it. frames_count can be less than the total number
// of frames you plan to encode if you want to save time by sampling a
// subset (e.g. every other frame) -- the palette will still generally be
// representative as long as the sampled frames are representative.
void gif_build_adaptive_palette(uint16_t **frames_abgr1555, int frames_count,
                                int width, int height, uint8_t palette_out[256][3]);

// Opens the file and writes the GIF header, logical screen descriptor,
// global color table (the given palette) and looping extension. Also builds
// the internal nearest-color lookup table used by gif_add_frame().
// Returns 1 on success, 0 on failure (e.g. couldn't open file).
int gif_start(GifWriter *gw, const char *path, int width, int height,
              int delay_cs, int loop, const uint8_t palette[256][3]);

// Converts one frame (native NDS 16-bit ABGR1555 pixel buffer, as produced by
// cameraStartTransfer in preview mode) to indexed color -- using the
// palette's nearest-color LUT plus Floyd-Steinberg dithering -- and appends
// it to the GIF as a new LZW-compressed frame.
// pixels must contain gw->width * gw->height uint16_t values.
void gif_add_frame(GifWriter *gw, const uint16_t *pixels_abgr1555);

// Writes the GIF trailer and closes the file.
void gif_close(GifWriter *gw);

#endif // GIF_ENCODER_H
