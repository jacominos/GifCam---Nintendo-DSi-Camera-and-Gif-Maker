#include "gif_encoder.h"
#include <stdlib.h>

int main() {
    int w = 256, h = 192;
    int n_frames = 8;
    uint16_t **frames = malloc(sizeof(uint16_t*) * n_frames);
    srand(42);
    for (int f = 0; f < n_frames; f++) {
        frames[f] = malloc(w*h*sizeof(uint16_t));
        for (int y = 0; y < h; y++) {
            for (int x = 0; x < w; x++) {
                // noisy pseudo-camera content: mix of gradient + noise
                int r = ((x+f*3) % 32 + (rand()%4)) & 0x1F;
                int g = ((y+f*2) % 32 + (rand()%4)) & 0x1F;
                int b = ((x+y+f) % 32 + (rand()%4)) & 0x1F;
                frames[f][y*w+x] = (uint16_t)(0x8000 | (b<<10) | (g<<5) | r);
            }
        }
    }

    uint8_t palette[256][3];
    gif_build_adaptive_palette(frames, n_frames, w, h, palette);

    GifWriter gw;
    gif_start(&gw, "/tmp/test_stress.gif", w, h, 10, 0, palette);
    for (int f = 0; f < n_frames; f++)
        gif_add_frame(&gw, frames[f]);
    gif_close(&gw);

    for (int f = 0; f < n_frames; f++) free(frames[f]);
    free(frames);
    return 0;
}
