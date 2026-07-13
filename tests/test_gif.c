#include "gif_encoder.h"
#include <stdlib.h>

int main() {
    int w = 64, h = 48;
    int n_frames = 5;
    uint16_t **frames = malloc(sizeof(uint16_t*) * n_frames);

    for (int f = 0; f < n_frames; f++) {
        frames[f] = malloc(w*h*sizeof(uint16_t));
        for (int y = 0; y < h; y++) {
            for (int x = 0; x < w; x++) {
                // moving gradient, ABGR1555 packing
                int r = (x + f*10) % 32;
                int g = (y) % 32;
                int b = (f*5) % 32;
                frames[f][y*w+x] = (uint16_t)(0x8000 | (b<<10) | (g<<5) | r);
            }
        }
    }

    uint8_t palette[256][3];
    gif_build_adaptive_palette(frames, n_frames, w, h, palette);

    GifWriter gw;
    gif_start(&gw, "/tmp/test.gif", w, h, 10, 0, palette);
    for (int f = 0; f < n_frames; f++)
        gif_add_frame(&gw, frames[f]);
    gif_close(&gw);

    for (int f = 0; f < n_frames; f++) free(frames[f]);
    free(frames);
    return 0;
}
